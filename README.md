# embodiOS

**AI thinks. The body keeps moving.**

A bare-metal kernel for robotics teams testing whether a controller and a local AI model can share one board.

A gripper needs to respond when you let go, even if a model is halfway through a reply. With embodiOS you can pause a real model request, count how many times a **simulated** motor controller runs during the pause, then check whether generation resumes. The kernel boots directly in QEMU on x86-64 or ARM64. Inference runs locally without a network connection.

[Run the experiment](#pause-the-model) · [See the evidence](docs/control-probe.md) · [Discuss a paid pilot](docs/bench-pilot.md)

## Pause the model

Install the [build tools](docs/QUICKSTART.md#prerequisites), then run these commands on your host.

```sh
git clone https://github.com/dddimcha/embodiOS.git
cd embodiOS
./embodi pull smollm
./embodi build
./embodi run
```

At the `embodios>` prompt, type one command.

```text
motor probe
```

The kernel loads SmolLM, starts a simulated motor loop and pauses generation in the first token callback for 500 ms of guest time. Timer interrupts continue to run the controller. The probe counts ticks during the pause and after it. Model output never sets the motor target in this test.

**A pass shows progress.** It says nothing about meeting every deadline, recovering from a kernel crash or driving a physical hand. [Read the measurement notes](docs/control-probe.md).

## Three experiments, one kernel

| Question | Shell command | What to inspect |
|---|---|---|
| Does the control loop run while the model waits? | `motor probe` | Tokens emitted and control ticks during pause and recovery |
| How uneven are the timer intervals? | `motor llm off` then `motor run 3000` | Simulated PID baseline with p99 and maximum lateness |
| Can the signal processor distinguish contraction from release? | `emgtest synthetic` | Two state changes in a scripted muscle signal, with detection delays |

The EMG replay runs separately. The next experiment combines a synthetic release event with a paused model and checks for missed or unintended actions. [Engineering roadmap](docs/ROADMAP.md)

## Why run a custom kernel?

You can instrument the timer, controller and inference engine in one boot image. In one [recorded QEMU run](docs/probe-x86.txt) the simulated controller ticked 131 times during the pause, but p99 timer lateness was higher in the model run. We have no measured speed advantage over Arch Linux. [See the numbers and the comparison plan](docs/linux-comparison.md).

## Building a robotic hand or gripper?

If you need to decide whether to put AI and motion control on the same board, bring a control period, a model and a failure you can reproduce. We’re looking for partners for a [paid bench pilot](docs/bench-pilot.md). The deliverables are raw timing traces, a repeatable regression test and an engineering recommendation. The kernel stays open source.

The first hardware target is a Raspberry Pi 4 tabletop fixture. Physical actuator timing still needs validation. This is research software for simulation and bench use only. Keep it off people and wearable devices.

## Explore the system

- [Build and model setup](docs/QUICKSTART.md) · [Raspberry Pi bring-up](docs/RASPBERRY_PI.md) · [UEFI](docs/uefi-boot.md)
- [Kernel internals](kernel/README.md) · [Motor simulation](docs/motor-demo.md) · [Model manifest](models/README.md)
- [GPU experiments](docs/gpu-backend.md) · [Distributed inference](kernel/exo/README.md) · [Release history](CHANGELOG.md)

The project began in [July 2025](https://github.com/dddimcha/embodiOS/commit/3d0f26779e9d6b60545d4abe7366f2196171af68). The [first native kernel implementation](https://github.com/dddimcha/embodiOS/commit/5c84e8530c697ea6095a1a71b44c8bd4a8ef54a5) followed on July 31.

[Contribute](CONTRIBUTING.md) · [Report a bug](https://github.com/dddimcha/embodiOS/issues) · [Apache 2.0](LICENSE)
