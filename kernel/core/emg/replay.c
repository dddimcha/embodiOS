/* EMBODIOS EMG release replay core (see embodios/emg_replay.h)
 *
 * Simulation only. Plays one fixed synthetic record through a private copy
 * of the EMG signal chain and classifier and logs, in memory, when each
 * input event was due, when it was fed and when the class changed.
 *
 * What this file must never do, and how that is kept true:
 *   - reach an actuator: it includes no actuator header and calls only
 *     emg_dsp_chain_* and emg_classify_step, which are pure;
 *   - read real EMG hardware: every sample comes from the integer
 *     generator below;
 *   - print, allocate, lock or block inside emg_replay_poll.
 *
 * The same translation unit is built into the kernel and into the Linux
 * harness. EMG_REPLAY_HOSTED selects printf for the report; nothing else
 * differs.
 */

#include <embodios/emg_replay.h>
#include <stddef.h>

#if defined(EMG_REPLAY_HOSTED)
#include <stdio.h>
#define RP_PRINTF printf
#else
#include <embodios/console.h>
#define RP_PRINTF console_printf
#endif

/* ============================================================================
 * Integer-only sample streams
 * ============================================================================ */

#define SEED_RECORD     0x2545F491u
#define SEED_CAL_REST   0x7F4A7C15u
#define SEED_CAL_MVC    0x94D049BBu
#define SEED_WARMUP     0xD6E8FEB8u

#define SYNTH_CENTER    512     /* 10-bit ADC mid-scale */
#define SYNTH_NOISE     30u     /* idle noise, +/- counts */
#define SYNTH_BURST     300u    /* contraction, +/- counts at full amplitude */
#define AMP_ONE         1024u   /* amplitude 1.0 in Q10 */

static uint32_t mix32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    x *= 0xC2B2AE35u;
    x ^= x >> 16;
    return x;
}

/* One sine period in 1000 steps, Q15. Bhaskara I's rational approximation:
 * integer divisions on non-negative operands only, so C and any host
 * language agree on every value. */
static int32_t isin_q15(uint32_t p)
{
    int neg = 0;

    p %= 1000u;
    if (p >= 500u) {
        p -= 500u;
        neg = 1;
    }
    uint64_t q = (uint64_t)p * (500u - p);                  /* 0..62500 */
    int32_t v = (int32_t)((32767ull * 4ull * q) / (312500ull - q));
    return neg ? -v : v;
}

static uint32_t record_amp_q10(uint32_t n)
{
    if (n < EMG_REPLAY_ONSET_N) {
        return 0;
    }
    if (n < EMG_REPLAY_ONSET_N + EMG_REPLAY_RAMP_SAMPLES) {
        return ((n - EMG_REPLAY_ONSET_N) * AMP_ONE) / EMG_REPLAY_RAMP_SAMPLES;
    }
    if (n < EMG_REPLAY_RELEASE_N) {
        return AMP_ONE;
    }
    return 0;       /* the release: amplitude drops to zero in one sample */
}

/* One synthetic ADC count, 0..1023. Channel 1 carries 0.7 of the burst
 * with its own noise. 90 Hz + 115 Hz mix, like the legacy synthetic source. */
uint16_t emg_replay_stream_sample(int stream, uint32_t n, int ch)
{
    uint32_t seed, amp;

    switch (stream) {
    case EMG_REPLAY_STREAM_CAL_REST: seed = SEED_CAL_REST; amp = 0;       break;
    case EMG_REPLAY_STREAM_CAL_MVC:  seed = SEED_CAL_MVC;  amp = AMP_ONE; break;
    case EMG_REPLAY_STREAM_WARMUP:   seed = SEED_WARMUP;   amp = 0;       break;
    case EMG_REPLAY_STREAM_RECORD:
    default:                         seed = SEED_RECORD;   amp = record_amp_q10(n); break;
    }
    uint32_t c = ch ? 1u : 0u;

    uint32_t h = mix32(seed ^ ((n * 2u + c) * 0x9E3779B1u));
    int32_t v = SYNTH_CENTER + (int32_t)(h % (2u * SYNTH_NOISE + 1u)) - (int32_t)SYNTH_NOISE;

    if (amp) {
        uint32_t ph = n % 1000u;
        int32_t w = 6 * isin_q15(ph * 90u) + 4 * isin_q15(ph * 115u);   /* Q15 x 10 */
        uint64_t aw = (uint64_t)(w < 0 ? -w : w);
        uint32_t mag = (uint32_t)(((uint64_t)amp * SYNTH_BURST * aw) /
                                  ((uint64_t)AMP_ONE * 32767ull * 10ull));
        if (c) {
            mag = (mag * 7u) / 10u;
        }
        v += (w < 0) ? -(int32_t)mag : (int32_t)mag;
    }
    if (v < 0)    v = 0;
    if (v > 1023) v = 1023;
    return (uint16_t)v;
}

#define FNV_OFFSET 2166136261u
#define FNV_PRIME  16777619u

static uint32_t fnv_u16(uint32_t h, uint16_t v)
{
    h ^= (uint32_t)(v & 0xFFu);
    h *= FNV_PRIME;
    h ^= (uint32_t)(v >> 8);
    h *= FNV_PRIME;
    return h;
}

/* Checksum of the whole record: for n, for ch, low byte then high byte. */
uint32_t emg_replay_trace_fnv1a(void)
{
    uint32_t h = FNV_OFFSET;

    for (uint32_t n = 0; n < EMG_REPLAY_TOTAL; n++) {
        for (int ch = 0; ch < EMG_REPLAY_CHANNELS; ch++) {
            h = fnv_u16(h, emg_replay_stream_sample(EMG_REPLAY_STREAM_RECORD, n, ch));
        }
    }
    return h;
}

/* ============================================================================
 * Private pipeline: init, calibration, warm-up
 * ============================================================================ */

static void stats_reset(struct emg_replay *r)
{
    r->t_arm = 0;
    r->clock_hz = 0;
    r->period = 0;
    r->done = 0;
    r->release_decided = 0;
    r->cls = EMG_REST;
    r->next_n = 0;
    r->polls = 0;
    r->polls_armed = 0;
    r->polls_fed = 0;
    r->late_samples = 0;
    r->max_batch = 0;
    r->batch_caps = 0;
    r->max_late = 0;
    r->sum_late = 0;
    r->last_poll = 0;
    r->max_gap = 0;
    r->t_first_fed = 0;
    r->t_last_fed = 0;
    r->fed_fnv = FNV_OFFSET;
    r->fault = 0;
    r->n_events = 0;
    r->events_lost = 0;
}

void emg_replay_init(struct emg_replay *r)
{
    r->armed = 0;
    r->phase = EMG_REPLAY_PH_NONE;
    r->calibrated = 0;
    for (int ch = 0; ch < EMG_REPLAY_CHANNELS; ch++) {
        emg_dsp_chain_init(&r->chain[ch]);
        r->ch_cls[ch] = EMG_REST;
        r->baseline[ch] = 0.0f;
        r->mvc[ch] = 0.0f;
    }
    stats_reset(r);
}

/* Same rule as emg_calibrate(): baseline = mean idle envelope, MVC = peak
 * envelope of a full contraction, both after the filter transient. The
 * input is the private integer stream, never the hardware source. */
int emg_replay_calibrate(struct emg_replay *r)
{
    r->armed = 0;
    r->calibrated = 0;
    for (int ch = 0; ch < EMG_REPLAY_CHANNELS; ch++) {
        float acc = 0.0f, peak = 0.0f;

        emg_dsp_chain_reset(&r->chain[ch]);
        for (uint32_t i = 0; i < EMG_REPLAY_CAL_SAMPLES; i++) {
            float env = emg_dsp_chain_step(&r->chain[ch],
                (float)emg_replay_stream_sample(EMG_REPLAY_STREAM_CAL_REST, i, ch));
            if (i >= EMG_REPLAY_CAL_SKIP) {
                acc += env;
            }
        }
        r->baseline[ch] = acc / (float)(EMG_REPLAY_CAL_SAMPLES - EMG_REPLAY_CAL_SKIP);

        emg_dsp_chain_reset(&r->chain[ch]);
        for (uint32_t i = 0; i < EMG_REPLAY_CAL_SAMPLES; i++) {
            float env = emg_dsp_chain_step(&r->chain[ch],
                (float)emg_replay_stream_sample(EMG_REPLAY_STREAM_CAL_MVC, i, ch));
            if (i >= EMG_REPLAY_CAL_SKIP && env > peak) {
                peak = env;
            }
        }
        r->mvc[ch] = peak;
        if (!(r->mvc[ch] > r->baseline[ch] + 1.0f)) {
            return -1;
        }
    }
    r->calibrated = 1;
    return 0;
}

/* Bring the pipeline to the same state before every run, so the decisions
 * in record time depend on the record alone. Leaves the replay disarmed. */
void emg_replay_prepare(struct emg_replay *r)
{
    r->armed = 0;
    for (int ch = 0; ch < EMG_REPLAY_CHANNELS; ch++) {
        emg_dsp_chain_reset(&r->chain[ch]);
        r->ch_cls[ch] = EMG_REST;
    }
    for (uint32_t i = 0; i < EMG_REPLAY_WARMUP_SAMPLES; i++) {
        for (int ch = 0; ch < EMG_REPLAY_CHANNELS; ch++) {
            (void)emg_dsp_chain_step(&r->chain[ch],
                (float)emg_replay_stream_sample(EMG_REPLAY_STREAM_WARMUP, i, ch));
        }
    }
    stats_reset(r);
}

/* The caller must keep the poll source from running between the first
 * store here and the last (mask the interrupt, or call from the poll
 * thread). `armed` is set last. */
void emg_replay_arm(struct emg_replay *r, uint64_t t0, uint64_t clock_hz)
{
    r->t_arm = t0;
    r->clock_hz = clock_hz;
    r->period = clock_hz / EMG_REPLAY_FS_HZ;
    r->last_poll = 0;
    r->armed = 1;
}

void emg_replay_disarm(struct emg_replay *r)
{
    r->armed = 0;
}

/* ============================================================================
 * The poll (interrupt context in the kernel)
 * ============================================================================ */

static void log_event(struct emg_replay *r, uint8_t kind, uint8_t from, uint8_t to,
                      uint8_t phase, uint32_t n, uint64_t due, uint64_t fed, float env0)
{
    if (r->n_events >= EMG_REPLAY_MAX_EVENTS) {
        r->events_lost++;
        return;
    }
    struct emg_replay_event *e = &r->ev[r->n_events++];
    e->kind = kind;
    e->from = from;
    e->to = to;
    e->phase = phase;
    e->n = n;
    e->due = due;
    e->fed = fed;
    /* Bounded before the cast: a faulty envelope must not overflow int32. */
    if (!(env0 >= 0.0f)) {
        e->env_milli = -1;
    } else if (env0 > 2000000.0f) {
        e->env_milli = 2000000000;
    } else {
        e->env_milli = (int32_t)(env0 * 1000.0f);
    }
}

static void feed_sample(struct emg_replay *r, uint32_t n, uint64_t due, uint64_t now,
                        uint8_t phase)
{
    uint64_t late = now - due;
    int any_contract = 0;
    int fault = 0;
    float env0 = 0.0f;

    if (late > r->max_late) {
        r->max_late = late;
    }
    r->sum_late += late;
    if (late >= r->period) {
        r->late_samples++;      /* the next sample was already due */
    }
    if (r->t_first_fed == 0) {
        r->t_first_fed = now;
    }
    r->t_last_fed = now;

    for (int ch = 0; ch < EMG_REPLAY_CHANNELS; ch++) {
        uint16_t raw = emg_replay_stream_sample(EMG_REPLAY_STREAM_RECORD, n, ch);
        float level;

        r->fed_fnv = fnv_u16(r->fed_fnv, raw);
        float env = emg_dsp_chain_step(&r->chain[ch], (float)raw);
        if (ch == 0) {
            env0 = env;
        }
        r->ch_cls[ch] = emg_classify_step(r->ch_cls[ch], env, r->baseline[ch],
                                          r->mvc[ch], &level, &fault);
        if (r->ch_cls[ch] == EMG_CONTRACT) {
            any_contract = 1;
        }
    }

    if (n == EMG_REPLAY_ONSET_N) {
        log_event(r, EMG_REPLAY_EV_ONSET_INPUT, 0, 0, phase, n, due, now, env0);
    } else if (n == EMG_REPLAY_RELEASE_N) {
        log_event(r, EMG_REPLAY_EV_RELEASE_INPUT, 0, 0, phase, n, due, now, env0);
    }

    if (fault) {
        /* Fail safe in memory only: class REST, replay stops. No actuator. */
        log_event(r, EMG_REPLAY_EV_FAULT, (uint8_t)r->cls, EMG_REST, phase, n, due, now, env0);
        r->fault = 1;
        r->cls = EMG_REST;
        r->done = 1;
        return;
    }

    int agg = any_contract ? EMG_CONTRACT : EMG_REST;
    if (agg != r->cls) {
        log_event(r, EMG_REPLAY_EV_DECISION, (uint8_t)r->cls, (uint8_t)agg, phase, n, due,
                  now, env0);
        r->cls = agg;
        if (agg == EMG_REST && n >= EMG_REPLAY_RELEASE_N) {
            r->release_decided = 1;
        }
    }
}

void emg_replay_poll(struct emg_replay *r, uint64_t now)
{
    r->polls++;
    if (!r->armed || r->done) {
        return;
    }
    r->polls_armed++;
    if (r->last_poll != 0 && now > r->last_poll && now - r->last_poll > r->max_gap) {
        r->max_gap = now - r->last_poll;
    }
    r->last_poll = now;

    uint8_t phase = (uint8_t)r->phase;
    uint32_t batch = 0;

    while (r->next_n < EMG_REPLAY_TOTAL && !r->done) {
        uint32_t n = r->next_n;
        uint64_t due = r->t_arm + ((uint64_t)n * r->clock_hz) / EMG_REPLAY_FS_HZ;

        if (now < due) {
            break;
        }
        if (batch >= EMG_REPLAY_MAX_BATCH) {
            r->batch_caps++;    /* still behind: the next poll goes on */
            break;
        }
        feed_sample(r, n, due, now, phase);
        r->next_n = n + 1;
        batch++;
    }
    if (batch) {
        r->polls_fed++;
        if (batch > r->max_batch) {
            r->max_batch = batch;
        }
    }
    if (r->next_n >= EMG_REPLAY_TOTAL) {
        r->done = 1;
    }
}

/* ============================================================================
 * Report (task context, poll source stopped)
 * ============================================================================ */

static uint64_t counts_to_us(uint64_t c, uint64_t hz)
{
    if (hz == 0) {
        return 0;
    }
    return (c / hz) * 1000000ull + ((c % hz) * 1000000ull) / hz;
}

static const char *phase_name(int p)
{
    switch (p) {
    case EMG_REPLAY_PH_NONE:        return "none";
    case EMG_REPLAY_PH_PROMPT:      return "prompt";
    case EMG_REPLAY_PH_GENERATING:  return "generating";
    case EMG_REPLAY_PH_PAUSED:      return "paused";
    case EMG_REPLAY_PH_RESUMED:     return "resumed";
    case EMG_REPLAY_PH_DONE:        return "done";
    default:                        return "invalid";
    }
}

static const char *kind_name(int k)
{
    switch (k) {
    case EMG_REPLAY_KIND_BASELINE:  return "baseline";
    case EMG_REPLAY_KIND_GENERATE:  return "generate";
    case EMG_REPLAY_KIND_PAUSE:     return "pause";
    default:                        return "invalid";
    }
}

static const char *event_name(int k)
{
    switch (k) {
    case EMG_REPLAY_EV_ONSET_INPUT:   return "onset_input";
    case EMG_REPLAY_EV_RELEASE_INPUT: return "release_input";
    case EMG_REPLAY_EV_DECISION:      return "decision";
    case EMG_REPLAY_EV_FAULT:         return "fault";
    default:                          return "invalid";
    }
}

static const char *cls_name(int c)
{
    return c == EMG_CONTRACT ? "CONTRACT" : "REST";
}

static void put_opt(const char *key, int have, uint64_t v)
{
    if (have) {
        RP_PRINTF(" %s=%llu", key, (unsigned long long)v);
    } else {
        RP_PRINTF(" %s=none", key);
    }
}

static void put_phase(const struct emg_replay_run *run, const char *name, uint64_t t)
{
    if (t == 0 || t < run->epoch) {
        return;
    }
    RP_PRINTF("EMGPROBE: v=%d phase run=%s name=%s t_us=%llu\n", EMG_REPLAY_FORMAT,
              run->label, name,
              (unsigned long long)counts_to_us(t - run->epoch, run->clock_hz));
}

void emg_replay_print_trace(void)
{
    RP_PRINTF("EMGPROBE: v=%d trace fs_hz=%u channels=%d samples=%u rest=%u ramp=%u hold=%u "
              "tail=%u onset_n=%u release_n=%u fnv=%u\n",
              EMG_REPLAY_FORMAT, EMG_REPLAY_FS_HZ, EMG_REPLAY_CHANNELS, EMG_REPLAY_TOTAL,
              EMG_REPLAY_REST_SAMPLES, EMG_REPLAY_RAMP_SAMPLES, EMG_REPLAY_HOLD_SAMPLES,
              EMG_REPLAY_TAIL_SAMPLES, EMG_REPLAY_ONSET_N, EMG_REPLAY_RELEASE_N,
              (unsigned)emg_replay_trace_fnv1a());
}

int emg_replay_report(const struct emg_replay *r, const struct emg_replay_run *run)
{
    const struct emg_replay_event *rel_in = NULL;   /* release sample fed */
    const struct emg_replay_event *on_dec = NULL;   /* REST -> CONTRACT in the burst */
    const struct emg_replay_event *rel_dec = NULL;  /* CONTRACT -> REST after release */
    uint32_t false_contract = 0, false_rest = 0;
    uint64_t hz = run->clock_hz;
    uint32_t trace_fnv = emg_replay_trace_fnv1a();
    int was_armed = r->clock_hz != 0;

    for (uint32_t i = 0; i < r->n_events; i++) {
        const struct emg_replay_event *e = &r->ev[i];

        if (e->kind == EMG_REPLAY_EV_RELEASE_INPUT) {
            rel_in = e;
        } else if (e->kind == EMG_REPLAY_EV_DECISION && e->to == EMG_CONTRACT) {
            if (e->n < EMG_REPLAY_ONSET_N || e->n >= EMG_REPLAY_RELEASE_N) {
                false_contract++;       /* activation with no contraction in the input */
            } else if (!on_dec) {
                on_dec = e;
            }
        } else if (e->kind == EMG_REPLAY_EV_DECISION && e->to == EMG_REST) {
            if (e->n < EMG_REPLAY_RELEASE_N) {
                false_rest++;           /* dropout while the input still contracts */
            } else if (!rel_dec) {
                rel_dec = e;
            }
        }
    }

    uint32_t dropped = EMG_REPLAY_TOTAL - (r->next_n > EMG_REPLAY_TOTAL ? EMG_REPLAY_TOTAL
                                                                        : r->next_n);
    int missed_onset = on_dec == NULL;
    int missed_release = rel_dec == NULL;

    /* Was the release inside the window under test? Decided from DUE times.
     * They are fixed by the schedule, so a starved poll cannot move a release
     * out of the window and turn a miss into "no overlap".
     *   pause     the release sample was due before the pause ended
     *   generate  the release decision's sample was due before generation ended
     *             (with no decision: the release sample) */
    uint64_t rel_due = was_armed
        ? r->t_arm + ((uint64_t)EMG_REPLAY_RELEASE_N * r->clock_hz) / EMG_REPLAY_FS_HZ : 0;
    int overlap = -1;
    if (run->kind == EMG_REPLAY_KIND_GENERATE) {
        overlap = was_armed && run->t_gen_end != 0 &&
                  (rel_dec ? rel_dec->due : rel_due) < run->t_gen_end;
    } else if (run->kind == EMG_REPLAY_KIND_PAUSE) {
        overlap = was_armed && run->t_pause_end != 0 && rel_due < run->t_pause_end;
    }
    /* Where the feeds really happened: the phase each poll saw. */
    int fed_while_generating = rel_in && rel_dec &&
                               rel_in->phase == EMG_REPLAY_PH_GENERATING &&
                               rel_dec->phase == EMG_REPLAY_PH_GENERATING;
    int rest_in_pause = run->kind == EMG_REPLAY_KIND_PAUSE && rel_dec &&
                        rel_dec->phase == EMG_REPLAY_PH_PAUSED && run->t_pause_end != 0 &&
                        rel_dec->fed < run->t_pause_end && run->rest_at_resume == 1;
    uint64_t budget = ((uint64_t)EMG_REPLAY_RELEASE_BUDGET_MS * hz) / 1000ull;
    int over_budget = rel_in && rel_dec && rel_dec->fed - rel_in->due > budget;

    int verdict = EMG_REPLAY_FAIL;
    const char *reason;
    if (!was_armed) {
        reason = "not_armed";
    } else if (run->workload_failed) {
        reason = "workload_failed";
    } else if (run->kind == EMG_REPLAY_KIND_PAUSE && run->tokens < 2) {
        reason = "generation_did_not_resume";   /* nothing was held and released */
    } else if (r->fault) {
        reason = "fault";
    } else if (r->events_lost) {
        reason = "events_lost";
    } else if (dropped || run->timed_out) {
        reason = "incomplete";
    } else if (r->fed_fnv != trace_fnv) {
        reason = "trace_mismatch";
    } else if (missed_onset) {
        reason = "missed_onset";
    } else if (false_contract || false_rest) {
        reason = "false_trigger";
    } else if (missed_release) {
        reason = "missed_release";
    } else if (over_budget) {
        /* Seen, but too late on the clock. Tested before the window, so a
         * late release is never filed as a valid "no overlap" run. */
        reason = "release_over_budget";
    } else if (run->kind == EMG_REPLAY_KIND_GENERATE && !overlap) {
        verdict = EMG_REPLAY_NO_OVERLAP;
        reason = "release_outside_generation";
    } else if (run->kind == EMG_REPLAY_KIND_GENERATE && !fed_while_generating) {
        reason = "decision_after_generation";   /* due inside, fed after the end */
    } else if (run->kind == EMG_REPLAY_KIND_PAUSE && !overlap) {
        verdict = EMG_REPLAY_NO_OVERLAP;
        reason = "release_outside_pause";
    } else if (run->kind == EMG_REPLAY_KIND_PAUSE && !rest_in_pause) {
        reason = "no_rest_before_resume";
    } else {
        verdict = EMG_REPLAY_PASS;
        reason = "ok";
    }

    RP_PRINTF("EMGPROBE: v=%d begin run=%s kind=%s clock=%s clock_hz=%llu tick=%s tick_hz=%u "
              "fs_hz=%u samples=%u onset_n=%u release_n=%u trace_fnv=%u irq_off_mode=%d\n",
              EMG_REPLAY_FORMAT, run->label, kind_name(run->kind), run->clock_name,
              (unsigned long long)hz, run->tick_name, (unsigned)run->tick_hz,
              EMG_REPLAY_FS_HZ, EMG_REPLAY_TOTAL, EMG_REPLAY_ONSET_N, EMG_REPLAY_RELEASE_N,
              (unsigned)trace_fnv, run->irq_off_mode);
    RP_PRINTF("EMGPROBE: v=%d cal run=%s baseline0_milli=%d mvc0_milli=%d baseline1_milli=%d "
              "mvc1_milli=%d\n", EMG_REPLAY_FORMAT, run->label,
              (int)(r->baseline[0] * 1000.0f), (int)(r->mvc[0] * 1000.0f),
              (int)(r->baseline[1] * 1000.0f), (int)(r->mvc[1] * 1000.0f));

    put_phase(run, "register", run->t_register);
    put_phase(run, "gen_start", run->t_gen_start);
    put_phase(run, "first_token", run->t_first_token);
    put_phase(run, "pause_begin", run->t_pause_begin);
    put_phase(run, "arm", was_armed ? r->t_arm : 0);
    put_phase(run, "pause_end", run->t_pause_end);
    put_phase(run, "gen_end", run->t_gen_end);
    put_phase(run, "stop", run->t_stop);

    for (uint32_t i = 0; i < r->n_events; i++) {
        const struct emg_replay_event *e = &r->ev[i];
        int dec = e->kind == EMG_REPLAY_EV_DECISION || e->kind == EMG_REPLAY_EV_FAULT;

        RP_PRINTF("EMGPROBE: v=%d event run=%s seq=%u kind=%s n=%u from=%s to=%s due_us=%llu "
                  "fed_us=%llu phase=%s env_milli=%d\n",
                  EMG_REPLAY_FORMAT, run->label, (unsigned)i, event_name(e->kind),
                  (unsigned)e->n, dec ? cls_name(e->from) : "-", dec ? cls_name(e->to) : "-",
                  (unsigned long long)counts_to_us(e->due - run->epoch, hz),
                  (unsigned long long)counts_to_us(e->fed - run->epoch, hz),
                  phase_name(e->phase), (int)e->env_milli);
    }

    /* Latency. A value that was not observed prints as "none", never 0. */
    RP_PRINTF("EMGPROBE: v=%d latency run=%s", EMG_REPLAY_FORMAT, run->label);
    put_opt("release_due_us", rel_in != NULL,
            rel_in ? counts_to_us(rel_in->due - run->epoch, hz) : 0);
    put_opt("release_fed_us", rel_in != NULL,
            rel_in ? counts_to_us(rel_in->fed - run->epoch, hz) : 0);
    put_opt("release_input_late_us", rel_in != NULL,
            rel_in ? counts_to_us(rel_in->fed - rel_in->due, hz) : 0);
    put_opt("decision_n", rel_dec != NULL, rel_dec ? rel_dec->n : 0);
    put_opt("decision_fed_us", rel_dec != NULL,
            rel_dec ? counts_to_us(rel_dec->fed - run->epoch, hz) : 0);
    put_opt("decision_late_us", rel_dec != NULL,
            rel_dec ? counts_to_us(rel_dec->fed - rel_dec->due, hz) : 0);
    put_opt("latency_record_us", rel_dec != NULL,
            rel_dec ? ((uint64_t)(rel_dec->n - EMG_REPLAY_RELEASE_N) * 1000000ull) /
                      EMG_REPLAY_FS_HZ : 0);
    put_opt("latency_clock_us", rel_dec != NULL && rel_in != NULL,
            (rel_dec && rel_in) ? counts_to_us(rel_dec->fed - rel_in->due, hz) : 0);
    put_opt("onset_decision_n", on_dec != NULL, on_dec ? on_dec->n : 0);
    put_opt("onset_latency_record_us", on_dec != NULL,
            on_dec ? ((uint64_t)(on_dec->n - EMG_REPLAY_ONSET_N) * 1000000ull) /
                     EMG_REPLAY_FS_HZ : 0);
    RP_PRINTF(" budget_us=%u\n", (unsigned)(EMG_REPLAY_RELEASE_BUDGET_MS * 1000u));

    /* Counters are real counts. Times that need a fed sample, or two armed
     * polls, print as "none" when there was none. */
    uint32_t fed = EMG_REPLAY_TOTAL - dropped;
    RP_PRINTF("EMGPROBE: v=%d samples run=%s fed=%u dropped=%u late=%u", EMG_REPLAY_FORMAT,
              run->label, (unsigned)fed, (unsigned)dropped, (unsigned)r->late_samples);
    put_opt("max_late_us", fed != 0, counts_to_us(r->max_late, hz));
    put_opt("mean_late_us", fed != 0, fed ? counts_to_us(r->sum_late / fed, hz) : 0);
    RP_PRINTF(" max_batch=%u batch_caps=%u polls=%u polls_armed=%u polls_fed=%u",
              (unsigned)r->max_batch, (unsigned)r->batch_caps, (unsigned)r->polls,
              (unsigned)r->polls_armed, (unsigned)r->polls_fed);
    put_opt("max_gap_us", r->polls_armed >= 2, counts_to_us(r->max_gap, hz));
    put_opt("record_span_us", fed != 0, counts_to_us(r->t_last_fed - r->t_first_fed, hz));
    put_opt("window_us", run->t_stop > run->t_register,
            counts_to_us(run->t_stop - run->t_register, hz));
    RP_PRINTF(" fed_fnv=%u\n", (unsigned)r->fed_fnv);

    RP_PRINTF("EMGPROBE: v=%d model run=%s tokens_asked=%u tokens=%u gen_rc=%d "
              "workload_failed=%d pause_ms=%u",
              EMG_REPLAY_FORMAT, run->label, (unsigned)run->tokens_asked,
              (unsigned)run->tokens, run->gen_rc, run->workload_failed ? 1 : 0,
              (unsigned)run->pause_ms);
    put_opt("pause_us", run->t_pause_end != 0 && run->t_pause_end >= run->t_pause_begin,
            counts_to_us(run->t_pause_end - run->t_pause_begin, hz));
    RP_PRINTF(" phase_at_release=%s phase_at_decision=%s",
              rel_in ? phase_name(rel_in->phase) : "none",
              rel_dec ? phase_name(rel_dec->phase) : "none");
    if (overlap < 0) {
        RP_PRINTF(" overlap=na");
    } else {
        RP_PRINTF(" overlap=%d", overlap);
    }
    if (run->kind == EMG_REPLAY_KIND_PAUSE && run->rest_at_resume >= 0) {
        RP_PRINTF(" rest_at_resume=%d\n", run->rest_at_resume);
    } else {
        RP_PRINTF(" rest_at_resume=na\n");
    }

    RP_PRINTF("EMGPROBE: v=%d end run=%s events=%u events_lost=%u missed_onset=%d "
              "missed_release=%d false_contract=%u false_rest=%u fault=%d timed_out=%d "
              "verdict=%s reason=%s\n",
              EMG_REPLAY_FORMAT, run->label, (unsigned)r->n_events, (unsigned)r->events_lost,
              missed_onset, missed_release, (unsigned)false_contract, (unsigned)false_rest,
              r->fault, run->timed_out,
              verdict == EMG_REPLAY_PASS ? "PASS"
                  : (verdict == EMG_REPLAY_NO_OVERLAP ? "NO_OVERLAP" : "FAIL"),
              reason);
    return verdict;
}
