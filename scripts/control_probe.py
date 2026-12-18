"""Run the simulated control experiments in QEMU using an existing kernel build."""

import argparse
import os
from pathlib import Path
import re
import select
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
COUNTERS = re.compile(
    r"PROBE: emitted=(\d+) active_ticks=(\d+) paused_ticks=(\d+) resumed_ticks=(\d+)"
)


def read_prompt(serial, timeout):
    deadline = time.monotonic() + timeout
    output = bytearray()
    while b"embodios>" not in output:
        left = deadline - time.monotonic()
        if left <= 0 or not select.select([serial], [], [], left)[0]:
            raise RuntimeError(f"prompt timeout after {timeout}s: {output[-300:]!r}")
        chunk = os.read(serial.fileno(), 8192)
        if not chunk:
            raise RuntimeError(f"QEMU closed the serial port: {output[-300:]!r}")
        output.extend(chunk)
        if len(output) > 4 * 1024 * 1024:
            raise RuntimeError("serial output exceeded 4 MiB without a prompt")
    text = re.sub(rb"\x1b\[[0-9;]*m", b"", output).decode(errors="replace")
    return text.replace("\r", "")


def check_probe(text):
    match = COUNTERS.search(text)
    if not match or "PROBE: PASS" not in text or "PROBE: FAIL" in text:
        raise RuntimeError("missing or failed motor probe")
    emitted, active, paused, resumed = map(int, match.groups())
    if not (2 <= emitted <= 3 and paused > 0 and 0 < resumed <= active):
        raise RuntimeError(f"inconsistent counters: {match.group()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pi3", action="store_true", help="use the raspi3b machine")
    parser.add_argument("--timeout", type=int, default=360, help="host seconds per command")
    args = parser.parse_args()
    if args.pi3:
        cmd = ["qemu-system-aarch64", "-M", "raspi3b", "-m", "1G"]
        image = ROOT / "kernel/kernel8.img"
    else:
        cmd = ["qemu-system-x86_64", "-m", "1024M"]
        image = ROOT / "kernel/embodios.elf"
    if not image.is_file():
        parser.error(f"build {image} first")
    cmd += ["-kernel", str(image), "-display", "none", "-serial", "stdio",
            "-monitor", "none", "-nic", "none", "-no-reboot"]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as guest:
        try:
            read_prompt(guest.stdout, args.timeout)
            for command, expected in [
                ("emgtest synthetic", "EMGTEST: PASS"),
                ("motor llm off", "MOTOR: LLM policy hook OFF"),
                ("motor run 3000", "MOTOR: run complete"),
                ("motor probe", "PROBE: PASS"),
            ]:
                print(f"> {command}", flush=True)
                guest.stdin.write((command + "\r").encode())
                guest.stdin.flush()
                text = read_prompt(guest.stdout, args.timeout)
                for line in text.splitlines():
                    if line.startswith(("EMGTEST:", "PROBE:", "JITTER:", "MOTOR:")):
                        print(line, flush=True)
                if expected not in text:
                    raise RuntimeError(f"{command} failed: {text[-400:]}")
                if command.startswith("motor run") and not re.search(
                    r"run complete .* [1-9]\d* control ticks", text
                ):
                    raise RuntimeError("no baseline control ticks")
                if command == "motor probe":
                    check_probe(text)
        finally:
            if guest.poll() is None:
                guest.terminate()
                try:
                    guest.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    guest.kill()


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError) as error:
        sys.exit(str(error))
