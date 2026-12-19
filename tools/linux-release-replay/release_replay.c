/* Linux release replay.
 *
 * The record, signal chain, classifier and report of the kernel command
 * `emgprobe`, driven by a Linux thread that sleeps on absolute
 * CLOCK_MONOTONIC deadlines. kernel/core/emg/{replay,dsp,classify}.c are
 * compiled in unchanged, and the output uses the same EMGPROBE lines, so
 * `scripts/emg_release_probe.py --from-log` checks a Linux log the same way.
 *
 * Simulation only. Input: the synthetic record. Output: an event log in
 * memory. No device is opened and nothing can move.
 *
 * Threads:
 *   poll thread      wakes every 1 ms, owns the replay state, calls
 *                    emg_replay_poll(). It prints nothing, allocates nothing
 *                    and takes no lock.
 *   workload thread  (main) stands in for the model: a CPU burner that emits
 *                    a "token" at a fixed interval, or an external command
 *                    whose stdout chunks count as tokens (after a pause only
 *                    output written after the resume counts). It talks to the
 *                    poll thread through one request slot guarded by atomics.
 *
 * This file also builds on macOS (relative sleeps, no scheduling control) so
 * that the logic can be checked there. Such a run is not a Linux result.
 */
#define _GNU_SOURCE
#include <embodios/emg_replay.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NS_PER_S        1000000000ULL
#define PERIOD_NS       (NS_PER_S / EMG_REPLAY_FS_HZ)
#define LEAD_MS         20      /* arm -> sample 0, as in the kernel probe */
#define PAUSE_TOKENS    3       /* pause run: enough to see it resume */
#define MAX_SPIN        64
/* Small fixed stacks: with mlockall(MCL_FUTURE) and the usual 8 MiB memlock
 * limit, default 8 MiB thread stacks cannot be locked and thread creation
 * fails. */
#define THREAD_STACK    (256 * 1024)

/* classify.c also carries the legacy entry point, which reaches the global
 * EMG state and the actuator latch. The replay never calls it. If either
 * symbol is ever reached here, stop at once. */
struct emg_state *emg_state_mut(void)
{
    abort();
}

int actuator_estop(void)
{
    abort();
}

static struct {
    const char *runs;       /* all | baseline | generate | pause */
    const char *workload;   /* spin | cmd */
    const char *cmd;
    const char *trace;
    unsigned tokens, pause_ms, token_ms, spin_threads, gen_timeout_s;
    int rt_prio, poll_cpu, work_cpu;
} opt = {"all", "spin", NULL, NULL, 8, 2000, 300, 1, 300, 0, -1, -1};

/* ---------------------------------------------------------------- clock */

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

#if defined(__linux__)
#define TICK_NAME "clock_nanosleep_abs"
static void sleep_until(uint64_t t)
{
    struct timespec ts = {(time_t)(t / NS_PER_S), (long)(t % NS_PER_S)};

    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}
#else
#define TICK_NAME "nanosleep_rel"
static void sleep_until(uint64_t t)
{
    uint64_t n = now_ns();

    if (t > n) {
        struct timespec ts = {(time_t)((t - n) / NS_PER_S), (long)((t - n) % NS_PER_S)};
        nanosleep(&ts, NULL);
    }
}
#endif

static void spin_until(uint64_t t)
{
    while (now_ns() < t) {
    }
}

/* ------------------------------------------------- poll thread handoff */

static struct emg_replay replay;    /* owned by the poll thread while it runs */

/* Workload -> poll thread. The workload fills `req`, then bumps req_seq; the
 * poll thread applies it at its next wake-up and copies the sequence number
 * to ack_seq. One request at a time. */
static struct {
    int phase, arm, sample_release, stop;
    uint64_t t0;
} req;
static atomic_uint req_seq, ack_seq;
/* Poll thread -> workload; valid once the request is acknowledged. */
static uint64_t ack_now;
static int ack_release_decided;
static atomic_int st_done;
#if defined(__linux__)
static cpu_set_t start_mask;
#endif

static void *poll_thread(void *arg)
{
#if defined(__linux__)
    /* musl has no pthread_attr_setaffinity_np. Apply a checked mask before
     * the first poll, restoring the original mask when only work is pinned. */
    if (opt.poll_cpu >= 0 || opt.work_cpu >= 0) {
        cpu_set_t set = start_mask;
        if (opt.poll_cpu >= 0) {
            CPU_ZERO(&set);
            CPU_SET(opt.poll_cpu, &set);
        }
        if (sched_setaffinity(0, sizeof(set), &set) != 0) {
            perror("HARNESS: poll affinity");
            exit(2);
        }
    }
#endif
    uint64_t next = now_ns();
    /* Every earlier request was acknowledged before this thread was created,
     * so a request made while it starts is still seen as new. */
    unsigned seen = atomic_load(&ack_seq);

    (void)arg;
    for (;;) {
        next += PERIOD_NS;
        sleep_until(next);
        uint64_t now = now_ns();
        unsigned seq = atomic_load(&req_seq);

        if (seq != seen) {
            seen = seq;
            replay.phase = req.phase;
            if (req.sample_release) {
                ack_release_decided = replay.release_decided ? 1 : 0;
            }
            if (req.arm) {
                emg_replay_arm(&replay, req.t0, NS_PER_S);
            }
            ack_now = now;
            if (req.stop) {
                atomic_store(&ack_seq, seq);
                return NULL;
            }
            atomic_store(&ack_seq, seq);
        }
        emg_replay_poll(&replay, now);
        atomic_store(&st_done, replay.done);
        if (now > next + PERIOD_NS) {
            next = now;     /* late: the replay catches up by itself, do not burst */
        }
    }
}

/* Returns the poll thread's clock at the wake-up that applied the request. */
static uint64_t request(int phase, int arm, uint64_t t0, int sample_release, int stop)
{
    req.phase = phase;
    req.arm = arm;
    req.t0 = t0;
    req.sample_release = sample_release;
    req.stop = stop;
    unsigned seq = atomic_fetch_add(&req_seq, 1) + 1;

    while (atomic_load(&ack_seq) != seq) {
        sleep_until(now_ns() + 50000);
    }
    return ack_now;
}

/* ------------------------------------------------------------ workload */

struct run_ctx {
    struct emg_replay_run run;
    int armed;
    pid_t child;            /* cmd workload: process group to hold */
    int fd;                 /* cmd workload: read end of its stdout */
    int held;               /* cmd workload: the group is stopped */
    int ended;              /* cmd workload: the command was reaped; status is valid */
    int status;
};

static atomic_int spin_stop;
static volatile sig_atomic_t child_pgid;    /* for the signal handler */

static void pin_self(int cpu)
{
#if defined(__linux__)
    if (cpu >= 0) {
        cpu_set_t set;

        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0) {
            perror("HARNESS: sched_setaffinity");
            exit(2);
        }
    }
#else
    (void)cpu;
#endif
}

/* Ctrl-C or a kill must not leave the command behind, stopped or running. */
static void on_signal(int sig)
{
    if (child_pgid > 0) {
        kill(-(pid_t)child_pgid, SIGKILL);
    }
    _exit(128 + sig);
}

static void *spin_thread(void *arg)
{
    float m[64][64];
    volatile float sink = 0;

    (void)arg;
    memset(m, 0, sizeof(m));
    pin_self(opt.work_cpu);
    while (!atomic_load(&spin_stop)) {
        for (int i = 0; i < 64; i++) {
            for (int j = 0; j < 64; j++) {
                m[i][j] = m[j][i] * 0.5f + (float)(i ^ j);
            }
        }
        sink += m[7][9];
    }
    return NULL;
}

#if defined(__linux__)
/* State letter and process group from a /proc "stat" file; 0 if unreadable. */
static int read_stat(const char *path, char *state, int *pgrp)
{
    char buf[512];
    int ppid, fd = open(path, O_RDONLY);
    ssize_t len;
    char *p;

    if (fd < 0) {
        return 0;
    }
    len = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (len <= 0) {
        return 0;
    }
    buf[len] = '\0';
    p = strrchr(buf, ')');              /* the name may hold spaces and brackets */
    return p != NULL && sscanf(p + 1, " %c %d %d", state, &ppid, pgrp) == 3;
}

static int is_stopped_or_dead(char state)
{
    return state == 'T' || state == 't' || state == 'Z' || state == 'X';
}
#endif

/* Threads of the group that are neither stopped nor dead. Every thread is
 * read, not only the first of each process: a writer thread can still run
 * for a moment after the main thread has stopped. 0 where /proc cannot tell
 * (not Linux): the caller then relies on waitpid alone. */
static int group_not_stopped(pid_t pgid)
{
#if defined(__linux__)
    DIR *dir = opendir("/proc");
    struct dirent *e;
    int n = 0;

    if (!dir) {
        return -1;    /* cannot certify that the group is stopped */
    }
    int leader_seen = 0;
    while ((e = readdir(dir)) != NULL) {
        char path[96], state;
        int pgrp;
        DIR *tasks;
        struct dirent *t;

        if (e->d_name[0] < '0' || e->d_name[0] > '9') {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%.20s/stat", e->d_name);
        if (!read_stat(path, &state, &pgrp) || pgrp != (int)pgid) {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%.20s/task", e->d_name);
        tasks = opendir(path);
        if (!tasks) {
            n += !is_stopped_or_dead(state);    /* the process is going away */
            continue;
        }
        while ((t = readdir(tasks)) != NULL) {
            if (t->d_name[0] < '0' || t->d_name[0] > '9') {
                continue;
            }
            snprintf(path, sizeof(path), "/proc/%.20s/task/%.20s/stat", e->d_name, t->d_name);
            if (!read_stat(path, &state, &pgrp)) {
                n++;  /* retry instead of certifying an unreadable thread */
            } else {
                if (atoi(t->d_name) == (int)pgid) leader_seen = 1;
                if (!is_stopped_or_dead(state)) n++;
            }
        }
        closedir(tasks);
    }
    closedir(dir);
    return leader_seen ? n : -1;
#else
    (void)pgid;
    return 0;
#endif
}

/* Read and drop what is in the pipe now. Returns the number of bytes. */
static size_t drain_pipe(int fd)
{
    char buf[4096];
    size_t total = 0;

    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        ssize_t len;

        if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) {
            return total;
        }
        len = read(fd, buf, sizeof(buf));
        if (len <= 0) {
            return total;
        }
        total += (size_t)len;
    }
}

/* A run whose command could not be held, or did not stay held, has failed.
 * End the command at once: nothing more can be learned from it. */
static void fail_command(struct run_ctx *ctx)
{
    ctx->run.workload_failed = 1;
    ctx->held = 0;
    kill(-ctx->child, SIGKILL);
}

/* cmd workload: stop the whole process group and confirm that it stopped.
 * A command that has already ended cannot be held: the run is marked failed
 * instead of reporting a pause that held nothing. */
static void hold_command(struct run_ctx *ctx)
{
    uint64_t deadline = now_ns() + NS_PER_S;
    uint64_t retry = now_ns() + 20000000ULL;
    int leader_stopped = 0;

    kill(-ctx->child, SIGSTOP);
    for (;;) {
        int status;
        pid_t got = waitpid(ctx->child, &status, WUNTRACED | WCONTINUED | WNOHANG);

        if (got == ctx->child && WIFSTOPPED(status)) {
            leader_stopped = 1;
        } else if (got == ctx->child && WIFCONTINUED(status)) {
            leader_stopped = 0;             /* the retry below */
        } else if (got == ctx->child) {
            ctx->ended = 1;                 /* it ended before it could be held */
            ctx->status = status;
            break;
        } else if (got < 0) {
            break;
        }
        if (leader_stopped && group_not_stopped(ctx->child) == 0) {
            /* What the group wrote before it stopped is not output of the
             * hold. From here on the pipe must stay empty. */
            drain_pipe(ctx->fd);
            ctx->held = 1;
            return;
        }
        if (now_ns() >= deadline) {
            break;                          /* did not stop */
        }
        if (now_ns() >= retry) {
            /* A shell inside vfork() cannot stop before its child has moved
             * on, and that child is stopped too. Let the group run for a
             * moment, then stop it again. */
            kill(-ctx->child, SIGCONT);
            sleep_until(now_ns() + 1000000ULL);
            kill(-ctx->child, SIGSTOP);
            leader_stopped = 0;
            retry = now_ns() + 20000000ULL;
        }
        sleep_until(now_ns() + 200000);
    }
    fail_command(ctx);
}

/* cmd workload, end of the pause: the command must still be there and still
 * be stopped, and nothing may have been written while it was held. Output
 * during the hold means that the generator is outside the stopped group
 * (a wrapper such as `timeout` puts it in a new one) and was never held. */
static void check_command_still_held(struct run_ctx *ctx)
{
    int status;
    pid_t got;

    if (!ctx->held) {
        return;                             /* the hold already failed */
    }
    got = waitpid(ctx->child, &status, WUNTRACED | WCONTINUED | WNOHANG);
    if (got == ctx->child && !WIFSTOPPED(status) && !WIFCONTINUED(status)) {
        ctx->ended = 1;                     /* killed or ended during the hold */
        ctx->status = status;
    }
    if (got != 0 || group_not_stopped(ctx->child) != 0 || drain_pipe(ctx->fd) != 0) {
        fail_command(ctx);      /* ended, continued, or something kept writing */
    }
}

/* Called for every token, in the workload thread. Mirrors probe_token_cb in
 * kernel/core/cmd_emgprobe.c. The token content is never looked at. */
static void on_token(struct run_ctx *ctx)
{
    uint64_t now = now_ns();
    uint64_t lead = (uint64_t)LEAD_MS * 1000000ULL;

    if (++ctx->run.tokens != 1) {
        return;
    }
    ctx->run.t_first_token = now;
    ctx->armed = 1;
    if (ctx->run.kind != EMG_REPLAY_KIND_PAUSE) {
        request(EMG_REPLAY_PH_GENERATING, 1, now + lead, 0, 0);
        return;
    }

    /* Hold the generator for a fixed window. The window is set by the clock
     * alone; it does not look at the classifier. */
    if (ctx->child > 0) {
        hold_command(ctx);
        if (!ctx->held) {
            ctx->armed = 0;
            return;
        }
        /* The first chunk can precede the confirmed stop by many ticks. */
        now = now_ns();
    }
    ctx->run.t_pause_begin = now;
    request(EMG_REPLAY_PH_PAUSED, 1, now + lead, 0, 0);
    uint64_t end = now + (uint64_t)ctx->run.pause_ms * 1000000ULL;
    if (ctx->child > 0) {
        sleep_until(end);   /* the stopped command leaves the CPU idle */
        check_command_still_held(ctx);
    } else {
        spin_until(end);    /* as in the kernel: held, CPU still busy */
    }
    /* The resume instant: the poll thread records what the classifier had
     * decided, the time, and the phase change in one wake-up. */
    ctx->run.t_pause_end = request(EMG_REPLAY_PH_RESUMED, 0, 0, 1, 0);
    ctx->run.rest_at_resume = ack_release_decided;
    if (ctx->child > 0 && ctx->held) {
        kill(-ctx->child, SIGCONT);
        ctx->held = 0;
    }
}

static void workload_spin(struct run_ctx *ctx)
{
    pthread_t th[MAX_SPIN];
    void *stack[MAX_SPIN];
    pthread_attr_t attr;
    unsigned extra = opt.spin_threads > 0 ? opt.spin_threads - 1 : 0;

    atomic_store(&spin_stop, 0);
    for (unsigned i = 0; i < extra; i++) {
        int rc;

        /* The burners are load, not the measured path. Their stacks are
         * unlocked again, so many burners fit a small memory-lock limit. */
        stack[i] = mmap(NULL, THREAD_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (stack[i] == MAP_FAILED) {
            perror("HARNESS: mmap of a burner stack (memory-lock limit? see ulimit -l)");
            exit(2);
        }
        munlock(stack[i], THREAD_STACK);
        pthread_attr_init(&attr);
        pthread_attr_setstack(&attr, stack[i], THREAD_STACK);
        rc = pthread_create(&th[i], &attr, spin_thread, NULL);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            fprintf(stderr, "HARNESS: pthread_create: %s\n", strerror(rc));
            exit(2);
        }
    }
    for (unsigned t = 0; t < ctx->run.tokens_asked; t++) {
        spin_until(now_ns() + (uint64_t)opt.token_ms * 1000000ULL);
        on_token(ctx);
    }
    atomic_store(&spin_stop, 1);
    for (unsigned i = 0; i < extra; i++) {
        pthread_join(th[i], NULL);
        munmap(stack[i], THREAD_STACK);
    }
    ctx->run.gen_rc = (int)ctx->run.tokens;
}

static void workload_cmd(struct run_ctx *ctx)
{
    int fd[2];
    char buf[4096];
    uint64_t deadline = now_ns() + (uint64_t)opt.gen_timeout_s * NS_PER_S;
    int status = 0;

    if (pipe(fd) != 0) {
        perror("HARNESS: pipe");
        exit(2);
    }
    pid_t pid = fork();
    if (pid < 0) {
        perror("HARNESS: fork");
        exit(2);
    }
    if (pid == 0) {
        int null = open("/dev/null", O_RDONLY);

        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        pin_self(opt.work_cpu);
        if (null >= 0) {
            dup2(null, STDIN_FILENO);   /* a background group must not read the terminal */
        }
        dup2(fd[1], STDOUT_FILENO);
        close(fd[0]);
        close(fd[1]);
        execl("/bin/sh", "sh", "-c", opt.cmd, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    child_pgid = pid;
    close(fd[1]);
    ctx->child = pid;
    ctx->fd = fd[0];
    for (;;) {
        struct pollfd p = {fd[0], POLLIN, 0};

        if (now_ns() >= deadline) {
            ctx->run.workload_failed = 1;   /* still writing at the time limit */
            break;
        }
        if (poll(&p, 1, 100) <= 0) {
            continue;
        }
        if (read(fd[0], buf, sizeof(buf)) <= 0) {
            break;
        }
        on_token(ctx);      /* one stdout chunk counts as one token */
        if (ctx->run.workload_failed) break;
    }
    close(fd[0]);
    /* The command gets until the same time limit to exit, then it is killed. */
    while (!ctx->ended) {
        pid_t got = waitpid(pid, &status, WNOHANG);

        if (got == 0 && now_ns() >= deadline) {
            ctx->run.workload_failed = 1;
            kill(-pid, SIGKILL);
            got = waitpid(pid, &status, 0);
        }
        if (got == pid) {
            ctx->ended = 1;
            ctx->status = status;
        } else if (got < 0) {
            ctx->ended = 1;                 /* nothing left to wait for */
            ctx->status = -1;
            ctx->run.workload_failed = 1;
        } else {
            sleep_until(now_ns() + 1000000ULL);
        }
    }
    kill(-pid, SIGKILL);    /* anything the command left behind in its group */
    child_pgid = 0;
    ctx->child = 0;
    ctx->run.gen_rc = (ctx->status != -1 && WIFEXITED(ctx->status)) ? WEXITSTATUS(ctx->status)
                                                                    : -1;
    if (ctx->run.gen_rc != 0) {
        ctx->run.workload_failed = 1;
    }
}

/* ------------------------------------------------------------- one run */

static uint64_t us_since(uint64_t t, uint64_t epoch)
{
    return (t - epoch) / 1000ULL;
}

static int do_run(int kind, const char *label, unsigned tokens, unsigned pause_ms)
{
    struct run_ctx ctx;
    pthread_attr_t attr;
    pthread_t poller;
    uint64_t lead = (uint64_t)LEAD_MS * 1000000ULL;

    memset(&ctx, 0, sizeof(ctx));
    ctx.run.label = label;
    ctx.run.kind = kind;
    ctx.run.clock_name = "clock_monotonic";
    ctx.run.clock_hz = NS_PER_S;
    ctx.run.tick_name = TICK_NAME;
    ctx.run.tick_hz = EMG_REPLAY_FS_HZ;
    ctx.run.rest_at_resume = -1;
    if (kind != EMG_REPLAY_KIND_BASELINE) {
        ctx.run.tokens_asked = tokens;
        ctx.run.pause_ms = kind == EMG_REPLAY_KIND_PAUSE ? pause_ms : 0;
    }

    emg_replay_prepare(&replay);
    replay.phase = kind == EMG_REPLAY_KIND_BASELINE ? EMG_REPLAY_PH_NONE : EMG_REPLAY_PH_PROMPT;
    atomic_store(&st_done, 0);

    printf("EMGPROBE: v=%d mark run=%s name=open clock_us=0\n", EMG_REPLAY_FORMAT, label);
    fflush(stdout);

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK);
#if defined(__linux__)
    if (opt.rt_prio > 0) {
        struct sched_param sp = {.sched_priority = opt.rt_prio};

        if (pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED) ||
            pthread_attr_setschedpolicy(&attr, SCHED_FIFO) ||
            pthread_attr_setschedparam(&attr, &sp)) {
            pthread_attr_destroy(&attr);
            fprintf(stderr, "HARNESS: cannot configure SCHED_FIFO\n");
            return EMG_REPLAY_FAIL;
        }
    }
#endif
    ctx.run.epoch = now_ns();
    int rc = pthread_create(&poller, &attr, poll_thread, NULL);
    if (rc != 0) {
        /* No silent fallback to a weaker scheduling class. */
        printf("EMGPROBE: v=%d error run=%s reason=poll_thread_%s errno=%d\n",
               EMG_REPLAY_FORMAT, label, rc == EPERM ? "no_permission" : "create_failed", rc);
        return EMG_REPLAY_FAIL;
    }
    pthread_attr_destroy(&attr);
    ctx.run.t_register = now_ns();

    /* No output from here until the poll thread has stopped. */
    if (kind == EMG_REPLAY_KIND_BASELINE) {
        ctx.armed = 1;
        request(EMG_REPLAY_PH_NONE, 1, now_ns() + lead, 0, 0);
    } else {
        ctx.run.t_gen_start = now_ns();
        if (strcmp(opt.workload, "cmd") == 0) {
            workload_cmd(&ctx);
        } else {
            workload_spin(&ctx);
        }
        /* The poll thread stamps the end of generation in the wake-up that
         * changes the phase, so no event is tagged "generating" after it. */
        ctx.run.t_gen_end = request(EMG_REPLAY_PH_DONE, 0, 0, 0, 0);
    }

    if (ctx.armed) {
        uint64_t span = (uint64_t)EMG_REPLAY_TOTAL * PERIOD_NS;
        uint64_t deadline = now_ns() + 3 * span + NS_PER_S;

        while (!atomic_load(&st_done) && now_ns() < deadline) {
            sleep_until(now_ns() + 1000000ULL);
        }
        if (!atomic_load(&st_done)) {
            ctx.run.timed_out = 1;
        }
    }

    request(EMG_REPLAY_PH_NONE, 0, 0, 0, 1);
    pthread_join(poller, NULL);
    ctx.run.t_stop = now_ns();

    printf("EMGPROBE: v=%d mark run=%s name=close clock_us=%llu\n", EMG_REPLAY_FORMAT, label,
           (unsigned long long)us_since(ctx.run.t_stop, ctx.run.epoch));
    int verdict = emg_replay_report(&replay, &ctx.run);
    emg_replay_disarm(&replay);
    fflush(stdout);
    return verdict;
}

/* --------------------------------------------------------------- setup */

/* The exported record must equal the built-in one, sample for sample. */
static int verify_trace(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[128];
    unsigned long n, due, c0, c1, expect = 0;

    if (!f || !fgets(line, sizeof(line), f)) {
        printf("HARNESS: error trace_unreadable file=%s\n", path);
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%lu,%lu,%lu,%lu", &n, &due, &c0, &c1) != 4 || n != expect ||
            n >= EMG_REPLAY_TOTAL || due != n * (1000000UL / EMG_REPLAY_FS_HZ) ||
            c0 != emg_replay_stream_sample(EMG_REPLAY_STREAM_RECORD, (uint32_t)n, 0) ||
            c1 != emg_replay_stream_sample(EMG_REPLAY_STREAM_RECORD, (uint32_t)n, 1)) {
            printf("HARNESS: error trace_mismatch file=%s sample=%lu\n", path, expect);
            fclose(f);
            return -1;
        }
        expect++;
    }
    fclose(f);
    if (expect != EMG_REPLAY_TOTAL) {
        printf("HARNESS: error trace_length file=%s samples=%lu\n", path, expect);
        return -1;
    }
    printf("HARNESS: trace file=%s samples=%lu matches_builtin=1\n", path, expect);
    return 0;
}

static void print_host(int mlock_rc)
{
    struct utsname u;
    char rt[8] = "0";
    FILE *f = fopen("/sys/kernel/realtime", "r");

    if (f) {
        if (!fgets(rt, sizeof(rt), f)) {
            rt[0] = '?';
        }
        rt[strcspn(rt, "\n")] = '\0';
        fclose(f);
    }
    char allowed[256] = "na";
#if defined(__linux__)
    size_t used = 0;

    allowed[0] = '\0';
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        int last = cpu;

        if (!CPU_ISSET(cpu, &start_mask)) {
            continue;
        }
        while (last + 1 < CPU_SETSIZE && CPU_ISSET(last + 1, &start_mask)) {
            last++;
        }
        if (used + 32 > sizeof(allowed)) {      /* never cut the list silently */
            snprintf(allowed + used, sizeof(allowed) - used, ",more");
            break;
        }
        used += (size_t)snprintf(allowed + used, sizeof(allowed) - used,
                                 last > cpu ? "%s%d-%d" : "%s%d", used ? "," : "", cpu, last);
        cpu = last;
    }
#endif
    uname(&u);
    /* cpus_allowed is the set the harness was started with (taskset, cgroup).
     * A thread without its own --poll-cpu / --work-cpu runs inside that set. */
    printf("HARNESS: os=%s release=%s machine=%s preempt_rt=%s cpus_online=%ld cpus_allowed=%s\n",
           u.sysname, u.release, u.machine, rt, sysconf(_SC_NPROCESSORS_ONLN), allowed);
    printf("HARNESS: poll=%s policy=%s rt_prio=%d poll_cpu=%d work_cpu=%d mlockall=%s\n",
           TICK_NAME, opt.rt_prio > 0 ? "SCHED_FIFO" : "default", opt.rt_prio, opt.poll_cpu,
           opt.work_cpu, mlock_rc == 0 ? "ok" : "failed");
    printf("HARNESS: workload=%s spin_threads=%u token_ms=%u cmd=%s\n", opt.workload,
           opt.spin_threads, opt.token_ms, opt.cmd ? "given" : "none");
}

static void usage(void)
{
    fprintf(stderr,
            "release_replay [--runs all|baseline|generate|pause] [--tokens N] [--pause-ms MS]\n"
            "               [--workload spin|cmd] [--cmd 'shell command'] [--spin-threads N]\n"
            "               [--token-ms MS] [--gen-timeout-s S] [--rt-prio P] [--poll-cpu N]\n"
            "               [--work-cpu N] [--trace emg_release_trace.csv]\n"
            "Simulation only: synthetic input, no device is opened.\n");
    exit(2);
}

static int numeric_option(const char *text)
{
    char *end;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno || text == end || *end != '\0' || value < 0 || value > INT_MAX) usage();
    return (int)value;
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i += 2) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;

        if (!v) {
            usage();
        }
        if (!strcmp(a, "--runs")) opt.runs = v;
        else if (!strcmp(a, "--workload")) opt.workload = v;
        else if (!strcmp(a, "--cmd")) opt.cmd = v;
        else if (!strcmp(a, "--trace")) opt.trace = v;
        else if (!strcmp(a, "--tokens")) opt.tokens = (unsigned)numeric_option(v);
        else if (!strcmp(a, "--pause-ms")) opt.pause_ms = (unsigned)numeric_option(v);
        else if (!strcmp(a, "--token-ms")) opt.token_ms = (unsigned)numeric_option(v);
        else if (!strcmp(a, "--spin-threads")) opt.spin_threads = (unsigned)numeric_option(v);
        else if (!strcmp(a, "--gen-timeout-s")) opt.gen_timeout_s = (unsigned)numeric_option(v);
        else if (!strcmp(a, "--rt-prio")) opt.rt_prio = numeric_option(v);
        else if (!strcmp(a, "--poll-cpu")) opt.poll_cpu = numeric_option(v);
        else if (!strcmp(a, "--work-cpu")) opt.work_cpu = numeric_option(v);
        else usage();
    }
    int all = !strcmp(opt.runs, "all");
    int do_base = all || !strcmp(opt.runs, "baseline");
    int do_gen = all || !strcmp(opt.runs, "generate");
    int do_pause = all || !strcmp(opt.runs, "pause");
    int is_cmd = !strcmp(opt.workload, "cmd");

    if (!(do_base || do_gen || do_pause) || (!is_cmd && strcmp(opt.workload, "spin")) ||
        (is_cmd && !opt.cmd) || opt.tokens < 2 || opt.tokens > 4096 || opt.pause_ms < 100 ||
        opt.pause_ms > 20000 || opt.token_ms < 1 || !opt.gen_timeout_s || opt.spin_threads < 1 ||
        opt.spin_threads > MAX_SPIN) {
        usage();
    }
    if (opt.work_cpu < -1 || opt.poll_cpu < -1 || opt.rt_prio < 0) usage();
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);   /* an inherited "ignore" would reap the command for us */
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#if defined(__linux__)
    if (opt.poll_cpu >= CPU_SETSIZE || opt.work_cpu >= CPU_SETSIZE ||
        opt.rt_prio > sched_get_priority_max(SCHED_FIFO)) usage();
    if (sched_getaffinity(0, sizeof(start_mask), &start_mask) != 0) {
        perror("HARNESS: sched_getaffinity");
        return 2;
    }
    if ((opt.work_cpu >= 0 && !CPU_ISSET(opt.work_cpu, &start_mask)) ||
        (opt.poll_cpu >= 0 && !CPU_ISSET(opt.poll_cpu, &start_mask))) usage();
#else
    if (opt.poll_cpu >= 0 || opt.work_cpu >= 0 || opt.rt_prio != 0) usage();
#endif
    int mlock_rc = mlockall(MCL_CURRENT | MCL_FUTURE);
    print_host(mlock_rc);
    if (opt.pause_ms < 1020) {
        fprintf(stderr, "HARNESS: note: scripts/emg_release_probe.py checks logs with "
                        "--pause-ms 1020 or more\n");
    }
    if (opt.trace && verify_trace(opt.trace) != 0) {
        return 2;
    }
    pin_self(opt.work_cpu);

    emg_replay_init(&replay);
    if (emg_replay_calibrate(&replay) != 0) {
        printf("EMGPROBE: v=%d error reason=calibration\n", EMG_REPLAY_FORMAT);
        return 1;
    }

    /* Same sections as scripts/emg_release_probe.py writes for the kernel. */
    printf("> emgprobe trace\n");
    emg_replay_print_trace();
    if (all) {
        printf("> emgprobe all %u %u\n", opt.tokens, opt.pause_ms);
    } else if (do_pause) {
        printf("> emgprobe pause %u\n", opt.pause_ms);
    } else if (do_gen) {
        printf("> emgprobe generate %u\n", opt.tokens);
    } else {
        printf("> emgprobe baseline\n");
    }
    emg_replay_print_trace();

    int runs = 0, pass = 0, fail = 0, no_overlap = 0, v;
    if (do_base) {
        v = do_run(EMG_REPLAY_KIND_BASELINE, "baseline", 0, 0);
        runs++; pass += v == EMG_REPLAY_PASS; fail += v == EMG_REPLAY_FAIL;
        no_overlap += v == EMG_REPLAY_NO_OVERLAP;
    }
    if (do_gen) {
        v = do_run(EMG_REPLAY_KIND_GENERATE, "generate", opt.tokens, 0);
        runs++; pass += v == EMG_REPLAY_PASS; fail += v == EMG_REPLAY_FAIL;
        no_overlap += v == EMG_REPLAY_NO_OVERLAP;
    }
    if (do_pause) {
        v = do_run(EMG_REPLAY_KIND_PAUSE, "pause", is_cmd ? opt.tokens : PAUSE_TOKENS,
                   opt.pause_ms);
        runs++; pass += v == EMG_REPLAY_PASS; fail += v == EMG_REPLAY_FAIL;
        no_overlap += v == EMG_REPLAY_NO_OVERLAP;
    }
    printf("EMGPROBE: v=%d done runs=%d pass=%d fail=%d no_overlap=%d result=%s\n",
           EMG_REPLAY_FORMAT, runs, pass, fail, no_overlap, pass == runs ? "PASS" : "FAIL");
    return pass == runs ? 0 : 1;
}
