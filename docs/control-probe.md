# Pause inference and measure control progress

Run `motor probe` in the embodiOS shell with the default SmolLM GGUF embedded. It uses the simulated motor on both CPU targets. It never routes model output to a physical actuator.

## What runs

1. Load and tokenize the prompt before starting the timer. The first run can take several minutes under software emulation.
2. Start the existing simulated PID callback. Request at most three tokens from the streaming inference engine.
3. At the first emitted token, wait for 500 guest milliseconds with interrupts enabled. The generator is blocked inside its synchronous callback. The simulated controller has its own timer interrupt.
4. Resume the generator, unregister the timer, then report the counters and jitter. The probe discards the reply and bypasses the optional model-driven setpoint experiment.

| Counter | Meaning |
|---|---|
| `emitted` | Non-stop token callbacks observed |
| `active_ticks` | PID callbacks during the request, excluding the deliberate pause |
| `paused_ticks` | PID callbacks inside the pause |
| `resumed_ticks` | Subset of active ticks after leaving the pause |

A pass requires at least two emitted tokens and nonzero counts during and after the pause. The three counters overlap. Never add resumed ticks to active ticks.

## Reproduce

Follow the [quickstart](QUICKSTART.md) for a clean x86-64 build. For an automated run from the project root use `python3 scripts/control_probe.py`. For ARM64 build in a separate clean checkout with the same model.

```sh
./embodi pull smollm
make -C kernel ARCH=aarch64 BOARD=pi3
python3 scripts/control_probe.py --pi3
```

The runner boots QEMU without a network adapter. It checks the serial prompt, EMG replay, simulated motor baseline and pause probe, then terminates the emulator. Each command has a host timeout. Keep the output and record your compiler, model checksum and QEMU version.

## Limits

Software emulation can distort the guest clock. The timer may clamp to the platform tick rate. The jitter buffer retains up to 8,192 samples and reports positive interval lateness only. A callback count cannot establish a worst-case bound or prove that motion followed a command. The model and controller share kernel memory. This experiment injects a cooperative delay, not memory corruption, interrupt loss or a crash.

A synthetic release during the pause is a separate command, `emgprobe`. See the [release replay](release-probe.md).

## Recorded examples

The [x86-64 run](probe-x86.txt) counted 131 simulated control updates during the pause. The [Pi 3 emulation](probe-pi3.txt) counted 227. Both emitted three tokens. These are QEMU 10.1.1 runs with SmolLM-135M-Instruct Q4_K_M and GCC 15.2 cross compilers. Different clocks and host load make the counts unsuitable for ranking processors. [Linux comparison plan](linux-comparison.md).
