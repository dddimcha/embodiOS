# Robotics bench roadmap

**Goal** — show what happens to a simulated gripper when inference runs late, then repeat the test on an instrumented tabletop rig. The milestones below are proposed work. Each one ends in an observable test.

## 1. Make the current experiments repeatable

- Build x86-64 and ARM64 in separate directories. Boot both in CI, run the synthetic EMG sequence and a simulated PID baseline. Add a model-backed job with a pinned GGUF checksum.
- Check the local model request produced tokens and count PID callbacks over that request. Reject a zero count, a stalled shell or partial logs. A nonzero count alone cannot demonstrate deadlines.
- Keep the existing motor simulation and synthetic EMG test separate in reports. Store workload parameters, timer source, sample count and raw events with each run.

## 2. Test the failure that matters

- Feed identical synthetic open and close events with the model idle, loading, generating, paused and resumed. Deliberately pause only the inference task. The driver for the experiment must continue independently.
- Record intended and observed event sequence numbers, time of detection, command dispatch, acknowledgement and first observed motion when measured. Report both missed events and false activations. Include the worst interval and missed deadlines over the full run, even after the sample buffer wraps.
- Test delayed and stale suggestions. Discard out-of-date replies. A model may suggest a named profile for the simulator. The controller owns state transitions. Keep numeric replies from the existing motor experiment confined to simulation.
- Audit ARM64 FP/SIMD state across IRQs and preemption. Run deterministic inference and control reference vectors alone and together. Compare both outputs.

Pausing a task in the same address space tests scheduling. It provides no protection from kernel faults, memory corruption or disabled interrupts.

## 3. Move to a Pi 4 bench

- Validate the board with synthetic input and a disconnected actuator first. Pace calibration with the sample clock. Decouple sensor sampling from serial writes and acknowledgements. Measure both rates.
- Treat failed initialization, bad input, stale commands and missing acknowledgements as explicit faults. Verify the actuator state independently of the software flag.
- Compare the same input sequence and workload on the partner's current stack. Publish raw traces, exact setup, limitations and negative results with permission. Report QEMU and physical measurements separately.

Scope is limited to simulation and a tabletop fixture. Wearable use and clinical validation are outside this roadmap.

## Keep the default build small

Start with build profiles and a dependency map. Keep the timer, scheduler, serial shell, simulated motor, signal processing, diagnostics and the streaming GGUF path together. Move distributed inference, networking, GPU experiments, extra model runtimes and storage demos behind opt-in profiles once link and boot tests cover them. Preserve the existing full build for comparisons.

[Try the current build](QUICKSTART.md) · [Discuss a bench pilot](bench-pilot.md)
