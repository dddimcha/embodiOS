#ifndef EMBODIOS_EMG_REPLAY_H
#define EMBODIOS_EMG_REPLAY_H
/* EMG release replay: one fixed synthetic record, REST -> CONTRACT -> REST,
 * played against a monotonic clock while something else runs or stalls.
 *
 * Simulation only. This code owns a private signal chain and classifier
 * state (embodios/emg_core.h). It never reads the hardware source and has
 * no path to actuator_init/set/estop: the only output is an event log in
 * memory. It uses no kernel service, so the kernel probe (cmd_emgprobe.c)
 * and the Linux harness (tools/linux-release-replay) build this same file.
 *
 * Two time scales are kept apart on purpose:
 *   record time  sample index / fs. Fixed by the record and the algorithm.
 *   clock time   the caller's monotonic clock. Sample n is DUE at
 *                t_arm + n / fs and FED when a poll processes it.
 */
#include <stdint.h>
#include <embodios/emg.h>
#include <embodios/emg_core.h>

#define EMG_REPLAY_FORMAT         1
#define EMG_REPLAY_FS_HZ          1000u
#define EMG_REPLAY_CHANNELS       2

/* The record, in samples at EMG_REPLAY_FS_HZ. */
#define EMG_REPLAY_REST_SAMPLES   300u    /* idle noise */
#define EMG_REPLAY_RAMP_SAMPLES   150u    /* contraction ramps up */
#define EMG_REPLAY_HOLD_SAMPLES   350u    /* full contraction */
#define EMG_REPLAY_TAIL_SAMPLES   600u    /* idle noise after the release */
#define EMG_REPLAY_ONSET_N        EMG_REPLAY_REST_SAMPLES
#define EMG_REPLAY_RELEASE_N      (EMG_REPLAY_REST_SAMPLES + EMG_REPLAY_RAMP_SAMPLES + \
                                   EMG_REPLAY_HOLD_SAMPLES)
#define EMG_REPLAY_TOTAL          (EMG_REPLAY_RELEASE_N + EMG_REPLAY_TAIL_SAMPLES)

#define EMG_REPLAY_CAL_SAMPLES    2000u   /* per calibration phase */
#define EMG_REPLAY_CAL_SKIP       200u    /* filter transient, not averaged */
#define EMG_REPLAY_WARMUP_SAMPLES 300u    /* idle pre-roll before every run */

/* A release decided later than this on the clock, counted from the time the
 * release sample was due, fails the run. Same budget as `emgtest synthetic`. */
#define EMG_REPLAY_RELEASE_BUDGET_MS 100u

#define EMG_REPLAY_MAX_BATCH      32u     /* samples one poll may catch up */
#define EMG_REPLAY_MAX_EVENTS     24u

/* Integer-only sample streams. Each is a pure function of (n, ch), so a
 * host script can rebuild the same counts bit for bit. */
enum {
    EMG_REPLAY_STREAM_RECORD = 0,   /* the REST -> CONTRACT -> REST record */
    EMG_REPLAY_STREAM_CAL_REST,     /* calibration: idle */
    EMG_REPLAY_STREAM_CAL_MVC,      /* calibration: full contraction */
    EMG_REPLAY_STREAM_WARMUP,       /* idle pre-roll */
};

/* What the other workload is doing. Written by the caller, read by a poll
 * and stored with every event. */
enum {
    EMG_REPLAY_PH_NONE = 0,     /* no model in this run */
    EMG_REPLAY_PH_PROMPT,       /* generation started, no token yet */
    EMG_REPLAY_PH_GENERATING,   /* tokens are being produced */
    EMG_REPLAY_PH_PAUSED,       /* generator held inside its token callback */
    EMG_REPLAY_PH_RESUMED,      /* generator released after the pause */
    EMG_REPLAY_PH_DONE,         /* generation returned */
};

enum {
    EMG_REPLAY_KIND_BASELINE = 0,   /* no model */
    EMG_REPLAY_KIND_GENERATE,       /* record plays during normal generation */
    EMG_REPLAY_KIND_PAUSE,          /* record plays while the generator is held */
};

enum {
    EMG_REPLAY_EV_ONSET_INPUT = 1,  /* first sample of the contraction was fed */
    EMG_REPLAY_EV_RELEASE_INPUT,    /* first sample after the release was fed */
    EMG_REPLAY_EV_DECISION,         /* aggregate class changed */
    EMG_REPLAY_EV_FAULT,            /* absurd envelope: replay stopped, class REST */
};

enum {
    EMG_REPLAY_PASS = 0,
    EMG_REPLAY_FAIL = 1,
    EMG_REPLAY_NO_OVERLAP = 2,      /* the release was not due inside the window under test */
};

struct emg_replay_event {
    uint8_t  kind;
    uint8_t  from;          /* decision only: emg_class_t */
    uint8_t  to;
    uint8_t  phase;         /* phase seen by the poll that fed sample n */
    uint32_t n;             /* sample index in the record */
    uint64_t due;           /* clock counts: when sample n was due */
    uint64_t fed;           /* clock counts: when the poll that fed it ran */
    int32_t  env_milli;     /* channel 0 envelope x 1000 */
};

struct emg_replay {
    /* Private pipeline. */
    struct emg_dsp_chain chain[EMG_REPLAY_CHANNELS];
    emg_class_t ch_cls[EMG_REPLAY_CHANNELS];
    float baseline[EMG_REPLAY_CHANNELS];
    float mvc[EMG_REPLAY_CHANNELS];
    int   calibrated;

    /* Schedule: written by emg_replay_arm before `armed` is set. */
    uint64_t t_arm;             /* clock counts of sample 0 */
    uint64_t clock_hz;
    uint64_t period;            /* clock counts per sample */

    /* Caller -> poll. */
    volatile int armed;
    volatile int phase;

    /* Poll -> caller. A caller may read these while a run is live. */
    volatile int done;              /* the whole record was fed, or a fault stopped it */
    volatile int release_decided;   /* CONTRACT -> REST seen at or after the release */
    volatile int cls;               /* current aggregate class */

    /* Poll-owned. Read them only after the poll source is stopped. */
    uint32_t next_n;
    uint32_t polls;             /* every poll */
    uint32_t polls_armed;       /* polls that saw the record armed and unfinished */
    uint32_t polls_fed;         /* polls that fed at least one sample */
    uint32_t late_samples;      /* fed one sample period or more after due */
    uint32_t max_batch;
    uint32_t batch_caps;        /* polls that stopped at EMG_REPLAY_MAX_BATCH */
    uint64_t max_late;          /* clock counts */
    uint64_t sum_late;
    uint64_t last_poll;         /* clock counts of the previous armed poll */
    uint64_t max_gap;           /* longest interval between two armed polls */
    uint64_t t_first_fed;
    uint64_t t_last_fed;
    uint32_t fed_fnv;           /* FNV-1a of every count actually fed */
    int      fault;
    uint32_t n_events;
    uint32_t events_lost;
    struct emg_replay_event ev[EMG_REPLAY_MAX_EVENTS];
};

/* One run as the caller saw it. Clock values are raw counts; 0 = never. */
struct emg_replay_run {
    const char *label;          /* "baseline", "generate", "pause", ... */
    int         kind;
    const char *clock_name;
    uint64_t    clock_hz;       /* counts per second of every clock value below */
    const char *tick_name;
    uint32_t    tick_hz;        /* nominal poll rate */
    uint64_t    epoch;          /* all printed times are relative to this */
    uint64_t    t_register;     /* poll source started */
    uint64_t    t_gen_start;
    uint64_t    t_first_token;
    uint64_t    t_pause_begin;
    uint64_t    t_pause_end;
    uint64_t    t_gen_end;
    uint64_t    t_stop;         /* poll source stopped */
    uint32_t    tokens;         /* token callbacks */
    uint32_t    tokens_asked;
    int         gen_rc;
    int         workload_failed;    /* the generator or command ended in an error */
    uint32_t    pause_ms;       /* requested pause window */
    int         rest_at_resume; /* caller's own look at release_decided right
                                 * before the generator resumed: 1, 0, or -1 n/a */
    int         timed_out;      /* the caller stopped waiting for the record */
    int         irq_off_mode;   /* 1 if the workload masks interrupts per token */
};

/* Record access (task context or host). */
uint16_t emg_replay_stream_sample(int stream, uint32_t n, int ch);
uint32_t emg_replay_trace_fnv1a(void);

/* Task context, poll source stopped. */
void emg_replay_init(struct emg_replay *r);
int  emg_replay_calibrate(struct emg_replay *r);    /* 0 ok, -1 rejected */
void emg_replay_prepare(struct emg_replay *r);      /* reset + warm up, disarmed */
void emg_replay_arm(struct emg_replay *r, uint64_t t0, uint64_t clock_hz);
void emg_replay_disarm(struct emg_replay *r);

/* The poll. Interrupt safe: bounded work, no output, no allocation, no
 * lock, no blocking call. `now` is the caller's monotonic clock. */
void emg_replay_poll(struct emg_replay *r, uint64_t now);

/* Task context, poll source stopped. Prints the machine-readable block
 * for one run and returns EMG_REPLAY_PASS / _FAIL / _NO_OVERLAP. */
void emg_replay_print_trace(void);
int  emg_replay_report(const struct emg_replay *r, const struct emg_replay_run *run);

#endif /* EMBODIOS_EMG_REPLAY_H */
