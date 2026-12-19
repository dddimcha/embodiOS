# Replay a release while the model generates or waits

**Question.** Does the algorithm recognise the release signal when model generation has stopped, and how long does that take?

Run `emgprobe all` in the embodiOS shell. It is a simulation for QEMU and for bench builds without an actuator driver. The input is a synthetic record. The output is an event log in memory. Nothing moves.

## What runs

1. **Refusal first.** A build with a real actuator driver (`BOARD_HAS_EMG_HW=1`, Pi 4 and Pi 5) prints `refused reason=real_actuator_build` and returns before any driver or EMG call. On those builds the body of the command is compiled out. A second check compares link-time addresses, so a strong `actuator_*` override is also refused.
2. **A private pipeline.** The probe owns its filter chains, calibration and classifier state. It does not read the hardware source and does not touch the state used by `emg`, `emgtest` and `m0demo`. The classifier step it calls is pure. It has no path to `actuator_init`, `actuator_set` or `actuator_estop`. Model tokens are discarded.
3. **One record, three runs.** The record is 1,400 samples at 1 kHz: 300 rest, 150 ramp up, 350 hold, 600 rest. The release is sample 800. The integer generator gives the same counts on every target.

| Run | Model | When the record starts |
|---|---|---|
| `baseline` | none | at once |
| `generate` | normal generation | 20 ms after the first token |
| `pause` | held inside its first-token callback for a fixed window, default 2,000 ms | 20 ms after the hold begins |

4. **Samples follow the clock.** Sample *n* is due at `t_arm + n / fs` on a free-running counter (HPET on x86-64, CNTVCT on ARM64). The 1 kHz timer callback feeds every sample that is due, up to 32 per call. A late tick delays samples. It does not drop them. So the release arrives on time whether or not the model task makes progress.
5. **The pause window is fixed.** It does not wait for the decision. At the resume instant the probe records, with the tick masked, whether the classifier had already returned to REST.
6. **The window is judged by due times.** The release counts as "inside the pause" when its sample was due before the pause ended. It counts as "inside generation" when the sample of the release decision was due before generation ended. A release that was due inside the window but was fed or decided after it is a failure. It is not reported as "no overlap".

The timer callback prints nothing, allocates nothing and takes no lock. The command prints nothing while a record plays, because console output masks interrupts. Every exit path unregisters the callback and disarms the record.

## Two time scales

| Scale | Meaning | Depends on |
|---|---|---|
| Record time | sample index / sample rate | the record and the algorithm only |
| Clock time | the guest counter, in microseconds from the start of the run | the timer, the emulator and the load |

Each event carries both: the sample index `n`, the time the sample was due (`due_us`) and the time the callback fed it (`fed_us`). `latency_record_us` is the decision sample minus the release sample. `latency_clock_us` is the decision feed time minus the release due time. The poll reads the clock once on entry, so all samples caught up in one batch share that timestamp. The metric excludes the execution time between poll entry and classifier completion. A run fails when `latency_clock_us` is above 100 ms (`budget_us`). That is the budget `emgtest synthetic` already uses.

**This is a detection delay inside a simulation.** It is not the time a hand needs to open. No motor, gearbox, sensor or skin is in the loop.

## Output

Every line starts with `EMGPROBE: v=1`.

| Line | Content |
|---|---|
| `trace` | record layout and FNV-1a checksum |
| `mark` | printed before and after the timed window, for the host clock check |
| `begin` | clock source and frequency, tick source and nominal rate |
| `cal` | private calibration |
| `phase` | `register`, `gen_start`, `first_token`, `pause_begin`, `arm`, `pause_end`, `gen_end`, `stop` |
| `event` | `onset_input`, `release_input` (input feed), `decision` (classifier), `fault`; each with the model phase seen by the callback |
| `latency` | release due and feed times (input feed), decision sample and feed time (classifier), both latencies, the budget |
| `samples` | fed, dropped, late, worst and mean lateness, largest catch-up batch, checksum of what was fed |
| `model` | tokens, `workload_failed`, pause length, phase at the release and at the decision, `overlap`, `rest_at_resume` |
| `end` | missed onset, missed release, false triggers, verdict and reason |

A value that was not observed prints as `none`. It is never replaced by zero.

| Verdict | Meaning |
|---|---|
| `PASS` | every sample fed, both transitions seen, no false trigger, release and decision inside the window under test, decision within the budget |
| `NO_OVERLAP` | the run is valid, but the release was not due inside generation (`release_outside_generation`) or inside the pause (`release_outside_pause`). Nothing can be said about the window |
| `FAIL` | anything else. The reason names the first problem found. A decision over the budget is a `FAIL` even when the release was not due inside the window |

| `FAIL` reason | Meaning |
|---|---|
| `missed_release`, `missed_onset` | the transition was not observed. The latency prints as `none` |
| `false_trigger` | a transition where the record has none |
| `incomplete`, `events_lost`, `trace_mismatch` | samples were not all fed, the event buffer overflowed, or the fed checksum differs |
| `release_over_budget` | the decision came more than 100 ms after the release was due |
| `no_rest_before_resume` | pause run: generation resumed before the classifier returned to REST |
| `decision_after_generation` | generate run: the decision was due while the model generated but arrived after it ended |
| `workload_failed`, `generation_did_not_resume`, `fault`, `not_armed` | the model run or the probe itself did not work. In the pause run the model must produce a token after the hold |

## Reproduce

Build with the default SmolLM GGUF embedded, as in the [quickstart](QUICKSTART.md). Then, from the project root:

```sh
python3 scripts/emg_release_probe.py                 # x86-64
python3 scripts/emg_release_probe.py --repeat 3      # three independent sets of runs
make -C kernel ARCH=aarch64 BOARD=pi3                # in a separate clean checkout
python3 scripts/emg_release_probe.py --pi3
python3 scripts/emg_release_probe.py --from-log docs/release-probe-x86.txt --repeat 3   # re-check a saved log
python3 scripts/emg_release_probe.py --from-log docs/release-probe-pi3.txt --repeat 2
python3 scripts/emg_release_probe.py --export-only out/                      # record + reference events
```

`--from-log` takes the same options as the run that wrote the file. A log with a missing, extra or reordered section does not pass.

The runner boots QEMU without a network adapter. Each command has a host timeout (`--timeout`, default 600 s). It runs `emgtest synthetic` and `emg` before and after, to show that the older commands and the shared EMG state did not change.

The runner does not trust the summary lines. It:

- rebuilds the record in Python and compares the checksum with what the guest fed;
- recomputes every latency, counter and verdict from the raw events and fails on any difference;
- compares the decisions with a double-precision model of the filter and classifier (±3 samples), so a decision at an impossible place is rejected;
- requires, in the pause run, a REST decision tagged `paused`, fed before `pause_end`, and `rest_at_resume=1`;
- checks the geometry of each run: the record starts 20 ms after the first token, the pause is not shorter than the command asked for, and no event is later than the end of the run. A pause that lasted more than 2 ms longer is printed as a `NOTE`;
- checks the sample counters against the events and against each other;
- requires the planned sections in the planned order, and a host time stamp at both ends of every run;
- rejects a log in which two runs have the same time stamps in every line, because a copied run is not a second measurement;
- compares the guest clock with the host clock across each run (±15 %);
- runs two negative controls. `emgprobe pause 850` must end in `FAIL no_rest_before_resume`. `emgprobe pause 400` must end in `NO_OVERLAP release_outside_pause`. Any other verdict or reason fails the test;
- damages its own good log (missing transition, zero latency, cut-off log, moved decision, late decision, wrong checksum, shorter pause, understated counters, removed host stamps and more) and fails if any damaged copy is accepted. It does the same to the two controls. The `SELFTEST` line gives the number of damaged copies.

`--export-only DIR` writes `emg_release_trace.csv` (the input record) and `emg_release_reference.json` (input events and expected decisions). The [Linux harness](../tools/linux-release-replay/README.md) reads the same record.

## Limits

- **Small sample.** The tables below list single runs. They support no percentile and no worst-case bound.
- **Emulation.** QEMU delivers the 1 kHz tick late and unevenly, and the amount changes with host load. `late` counts samples fed one period or more after they were due. The guest clock is derived from the host clock. The ±15 % check catches a wrong clock rate, not small drift.
- **The delay is set by the algorithm.** The envelope filter needs about 62 samples to fall below the release threshold. A system that polls at 1 kHz within a few milliseconds gives the same answer.
- **The pause is cooperative.** The generator waits in its callback with interrupts enabled. This is not a crash, a memory fault or a stall with interrupts masked.
- **`deterministic on` does not pass.** In that mode the engine masks interrupts for each token, so the timer callback cannot run while a token is computed. The probe reports the mode as `irq_off_mode=1`. One x86-64 run with 4 tokens gave `FAIL release_over_budget`: the decision arrived 1.7 s after the release was due. The answer to the question above is "yes" only with that mode off, which is the default.
- **The generate run needs overlap.** If generation ends before the release decision is due, the verdict is `NO_OVERLAP`. Raise the token count.
- **The 100 ms budget is a test limit.** It is taken from `emgtest synthetic`. It is not a requirement derived from a device or a standard.
- **The controls depend on timing.** A stall of the emulator of tens of milliseconds at the end of a short pause can change the outcome of a control. The test then fails. Run it again on a quiet host.
- **Lateness counters are a guest summary.** The script recomputes latencies and verdicts from the events. It can only cross-check `late`, `max_late_us` and the poll counts. It cannot rebuild them.
- **Synthetic signal.** The record is generated, not recorded from a person. No test here involves a person or a connected actuator.
- **One classifier.** A different threshold or filter changes the record-time delay. Compare runs only when the algorithm is the same.

This test makes no claim about clinical use, and no claim that embodiOS is faster or safer than Linux. See the [Linux comparison](linux-comparison.md).

## Recorded examples

Two saved logs: [x86-64](release-probe-x86.txt), three sets of runs, and [Pi 3 emulation](release-probe-pi3.txt), two sets. Each row is one run. Times are in milliseconds.

**x86-64.** QEMU 10.1.1, 1 GB, clock HPET 100 MHz, tick LAPIC at a nominal 1,000 Hz, 4 tokens in the generate run.

| Set | Run | Verdict | Latency, record time | Latency, clock time | Release input fed late by | Late samples of 1,400 | Worst sample lateness | Model phase at release → decision | REST before resume |
|---|---|---|---|---|---|---|---|---|---|
| 1 | baseline | PASS | 62.00 | 62.09 | 1.29 | 475 | 2.33 | no model | n/a |
| 1 | generate | PASS | 62.00 | 62.60 | 1.33 | 475 | 1.54 | generating → generating | n/a |
| 1 | pause | PASS | 62.00 | 63.27 | 1.27 | 477 | 1.57 | paused → paused | yes |
| 2 | baseline | PASS | 62.00 | 62.02 | 1.20 | 477 | 2.82 | no model | n/a |
| 2 | generate | PASS | 62.00 | 62.09 | 0.56 | 475 | 1.55 | generating → generating | n/a |
| 2 | pause | PASS | 62.00 | 63.44 | 1.29 | 476 | 1.53 | paused → paused | yes |
| 3 | baseline | PASS | 62.00 | 62.82 | 0.32 | 477 | 1.60 | no model | n/a |
| 3 | generate | PASS | 62.00 | 62.29 | 0.21 | 476 | 1.54 | generating → generating | n/a |
| 3 | pause | PASS | 62.00 | 62.09 | 1.27 | 476 | 2.60 | paused → paused | yes |
| control | `pause 850` | FAIL `no_rest_before_resume`, as required | 62.00 | 62.66 | 0.32 | 469 | 1.54 | paused → resumed | no |
| control | `pause 400` | NO_OVERLAP `release_outside_pause`, as required | 62.00 | 62.74 | 0.81 | 470 | 1.53 | resumed → resumed | no |

**Pi 3 emulation (`raspi3b`).** QEMU 10.1.1, clock CNTVCT 62.5 MHz, tick CNTP at a nominal 1,000 Hz, 8 tokens in the generate run.

| Set | Run | Verdict | Latency, record time | Latency, clock time | Release input fed late by | Late samples of 1,400 | Worst sample lateness | Model phase at release → decision | REST before resume |
|---|---|---|---|---|---|---|---|---|---|
| 1 | baseline | PASS | 62.00 | 62.67 | 0.72 | 503 | 1.94 | no model | n/a |
| 1 | generate | PASS | 62.00 | 62.87 | 0.79 | 494 | 1.56 | generating → generating | n/a |
| 1 | pause | PASS | 62.00 | 62.21 | 1.49 | 499 | 1.63 | paused → paused | yes |
| 2 | baseline | PASS | 62.00 | 63.24 | 0.74 | 501 | 1.62 | no model | n/a |
| 2 | generate | PASS | 62.00 | 63.07 | 1.23 | 497 | 1.62 | generating → generating | n/a |
| 2 | pause | PASS | 62.00 | 62.65 | 0.37 | 486 | 2.05 | paused → paused | yes |
| control | `pause 850` | FAIL `no_rest_before_resume`, as required | 62.00 | 62.47 | 0.31 | 498 | 1.62 | paused → resumed | no |
| control | `pause 400` | NO_OVERLAP `release_outside_pause`, as required | 62.00 | 62.63 | 1.07 | 494 | 1.58 | resumed → resumed | no |

What the 19 runs show:

- **The release was recognised in every run.** The onset decision is at sample 372 and the release decision at sample 862 in all runs, as in the reference model. Missed samples: 0. Missed releases: 0. False triggers: 0.
- **Pause runs.** The model was held for 2,000 ms after its first token. The release was due 820 ms into the hold. The REST decision was fed 62.09–63.44 ms (x86-64) and 62.21–62.65 ms (Pi 3) after the release was due, while the model was still held. After the hold the model produced two more tokens.
- **Record time against clock time.** 62.00 ms of every latency is the algorithm. The rest, at most 1.5 ms here, is the timer.
- **Late samples.** QEMU delivered 910 to 944 timer calls during the 1.4 s record, where 1,400 are nominal. About one sample in three was fed one period or more late. The next call fed it, so the worst lateness was 2.82 ms.
- **Clocks.** The guest clock ran at 0.994 to 1.000 of the host clock.
- **Older commands.** `emgtest synthetic` gave the same transitions before and after (1,529 ms and 3,556 ms). The `emg` state dump was identical. `motor probe` passed.
- **False-success check.** The original validator rejected 137 damaged copies of the x86-64 log and 94 of the Pi 3 log. The token-budget check brings the counts to 140 and 96. None was accepted.

`deterministic on`, one x86-64 run, not in the saved logs: `emgprobe generate 4` gave `FAIL release_over_budget`, with the decision 1,676 ms after the release was due. `emgprobe pause 2000` passed with 62.53 ms, because the hold runs with interrupts on. After `deterministic off`, `emgprobe baseline` passed with 62.12 ms.

Tools: QEMU 10.1.1, `x86_64-elf-gcc` 15.2.0, `aarch64-elf-gcc` 15.2.0, on one Apple-silicon laptop. Both targets are emulated. No run on hardware was made.

Model file: `smollm-135m.gguf`, 105,454,208 bytes, SHA-256 `e9e0fdd4948a2bd732a039e91d10505629e952b05eebb4aa4c8b9ab677321070`. **This is not the file in `models/manifest.json`** (`4e5042ff…`), which was not on the test machine. The probe discards the tokens, so the model changes only when the tokens arrive. A separate check with the manifest file follows.

### Verification with the default model

A clean rebuild used the 105,453,984-byte GGUF whose SHA-256 matches `models/manifest.json` (`4e5042ffdf8aa6edb75f2b13177c124a01f411bc7289f9aa14be16b47acac5bb`). Each target ran one set in QEMU 10.1.1 with the default token counts. The table gives release-to-poll times in milliseconds.

| Target | Baseline | Generating | Paused | REST before resume |
| --- | ---: | ---: | ---: | --- |
| Pi 3B emulation | 62.09 | 63.14 | 62.76 | Yes |
| x86-64 emulation | 62.65 | 62.19 | 62.10 | Yes |

Both runs passed the state checks, the 850 ms and 400 ms negative controls and the log mutation tests. The synthetic decision occurred at sample 862. These measurements do not include a physical actuator.
