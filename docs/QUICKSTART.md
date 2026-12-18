# Quickstart

Compare simulated control at idle with a run that deliberately pauses local inference. No physical actuator is needed.

## Prerequisites

Use an x86-64 ELF compiler, GNU Make, Python 3, curl and QEMU. GRUB and xorriso are only needed for ISO builds. GNU timeout is used by the kernel test suite. For ARM64 use a separate checkout with aarch64-elf-gcc or aarch64-linux-gnu-gcc and qemu-system-aarch64.

**macOS:**

```bash
brew install x86_64-elf-gcc x86_64-elf-binutils qemu coreutils
```

**Ubuntu/Debian:**

```bash
sudo apt install build-essential python3 curl qemu-system-x86
```

**Arch Linux:**

```bash
sudo pacman -S x86_64-elf-gcc x86_64-elf-binutils grub xorriso qemu
```

## Build and run

```bash
git clone https://github.com/dddimcha/embodiOS.git
cd embodiOS

./embodi pull smollm   # download SmolLM-135M-Instruct Q4_K_M (~106 MB, sha256-verified)
./embodi build         # build the kernel; the model is linked into embodios.elf
./embodi run           # boot in QEMU (direct kernel, PVH)
```

At the serial prompt, run each line separately.

```text
emgtest synthetic
motor llm off
motor run 3000
motor probe
shutdown
```

Look for `EMGTEST: PASS`, a baseline jitter report and `PROBE: PASS`. The
first model load can take several minutes under emulation. From the host
you can automate the same checks with `python3 scripts/control_probe.py`.
See [how to read the counters](control-probe.md).

For chat, use `talk` or `chat What is the capital of Italy?`. The older
[Pi 3 boot recording](demo-v0.9.0.gif) shows the v0.9.0 chat interface.

## Other ways to boot

**Bootable ISO (BIOS + UEFI hybrid):**

```bash
./embodi iso                 # → dist/embodios.iso (hybrid BIOS+UEFI)
./embodi run --iso           # boot the ISO in QEMU (BIOS)
./embodi run --iso --uefi    # boot the ISO under UEFI (OVMF)
```

**USB stick / real hardware:**

```bash
sudo dd if=dist/embodios.iso of=/dev/sdX bs=4M status=progress conv=fsync
```

Boot the target machine from the USB stick (BIOS boot menu: F12/F2/Del).

**Release bundle** (`elf` + `iso` + QUICKSTART in `dist/`):

```bash
./embodi release
```

## Useful CLI commands

```
./embodi pull <smollm|tinyllama|all>   # download models (manifest-verified)
./embodi build [--debug]               # build the kernel
./embodi iso [--model <gguf>]          # create bootable ISO
./embodi run [--iso] [--uefi] [--memory 2G]   # run in QEMU
./embodi test                          # run the kernel test suite
./embodi clean                         # clean build artifacts
```

## Notes

- QEMU timing depends on the host and the emulated clock. Measure physical motion on the target board.
- **Bigger models:** TinyLlama-1.1B runs from a virtio-blk disk image
  (`./embodi pull tinyllama`, then `loadmodel` in the shell with ≥3 GB RAM).
- **Troubleshooting:** see the [Wiki](https://github.com/dddimcha/embodiOS/wiki)
  or open an [issue](https://github.com/dddimcha/embodiOS/issues).
