# Release replay on Linux

A small harness for the question in [docs/release-probe.md](../../docs/release-probe.md): does the classifier see the release while the model workload runs or is held, and how long does it take?

It compiles the kernel's own `replay.c`, `dsp.c` and `classify.c` unchanged. It plays the same record, prints the same `EMGPROBE:` lines, and is checked by the same script. Simulation only: synthetic input, an event log in memory, no device.

**Status.** Tested in Alpine Linux with musl inside a VM using both the CPU burner and a stopped child process. The initial logic checks also covered two environments. These were on macOS (relative sleeps, no scheduling control), and on Linux inside a container on a virtual machine (Debian 12 user space, kernel 6.8, aarch64, default scheduler). These checks verify the harness logic. No Arch Linux machine and no PREEMPT_RT kernel was available. There is no native Linux result yet.

## Build and check

```sh
sudo pacman -S --needed base-devel python      # Arch Linux
make -C tools/linux-release-replay
python3 scripts/emg_release_probe.py --export-only /tmp/emg-export
cd tools/linux-release-replay
./release_replay --trace /tmp/emg-export/emg_release_trace.csv > linux.log
python3 ../../scripts/emg_release_probe.py --from-log linux.log --hosted
```

`make check` does the last two steps with the built-in record.

`--trace` compares the exported record with the built-in one, sample by sample, and stops on the first difference. The script then recomputes every latency and verdict from the raw events, as it does for the kernel log. `--hosted` tells it that the file is a harness log: one `emgprobe all` section, the clock `clock_monotonic`, no host time stamps. If you change `--tokens` or `--pause-ms`, give the same values to the script.

The exit code is 0 only when every run ends in `PASS`.

## What runs

| Part | Kernel probe | This harness |
|---|---|---|
| Record, DSP, classifier, report | `kernel/core/emg/*.c` | the same files |
| Poll source | 1 kHz timer interrupt | thread, `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME)` every 1 ms |
| Clock | HPET or CNTVCT | `CLOCK_MONOTONIC` |
| Model workload | in-kernel inference | `--workload spin`: CPU burner with a token every `--token-ms`; `--workload cmd`: any command, one stdout chunk counts as one token |
| Pause | busy wait inside the token callback | `spin`: busy wait; `cmd`: `SIGSTOP` to the process group, then `SIGCONT` |

The poll thread owns the replay state. The workload thread hands it phase changes through one request slot. So the pause ends at a poll wake-up, up to one period after the requested time.

With `--workload cmd` the harness sends `SIGSTOP` to the process group of the command. Timing starts after confirmation of the stop. The hold counts only when the first process of the command is reported as stopped and `/proc` shows no running thread in the group. Before it resumes, the harness checks both again. A command that ended before the hold, did not stop within 1 s, was continued by something else, ran past `--gen-timeout-s`, was killed or returned a non-zero status fails the run with `reason=workload_failed`, and the harness ends it at once.

- The first process of the command must live until the end, and the model must run in that process. Start the generator with `exec`, for example `--cmd 'exec ./llama-cli ...'`.
- A process outside the group is not held. `setsid` leaves the group, and so does GNU `timeout` without `--foreground`. The harness fails the run when anything is written to its pipe during the hold. It cannot see a process outside the group that computes without writing: a generator behind a stopped relay (`gen | tee file` under `timeout`), or a client of a model server such as ollama or a container. Do not use such commands for the pause run.
- The hold can take up to about 25 ms to confirm when a shell is between two of its own commands.
- The script checks harness logs with `--pause-ms 1020` or more: the release is due 820 ms into the pause, and the budget is 100 ms.

## Stock kernel and PREEMPT_RT

Run both on the same machine, with the same options, one after the other.

```sh
uname -a; cat /sys/kernel/realtime 2>/dev/null     # 1 only on a PREEMPT_RT kernel
sudo cpupower frequency-set -g performance
sudo ./release_replay --rt-prio 80 --poll-cpu 2 --work-cpu 3 --tokens 8 --pause-ms 2000 > run.log
```

- Stock Arch kernel: run once without `--rt-prio` and once with it. The first shows the default scheduler, the second `SCHED_FIFO` on a non-RT kernel.
- PREEMPT_RT: boot a kernel built with `CONFIG_PREEMPT_RT=y` (on Arch, the `linux-rt` package where your mirror has it). The harness prints `preempt_rt=1` only when `/sys/kernel/realtime` says so. Do not rely on the package name.
- `--rt-prio` needs `CAP_SYS_NICE`. If the thread cannot get the priority, the run stops with an error. It does not fall back.
- `--poll-cpu N --work-cpu N` with the same `N` puts the poll and the workload on one core. That is the closest match to the single-core kernel probe.
- For a real model use `--workload cmd --cmd '<llama.cpp command that streams tokens to stdout>' --tokens N`. Use the same GGUF file (check its SHA-256), prompt, token count and thread count as the kernel run.

Keep every `HARNESS:` line with the log: it records the kernel release, the RT flag, the scheduling policy and the CPU placement. `cpus_allowed` is the CPU set the harness was started with (`taskset`, a cgroup), as ranges. A thread without `--poll-cpu` or `--work-cpu` runs anywhere inside that set. The script refuses a `--hosted` log without these lines.

## What this can and cannot show

The record-time latency (decision sample minus release sample) is fixed by the record and the algorithm. It is the same on every system that feeds all samples. Only the clock-time lateness of the poll depends on the operating system.

A statement that one system is better needs all of this: one physical machine, the same workload, the same poll rate and sample rate, the same duration, and an external timer. This harness and the kernel probe each read their own clock. Runs on different hosts, QEMU against native hardware, or different algorithms do not support such a statement. See [docs/linux-comparison.md](../../docs/linux-comparison.md).
