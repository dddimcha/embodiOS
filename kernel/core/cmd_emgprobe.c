/* EMBODIOS emgprobe: does the classifier see a release while the model
 * generates or is held, and how long does that take?
 *
 *   emgprobe trace              print the record parameters and checksum
 *   emgprobe baseline           record alone, no model
 *   emgprobe generate [tokens]  record starts at the first token of a
 *                               normal generation
 *   emgprobe pause [ms]         generator held inside its first-token
 *                               callback for a fixed window; record starts
 *                               at the start of that window
 *   emgprobe all [tokens] [ms]  the three runs in that order
 *
 * Simulation only, for QEMU and bench builds without an actuator driver.
 *   - Input: the integer record in core/emg/replay.c. The hardware source
 *     (emg_hw_read) is never read.
 *   - Output: an event log in memory. Nothing here calls actuator_init,
 *     actuator_set or actuator_estop, directly or through the classifier
 *     (emg_classify_step is pure). The global EMG state used by emg,
 *     emgtest and m0demo is not read or written.
 *   - The model: its tokens are discarded. No reply text reaches any state.
 *   - A build with a real actuator driver is refused before any driver or
 *     EMG call.
 *
 * Timing. The record is scheduled on a free-running clock (HPET on x86-64
 * when present, else TSC; CNTVCT on aarch64). The rt_timer callback feeds
 * every sample that is due, so the release arrives on the clock whether or
 * not the model task makes progress. The pause window is fixed: it does not
 * wait for the decision. The timer callback prints nothing, allocates
 * nothing and takes no lock; this command prints nothing while a record
 * plays, because console output masks interrupts.
 */

#include <embodios/emg_replay.h>
#include <embodios/motor.h>
#include <embodios/streaming_inference.h>
#include <embodios/rt_timer.h>
#include <embodios/console.h>
#include <embodios/spinlock.h>
#include <embodios/tsc.h>
#include <embodios/types.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__)
#include <embodios/hpet.h>
#include <embodios/lapic_timer.h>
#endif

/* core/emg/emg.c. Both only read memory; neither calls a driver. */
extern int emg_actuator_is_stub(void);
extern int emg_rt_is_active(void);

#if defined(BOARD_HAS_EMG_HW) && BOARD_HAS_EMG_HW
#define EMGPROBE_REAL_HW 1      /* real ADC + actuator drivers are linked */
#else
#define EMGPROBE_REAL_HW 0
#endif

#define EMGPROBE_MAX_TOKENS     64
#define EMGPROBE_GEN_TOKENS     32      /* default length of the generate run */
#define EMGPROBE_PAUSE_TOKENS   3       /* pause run: enough to see it resume */
#define EMGPROBE_PAUSE_MS       2000    /* default pause window */
#define EMGPROBE_PAUSE_MS_MIN   100
#define EMGPROBE_PAUSE_MS_MAX   20000
#define EMGPROBE_LEAD_MS        20      /* arm -> sample 0 */

struct probe_ctx {
    struct emg_replay_run run;
    uint64_t pause_counts;
    uint64_t lead_counts;
};

static struct emg_replay probe_replay;
static int probe_ready;                     /* init + private calibration done */
static int probe_active;                    /* a run owns the rt callback */
static int probe_out[EMGPROBE_MAX_TOKENS];  /* discarded model output */

/* ============================================================================
 * Clock
 * ============================================================================ */

static int         clk_use_hpet;
static uint64_t    clk_hz;
static const char *clk_name = "none";

/* Free-running counter; safe in interrupt context (one register read). */
static inline uint64_t clk_now(void)
{
#if defined(__x86_64__)
    if (clk_use_hpet) {
        return hpet_read_counter();
    }
#endif
    return rdtsc();
}

/* x86-64: the TSC rate comes from a busy loop and can be far off under
 * emulation, so prefer the HPET, which also calibrates the LAPIC tick. Only
 * a 64-bit HPET counter is used: every deadline here is an absolute compare,
 * and a 32-bit counter wraps within minutes. */
static int clk_select(void)
{
    clk_use_hpet = 0;
#if defined(__x86_64__)
    if (hpet_is_available() && (hpet_detect_features() & HPET_FEATURE_64BIT) &&
        hpet_get_frequency() >= 1000000ULL) {
        clk_use_hpet = 1;
        clk_hz = hpet_get_frequency();
        clk_name = "hpet";
    } else {
        clk_hz = tsc_get_frequency();
        clk_name = "tsc";
    }
#else
    clk_hz = tsc_get_frequency();
    clk_name = "cntvct";
#endif
    if (clk_hz < 1000000ULL) {
        return -1;
    }
    /* The counter must move, and 0 is reserved for "never happened". */
    uint64_t a = clk_now();
    for (int i = 0; i < 1000000; i++) {
        if (clk_now() != a) {
            return a != 0 ? 0 : -1;
        }
        cpu_relax();
    }
    return -1;
}

static const char *tick_source(void)
{
#if defined(__x86_64__)
    return lapic_timer_active() ? "lapic" : "pit";
#else
    return "cntp";
#endif
}

/* ============================================================================
 * Timer callback and task-side handoff
 * ============================================================================ */

/* Tick IRQ context. emg_replay_poll does bounded work and has no output,
 * allocation, lock or blocking call. rt_timer's `tick` is a sequence
 * number, not a time, so it is ignored. */
static void probe_rt_cb(uint64_t tick, void *arg)
{
    (void)tick;
    (void)arg;
    emg_replay_poll(&probe_replay, clk_now());
}

static void probe_arm(uint64_t t0)
{
    unsigned long flags = arch_irq_save();
    emg_replay_arm(&probe_replay, t0, clk_hz);
    arch_irq_restore(flags);
}

/* Single exit for every path that registered the callback. rt_timer masks
 * the tick while it edits its table, so after this returns the callback
 * is not running and will not run again. */
static void probe_stop(void)
{
    rt_timer_unregister(probe_rt_cb);
    emg_replay_disarm(&probe_replay);
    probe_replay.phase = EMG_REPLAY_PH_NONE;
    probe_active = 0;
}

/* Task context, called synchronously by the generator for each token. The
 * token value is ignored: model output never reaches the pipeline. */
static void probe_token_cb(int token, void *arg)
{
    struct probe_ctx *ctx = arg;
    uint64_t now = clk_now();

    (void)token;
    if (++ctx->run.tokens != 1) {
        return;
    }
    ctx->run.t_first_token = now;

    if (ctx->run.kind != EMG_REPLAY_KIND_PAUSE) {
        probe_replay.phase = EMG_REPLAY_PH_GENERATING;
        probe_arm(now + ctx->lead_counts);
        return;
    }

    /* Hold the generator here for a fixed window. The window is set by the
     * clock alone; it does not look at the classifier. Interrupts stay on. */
    ctx->run.t_pause_begin = now;
    probe_replay.phase = EMG_REPLAY_PH_PAUSED;
    probe_arm(now + ctx->lead_counts);

    uint64_t end = now + ctx->pause_counts;
    while (clk_now() < end) {
        cpu_relax();
    }

    /* The resume instant. With the tick masked, record what the classifier
     * had decided, the time, and the phase change as one step. */
    unsigned long flags = arch_irq_save();
    ctx->run.rest_at_resume = probe_replay.release_decided ? 1 : 0;
    ctx->run.t_pause_end = clk_now();
    probe_replay.phase = EMG_REPLAY_PH_RESUMED;
    arch_irq_restore(flags);
}

/* ============================================================================
 * One run
 * ============================================================================ */

static int probe_run(int kind, const char *label, uint32_t tokens, uint32_t pause_ms)
{
    struct probe_ctx ctx;
    int prompt[8], prompt_len = 0;

    memset(&ctx, 0, sizeof(ctx));
    ctx.run.label = label;
    ctx.run.kind = kind;
    ctx.run.clock_name = clk_name;
    ctx.run.clock_hz = clk_hz;
    ctx.run.tick_name = tick_source();
    ctx.run.tick_hz = rt_timer_get_tick_hz();
    ctx.run.rest_at_resume = -1;
    ctx.lead_counts = (clk_hz * EMGPROBE_LEAD_MS) / 1000ULL;

    if (kind != EMG_REPLAY_KIND_BASELINE) {
        deterministic_config_t det;

        /* Loads the model on first use and prints; no timer is running yet. */
        prompt_len = motor_prepare_probe(prompt, 8);
        if (prompt_len <= 0 || prompt_len > 8) {
            console_printf("EMGPROBE: v=%d error run=%s reason=model_unavailable\n",
                           EMG_REPLAY_FORMAT, label);
            return EMG_REPLAY_FAIL;
        }
        ctx.run.tokens_asked = tokens;
        if (kind == EMG_REPLAY_KIND_PAUSE) {
            ctx.run.pause_ms = pause_ms;
            ctx.pause_counts = (clk_hz * pause_ms) / 1000ULL;
        }
        if (streaming_inference_get_deterministic(&det) == 0 && det.interrupt_disable) {
            ctx.run.irq_off_mode = 1;   /* reported, not changed */
        }
    }

    emg_replay_prepare(&probe_replay);
    probe_replay.phase = (kind == EMG_REPLAY_KIND_BASELINE) ? EMG_REPLAY_PH_NONE
                                                            : EMG_REPLAY_PH_PROMPT;

    /* Host-visible marker for the clock scale check; printed before the
     * timed window opens. */
    console_printf("EMGPROBE: v=%d mark run=%s name=open clock_us=0\n", EMG_REPLAY_FORMAT,
                   label);
    console_flush();

    ctx.run.epoch = clk_now();
    if (rt_timer_register(probe_rt_cb, 1000000U / EMG_REPLAY_FS_HZ, NULL) != 0) {
        console_printf("EMGPROBE: v=%d error run=%s reason=rt_timer_register\n",
                       EMG_REPLAY_FORMAT, label);
        return EMG_REPLAY_FAIL;
    }
    probe_active = 1;
    ctx.run.t_register = clk_now();

    /* No console output from here to probe_stop(). */
    if (kind == EMG_REPLAY_KIND_BASELINE) {
        probe_arm(clk_now() + ctx.lead_counts);
    } else {
        ctx.run.t_gen_start = clk_now();
        ctx.run.gen_rc = streaming_inference_generate_cb(prompt, prompt_len, probe_out,
                                                         (int)tokens, probe_token_cb, &ctx,
                                                         NULL, NULL);
        /* End of generation: the time and the phase change as one step, so
         * no poll can tag an event "generating" after this instant. */
        unsigned long flags = arch_irq_save();
        ctx.run.t_gen_end = clk_now();
        probe_replay.phase = EMG_REPLAY_PH_DONE;
        arch_irq_restore(flags);
        ctx.run.workload_failed = ctx.run.gen_rc < 0;
    }

    /* Let an armed record finish, bounded by the clock (never by ticks, so
     * a dead tick source ends in a timeout, not a hang). */
    if (probe_replay.armed) {
        uint64_t span = ((uint64_t)EMG_REPLAY_TOTAL * clk_hz) / EMG_REPLAY_FS_HZ;
        uint64_t deadline = clk_now() + 3 * span + clk_hz;

        while (!probe_replay.done && clk_now() < deadline) {
            cpu_relax();
        }
        if (!probe_replay.done) {
            ctx.run.timed_out = 1;
        }
    }

    probe_stop();
    ctx.run.t_stop = clk_now();

    console_printf("EMGPROBE: v=%d mark run=%s name=close clock_us=%llu\n", EMG_REPLAY_FORMAT,
                   label, (unsigned long long)(((ctx.run.t_stop - ctx.run.epoch) / clk_hz) *
                   1000000ULL + (((ctx.run.t_stop - ctx.run.epoch) % clk_hz) * 1000000ULL) /
                   clk_hz));
    console_flush();

    return emg_replay_report(&probe_replay, &ctx.run);
}

/* ============================================================================
 * Command
 * ============================================================================ */

static void emgprobe_usage(void)
{
    console_printf("emgprobe all [tokens] [ms]   baseline, generate, pause (simulation only)\n");
    console_printf("emgprobe baseline            synthetic release replay, no model\n");
    console_printf("emgprobe generate [tokens]   replay during generation (default %d)\n",
                   EMGPROBE_GEN_TOKENS);
    console_printf("emgprobe pause [ms]          replay while the generator is held "
                   "(default %d)\n", EMGPROBE_PAUSE_MS);
    console_printf("emgprobe trace               record parameters and checksum\n");
}

static uint32_t parse_bounded(const char *s, uint32_t def, uint32_t lo, uint32_t hi)
{
    if (!s) {
        return def;
    }
    unsigned long v = strtoul(s, NULL, 10);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (uint32_t)v;
}

void cmd_emgprobe_dispatch(const char *args)
{
    char buf[96];
    char *argv[4];
    int argc = 0;
    unsigned int bi = 0;

    /* Refusals come first: nothing below runs on a build that can move
     * hardware. The first test is a compile-time constant, the second
     * compares addresses fixed at link time; neither calls a driver. */
    if (EMGPROBE_REAL_HW || !emg_actuator_is_stub()) {
        console_printf("EMGPROBE: v=%d refused reason=real_actuator_build\n",
                       EMG_REPLAY_FORMAT);
        return;
    }
    if (probe_active || emg_rt_is_active()) {
        console_printf("EMGPROBE: v=%d refused reason=rt_loop_active\n", EMG_REPLAY_FORMAT);
        return;
    }

    while (args && *args && bi < sizeof(buf) - 1) {
        buf[bi++] = *args++;
    }
    buf[bi] = '\0';
    for (char *s = buf; *s && argc < 4;) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        argv[argc++] = s;
        while (*s && *s != ' ' && *s != '\t') s++;
        if (*s) *s++ = '\0';
    }
    if (argc == 0) {
        emgprobe_usage();
        return;
    }
    if (strcmp(argv[0], "trace") == 0) {
        emg_replay_print_trace();
        return;
    }

    int do_base = 0, do_gen = 0, do_pause = 0;
    const char *a_tokens = NULL, *a_pause = NULL;
    if (strcmp(argv[0], "all") == 0) {
        do_base = do_gen = do_pause = 1;
        a_tokens = argc > 1 ? argv[1] : NULL;
        a_pause = argc > 2 ? argv[2] : NULL;
    } else if (strcmp(argv[0], "baseline") == 0) {
        do_base = 1;
    } else if (strcmp(argv[0], "generate") == 0) {
        do_gen = 1;
        a_tokens = argc > 1 ? argv[1] : NULL;
    } else if (strcmp(argv[0], "pause") == 0) {
        do_pause = 1;
        a_pause = argc > 1 ? argv[1] : NULL;
    } else {
        emgprobe_usage();
        return;
    }
    uint32_t tokens = parse_bounded(a_tokens, EMGPROBE_GEN_TOKENS, 2, EMGPROBE_MAX_TOKENS);
    uint32_t pause_ms = parse_bounded(a_pause, EMGPROBE_PAUSE_MS, EMGPROBE_PAUSE_MS_MIN,
                                      EMGPROBE_PAUSE_MS_MAX);

    if (clk_select() != 0) {
        console_printf("EMGPROBE: v=%d refused reason=no_usable_clock\n", EMG_REPLAY_FORMAT);
        return;
    }
    if (!probe_ready) {
        emg_replay_init(&probe_replay);
        if (emg_replay_calibrate(&probe_replay) != 0) {
            console_printf("EMGPROBE: v=%d error reason=calibration\n", EMG_REPLAY_FORMAT);
            return;
        }
        probe_ready = 1;
    }
    emg_replay_print_trace();

    int runs = 0, pass = 0, fail = 0, no_overlap = 0;
    int v;
    if (do_base) {
        v = probe_run(EMG_REPLAY_KIND_BASELINE, "baseline", 0, 0);
        runs++; pass += v == EMG_REPLAY_PASS; fail += v == EMG_REPLAY_FAIL;
        no_overlap += v == EMG_REPLAY_NO_OVERLAP;
    }
    if (do_gen) {
        v = probe_run(EMG_REPLAY_KIND_GENERATE, "generate", tokens, 0);
        runs++; pass += v == EMG_REPLAY_PASS; fail += v == EMG_REPLAY_FAIL;
        no_overlap += v == EMG_REPLAY_NO_OVERLAP;
    }
    if (do_pause) {
        v = probe_run(EMG_REPLAY_KIND_PAUSE, "pause", EMGPROBE_PAUSE_TOKENS, pause_ms);
        runs++; pass += v == EMG_REPLAY_PASS; fail += v == EMG_REPLAY_FAIL;
        no_overlap += v == EMG_REPLAY_NO_OVERLAP;
    }
    console_printf("EMGPROBE: v=%d done runs=%d pass=%d fail=%d no_overlap=%d result=%s\n",
                   EMG_REPLAY_FORMAT, runs, pass, fail, no_overlap,
                   (pass == runs) ? "PASS" : "FAIL");
}
