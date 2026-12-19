# Should we use Arch Linux instead?

**Use Linux as the baseline.** There is no measured speed, power, reliability or memory advantage for embodiOS over Arch Linux yet. Local inference and timer-driven control are possible on Linux. A working Linux stack also gives teams drivers, debugging tools and standard model runtimes.

The reason to try embodiOS is experimental control. A single target image contains the timer callback, simulated plant and inference engine. The pause experiment is built into the kernel. A team can change the interrupt path and model execution together. Sharing a kernel also removes a process boundary. A fault in inference can affect control.

## What we measured

One x86-64 QEMU 10.1.1 software-emulation run on an ARM64 Mac with GCC 15.2 and SmolLM-135M-Instruct Q4_K_M. See the [serial output](probe-x86.txt) and [reproduction steps](control-probe.md).

| Workload | Jitter samples | p99 lateness | Maximum lateness |
|---|---:|---:|---:|
| Simulated motor alone | 788 | 2,954 µs | 3,044 µs |
| Short model request including a deliberate pause | 2,141 | 6,337 µs | 20,198 µs |

The controller ran 131 times during the pause. The p99 in the second row was 2.15 times the first. The runs have different durations, the guest clock drifts, and the second row combines generation and a delay. These figures describe a single run. They cannot isolate the cost of inference. The older comparison script mixes host-native inference and an emulated kernel, which also prevents a speedup claim.

## Run a fair comparison before choosing a stack

1. On the same physical x86-64 machine, test stock Arch Linux, Linux with PREEMPT_RT and embodiOS. Keep firmware, core allocation, clocks, cooling and peripherals fixed. Record kernel versions, CPU affinity, priorities, IRQ placement and power settings. Do not mix a host with a guest.
2. Use the same input replay, timer period and PID math. On Linux run a periodic controller independently of llama.cpp. Test idle, cold load, warm inference and a controlled stall separately. Match model checksum, prompt tokens, generated length, quantization and thread count. Include a second run with identical CPU workload on both systems to separate runtime differences from OS effects.
3. Sample event arrival and output from a common external clock. Record first motion, median, p99, p99.9, maximum, missed deadlines, missed releases and unintended actions. Count events over the entire run. An IRQ interval and a userspace wake-up measure different things.
4. Repeat each case at least five times in random order for equal durations. Publish raw data, sample counts, run-to-run spread, memory use, time to first useful command, time to first token and throughput. Record failures as failures.
5. Agree on a response budget with the team before testing. If tuned Linux meets it and embodiOS has no repeatable advantage that justifies the porting cost, keep Linux and use the test harness independently.

## Release replay: the first test with a Linux counterpart

The [release replay](release-probe.md) asks whether the classifier sees a synthetic release while the model generates or is held. [`tools/linux-release-replay`](../tools/linux-release-replay/README.md) builds the same filter, classifier, record and report for Linux, with a 1 ms absolute timer in place of the kernel tick. One script checks both logs.

**No native Linux result exists yet.** No Arch Linux machine and no PREEMPT_RT kernel was available for this work.

The harness was built and run in two places, both as a logic check: on macOS, and on Linux inside a container on a virtual machine (Debian 12 user space, kernel 6.8.0-64-generic, aarch64, 4 virtual CPUs, default scheduler, memory locked). The workload was the built-in CPU burner, not a language model. Three sets of runs in the container, times in milliseconds:

| Set | Run | Verdict | Latency, record time | Latency, clock time | Release input fed late by | Late samples of 1,400 | Worst sample lateness |
|---|---|---|---|---|---|---|---|
| 1 | baseline | PASS | 62.00 | 62.70 | 0.56 | 181 | 9.59 |
| 1 | generate | PASS | 62.00 | 62.28 | 0.25 | 45 | 1.44 |
| 1 | pause | PASS | 62.00 | 62.40 | 0.44 | 36 | 1.53 |
| 2 | baseline | PASS | 62.00 | 62.81 | 0.48 | 224 | 10.33 |
| 2 | generate | PASS | 62.00 | 62.19 | 0.17 | 97 | 1.92 |
| 2 | pause | PASS | 62.00 | 62.47 | 0.44 | 0 | 0.65 |
| 3 | baseline | PASS | 62.00 | 62.24 | 0.38 | 75 | 4.49 |
| 3 | generate | PASS | 62.00 | 62.28 | 0.28 | 32 | 1.62 |
| 3 | pause | PASS | 62.00 | 62.43 | 0.44 | 0 | 0.61 |

What this shows, and what it does not:

- **The decisions are the same.** Onset at sample 372 and release at sample 862 in every run, on the kernel and on Linux. The record-time latency is 62.00 ms everywhere. The algorithm sets it, not the operating system.
- **In these runs Linux did the task no worse.** The clock-time latency was 62.19–62.81 ms in the container. The kernel probe under QEMU gave 62.02–63.44 ms on x86-64 and 62.21–63.24 ms on the Pi 3 emulation. All values are inside the same 1.5 ms above the 62 ms of the algorithm.
- **This is not a comparison.** The kernel ran in an emulator and the harness in a virtual machine, with different workloads, and each read its own clock. The figures cannot rank the two systems.
- **Nothing measured here shows an advantage of embodiOS over Linux.** A Linux thread with a 1 ms absolute timer is expected to meet the 100 ms budget of this test by a wide margin, with or without PREEMPT_RT. That is an expectation. It has not been verified on Arch Linux or on any native machine.
- **What would differ between the systems** is the worst case under load: how late a poll can be when the machine is busy. Nine runs cannot show a worst case. That needs the fair comparison described above.

What the two harnesses cannot show: each reads its own clock. A statement that one system is better needs one physical machine, the same model workload, the same poll and sample rates, the same duration and an external timer. QEMU against native hardware, two different hosts, or two different algorithms do not support it.

[Linux real-time scheduling](https://docs.kernel.org/core-api/real-time/theory.html) · [llama-bench](https://github.com/ggml-org/llama.cpp/blob/master/tools/llama-bench/README.md)
