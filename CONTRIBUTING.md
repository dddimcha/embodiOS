# Contributing to embodiOS

The most useful contribution is a timing result someone else can reproduce. See the [robotics roadmap](docs/ROADMAP.md) and [code of conduct](CODE_OF_CONDUCT.md).

## Run a baseline

Start with the [QEMU quickstart](docs/QUICKSTART.md). Keep a clean build directory for each CPU and board. From the repository root, run `./embodi build` and `./embodi test` with QEMU and GNU `timeout` installed. For a shell check, use `./embodi test --boot`.

## Share a result

Include the commit, compiler, emulator or exact board, clock source, model and quantization, commands and complete test summary. Label synthetic inputs and simulated actuators. Report baseline and loaded runs separately. Include missing samples, timeouts and the worst observed interval. Remove secrets and personal information before attaching logs.

## Send a change

1. Fork the repository and create a branch from `main`.
2. Keep the patch focused. Follow local C and assembly conventions and add a regression check where practical.
3. Explain any impact on timing, interrupt handling, memory or board support. Include the commands you ran and what remains untested.
4. Open a pull request. CI must pass and a maintainer must review the change before merge.

Use [Issues](https://github.com/dddimcha/embodiOS/issues) for reproducible bugs and [Discussions](https://github.com/dddimcha/embodiOS/discussions) for design questions. Follow the [security policy](SECURITY.md) for private vulnerability reports.
