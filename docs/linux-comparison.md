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

[Linux real-time scheduling](https://docs.kernel.org/core-api/real-time/theory.html) · [llama-bench](https://github.com/ggml-org/llama.cpp/blob/master/tools/llama-bench/README.md)
