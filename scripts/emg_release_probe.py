"""Time a synthetic EMG release in QEMU while the local model runs or is held.

Simulation only. The kernel command `emgprobe` replays a fixed synthetic record
and logs events in memory. This runner boots an existing kernel build, runs the
command, recomputes every result from the raw events and refuses a log it cannot
trust. It can also export the input record and the reference events for a later
run on Linux, and re-check a saved log without QEMU (--from-log).
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import select
import signal
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]

# ---------------------------------------------------------------------------
# The record. Mirrors kernel/include/embodios/emg_replay.h and the integer
# generator in kernel/core/emg/replay.c. The guest prints a checksum of what it
# fed; a mismatch with this copy fails the run.
# ---------------------------------------------------------------------------

FORMAT = 1
FS_HZ = 1000
REST, RAMP, HOLD, TAIL = 300, 150, 350, 600
ONSET_N = REST
RELEASE_N = REST + RAMP + HOLD
TOTAL = RELEASE_N + TAIL
LEAD_MS = 20
CAL_SAMPLES, CAL_SKIP, WARMUP_SAMPLES = 2000, 200, 300
SEEDS = {"record": 0x2545F491, "cal_rest": 0x7F4A7C15,
         "cal_mvc": 0x94D049BB, "warmup": 0xD6E8FEB8}
M32 = 0xFFFFFFFF

# How far a guest decision may sit from the host reference model, in samples.
# The guest runs float32 with its own sin/cos/exp; the reference runs doubles.
DECISION_TOLERANCE = 3
# Pause windows for the two negative controls (ms). The release is due
# LEAD_MS + RELEASE_N = 820 ms into the pause and decided about 62 ms later.
CONTROL_DECISION_AFTER_RESUME_MS = 850
CONTROL_RELEASE_AFTER_RESUME_MS = 400
DEFAULT_PAUSE_MS = 2000
# Shortest pause this script accepts for a passing run: the lead, the release
# sample, and 200 ms for the decision.
MIN_PAUSE_MS = LEAD_MS + RELEASE_N + 200
# EMG_REPLAY_RELEASE_BUDGET_MS: a release decided later than this on the clock,
# counted from the time the release sample was due, fails the run.
BUDGET_US = 100000
# How much longer than commanded a pause may last (us). The kernel ends it in
# a busy loop; the hosted harness ends it at a poll wake-up.
GUEST_TICKS = ("lapic", "pit", "cntp")
HOSTED_TICKS = ("clock_nanosleep_abs", "nanosleep_rel")
MAX_BATCH = 32
GUEST_CLOCKS = ("hpet", "tsc", "cntvct")
HOSTED_CLOCK = "clock_monotonic"


def _mix32(x):
    x &= M32
    x ^= x >> 16
    x = (x * 0x85EBCA6B) & M32
    x ^= x >> 13
    x = (x * 0xC2B2AE35) & M32
    x ^= x >> 16
    return x


def _isin_q15(p):
    p %= 1000
    neg = p >= 500
    if neg:
        p -= 500
    q = p * (500 - p)
    v = (32767 * 4 * q) // (312500 - q)
    return -v if neg else v


def _record_amp(n):
    if n < ONSET_N:
        return 0
    if n < ONSET_N + RAMP:
        return ((n - ONSET_N) * 1024) // RAMP
    if n < RELEASE_N:
        return 1024
    return 0


def stream_sample(stream, n, ch):
    """One synthetic ADC count, bit-identical to emg_replay_stream_sample()."""
    amp = _record_amp(n) if stream == "record" else (1024 if stream == "cal_mvc" else 0)
    c = 1 if ch else 0
    h = _mix32(SEEDS[stream] ^ (((n * 2 + c) * 0x9E3779B1) & M32))
    v = 512 + h % 61 - 30
    if amp:
        ph = n % 1000
        w = 6 * _isin_q15(ph * 90) + 4 * _isin_q15(ph * 115)
        mag = (amp * 300 * abs(w)) // (1024 * 32767 * 10)
        if c:
            mag = (mag * 7) // 10
        v += -mag if w < 0 else mag
    return max(0, min(1023, v))


def trace_fnv1a():
    h = 2166136261
    for n in range(TOTAL):
        for ch in (0, 1):
            v = stream_sample("record", n, ch)
            h = ((h ^ (v & 0xFF)) * 16777619) & M32
            h = ((h ^ (v >> 8)) * 16777619) & M32
    return h


# ---------------------------------------------------------------------------
# Host reference model of kernel/core/emg/dsp.c + classify.c (doubles). It gives
# the expected decision samples, so a log cannot claim a transition at an
# implausible place, for example at the release sample itself.
# ---------------------------------------------------------------------------

class _Biquad:
    def __init__(self, b0, b1, b2, a1, a2):
        self.c = (b0, b1, b2, a1, a2)
        self.x1 = self.x2 = self.y1 = self.y2 = 0.0

    def step(self, x):
        b0, b1, b2, a1, a2 = self.c
        y = b0 * x + b1 * self.x1 + b2 * self.x2 - a1 * self.y1 - a2 * self.y2
        self.x2, self.x1, self.y2, self.y1 = self.x1, x, self.y1, y
        return y


class _Chain:
    def __init__(self):
        import math
        q = 0.70710678
        w0 = 2 * math.pi * 50 / FS_HZ
        al = math.sin(w0) / (2 * 8.0)
        a0 = 1 + al
        self.notch = _Biquad(1 / a0, -2 * math.cos(w0) / a0, 1 / a0,
                             -2 * math.cos(w0) / a0, (1 - al) / a0)
        w0 = 2 * math.pi * 20 / FS_HZ
        cw, al = math.cos(w0), math.sin(w0) / (2 * q)
        a0 = 1 + al
        self.hp = _Biquad((1 + cw) * .5 / a0, -(1 + cw) / a0, (1 + cw) * .5 / a0,
                          -2 * cw / a0, (1 - al) / a0)
        w0 = 2 * math.pi * 450 / FS_HZ
        cw, al = math.cos(w0), math.sin(w0) / (2 * q)
        a0 = 1 + al
        self.lp = _Biquad((1 - cw) * .5 / a0, (1 - cw) / a0, (1 - cw) * .5 / a0,
                          -2 * cw / a0, (1 - al) / a0)
        self.alpha = 1 - math.exp(-2 * math.pi * 5 / FS_HZ)
        self.env = 0.0

    def step(self, raw):
        y = self.lp.step(self.hp.step(self.notch.step(float(raw))))
        self.env += self.alpha * (abs(y) - self.env)
        return self.env


_REFERENCE = None


def reference():
    """Expected calibration and decision samples for the record."""
    global _REFERENCE
    if _REFERENCE:
        return _REFERENCE
    base, mvc = [], []
    for ch in (0, 1):
        c, acc = _Chain(), 0.0
        for i in range(CAL_SAMPLES):
            env = c.step(stream_sample("cal_rest", i, ch))
            if i >= CAL_SKIP:
                acc += env
        base.append(acc / (CAL_SAMPLES - CAL_SKIP))
        c, peak = _Chain(), 0.0
        for i in range(CAL_SAMPLES):
            env = c.step(stream_sample("cal_mvc", i, ch))
            if i >= CAL_SKIP:
                peak = max(peak, env)
        mvc.append(peak)
    chains, cls, agg, decisions = [_Chain(), _Chain()], [0, 0], 0, []
    for i in range(WARMUP_SAMPLES):
        for ch in (0, 1):
            chains[ch].step(stream_sample("warmup", i, ch))
    for n in range(TOTAL):
        for ch in (0, 1):
            env = chains[ch].step(stream_sample("record", n, ch))
            rng = max(1.0, mvc[ch] - base[ch])
            if cls[ch] == 0 and env > base[ch] + 0.25 * rng:
                cls[ch] = 1
            elif cls[ch] == 1 and env < base[ch] + 0.15 * rng:
                cls[ch] = 0
        now = 1 if any(cls) else 0
        if now != agg:
            decisions.append((n, agg, now))
            agg = now
    onset = [n for n, a, b in decisions if b == 1]
    release = [n for n, a, b in decisions if b == 0]
    if len(decisions) != 2 or not onset or not release:
        raise RuntimeError(f"reference model: unexpected decisions {decisions}")
    _REFERENCE = {
        "baseline_milli": [int(v * 1000) for v in base],
        "mvc_milli": [int(v * 1000) for v in mvc],
        "onset_decision_n": onset[0],
        "release_decision_n": release[0],
        "tolerance_samples": DECISION_TOLERANCE,
    }
    return _REFERENCE


# ---------------------------------------------------------------------------
# Parsing
# ---------------------------------------------------------------------------

class ProbeError(RuntimeError):
    """The log is missing, inconsistent, or shows a failed run."""


LINE = re.compile(r"^EMGPROBE: v=(\d+) ([a-z_]+)((?: [A-Za-z0-9_]+=[^ =]+)*)$")
RUN_LINES = ("begin", "cal", "latency", "samples", "model", "end")
PHASES = ("none", "prompt", "generating", "paused", "resumed", "done")
EVENT_KINDS = ("onset_input", "release_input", "decision", "fault")


def parse_line(line):
    m = LINE.match(line)
    if not m:
        raise ProbeError(f"malformed line: {line!r}")
    if int(m.group(1)) != FORMAT:
        raise ProbeError(f"unknown format version in: {line!r}")
    fields = {}
    for item in m.group(3).split():
        key, value = item.split("=", 1)
        if key in fields:
            raise ProbeError(f"duplicate key {key} in: {line!r}")
        fields[key] = value
    return m.group(2), fields


def num(fields, key):
    value = fields.get(key)
    if value is None or not re.fullmatch(r"\d{1,18}", value):
        raise ProbeError(f"missing, negative or non-numeric {key}: {fields}")
    return int(value)


def opt(fields, key):
    if fields.get(key) == "none":
        return None
    return num(fields, key)


def parse_session(lines):
    """Split the EMGPROBE lines of one command into run blocks."""
    session = {"trace": None, "runs": [], "done": None, "refused": None, "errors": []}
    block = None
    for line in lines:
        kind, f = parse_line(line)
        if session["done"] is not None:
            raise ProbeError(f"output after the done line: {line!r}")
        if kind == "trace":
            if session["trace"] is not None or session["runs"] or block:
                raise ProbeError("trace line repeated or out of place")
            session["trace"] = f
        elif kind == "refused":
            session["refused"] = f.get("reason", "unknown")
        elif kind == "error":
            session["errors"].append(f)
        elif kind == "done":
            if block is not None:
                raise ProbeError("done line inside an open run")
            session["done"] = f
        elif kind == "mark" and f.get("name") == "open":
            if block is not None:
                raise ProbeError(f"run {block['label']} has no end line")
            block = {"label": f.get("run"), "marks": {"open": f}, "phases": {},
                     "events": [], "lines": {}}
        else:
            if block is None or f.get("run") != block["label"]:
                raise ProbeError(f"line outside its run: {line!r}")
            if kind == "mark":
                if f.get("name") != "close" or "close" in block["marks"]:
                    raise ProbeError(f"unexpected mark: {line!r}")
                block["marks"]["close"] = f
            elif kind == "phase":
                name = f.get("name")
                if name in block["phases"]:
                    raise ProbeError(f"phase {name} repeated in run {block['label']}")
                block["phases"][name] = num(f, "t_us")
            elif kind == "event":
                block["events"].append(f)
            elif kind in RUN_LINES:
                if kind in block["lines"]:
                    raise ProbeError(f"{kind} line repeated in run {block['label']}")
                block["lines"][kind] = f
                if kind == "end":
                    session["runs"].append(block)
                    block = None
            else:
                raise ProbeError(f"unknown line type: {line!r}")
    if block is not None:
        raise ProbeError(f"run {block['label']} has no end line (truncated log?)")
    return session


# ---------------------------------------------------------------------------
# Validation: recompute everything from the raw events
# ---------------------------------------------------------------------------

def _close(a, b, tolerance=2):
    return a is not None and b is not None and abs(a - b) <= tolerance


def _before(due_us, end_us, guest_says):
    """due < end, as the guest computed it in clock counts. Within 1 us of
    the boundary the microsecond values cannot decide; take the guest's."""
    if abs(due_us - end_us) <= 1 and guest_says in ("0", "1"):
        return guest_says == "1"
    return due_us < end_us


def check_run(block, host_us=None, clock_tolerance=0.15, hosted=False):
    """Recompute one run from its events. Returns a result dict; raises
    ProbeError when the log contradicts itself. The verdict in the result is
    the recomputed one and is known to equal the guest's."""
    label = block["label"]
    for kind in RUN_LINES:
        if kind not in block["lines"]:
            raise ProbeError(f"run {label}: no {kind} line")
    if "close" not in block["marks"]:
        raise ProbeError(f"run {label}: no close mark")
    begin, cal, lat, smp, model, end = (block["lines"][k] for k in RUN_LINES)
    kind = begin.get("kind")
    if kind not in ("baseline", "generate", "pause"):
        raise ProbeError(f"run {label}: unknown kind {kind}")
    ref = reference()
    fnv = trace_fnv1a()

    for key, want in (("fs_hz", FS_HZ), ("samples", TOTAL), ("onset_n", ONSET_N),
                      ("release_n", RELEASE_N), ("trace_fnv", fnv)):
        if num(begin, key) != want:
            raise ProbeError(f"run {label}: {key}={begin.get(key)}, this script expects {want}")
    clock_hz = num(begin, "clock_hz")
    tick_hz = num(begin, "tick_hz")
    if clock_hz < 1000000 or tick_hz <= 0:
        raise ProbeError(f"run {label}: unusable clock_hz={clock_hz} tick_hz={tick_hz}")
    clock = begin.get("clock")
    tick = begin.get("tick")
    if hosted != (clock == HOSTED_CLOCK) or (not hosted and clock not in GUEST_CLOCKS) or \
       tick not in (HOSTED_TICKS if hosted else GUEST_TICKS):
        raise ProbeError(f"run {label}: clock={clock} tick={tick} does not fit a "
                         f"{'hosted harness' if hosted else 'kernel'} log")
    if num(lat, "budget_us") != BUDGET_US:
        raise ProbeError(f"run {label}: budget_us={lat.get('budget_us')}, expected {BUDGET_US}")

    # Calibration must match the reference model closely (same input, same math).
    for ch in (0, 1):
        for name in ("baseline", "mvc"):
            got = num(cal, f"{name}{ch}_milli")
            want = ref[f"{name}_milli"][ch]
            if abs(got - want) > max(50, want // 50):
                raise ProbeError(f"run {label}: {name}{ch}={got} milli, reference {want}")

    phases = block["phases"]
    arm_us = phases.get("arm")
    stop_us = phases.get("stop")
    if stop_us is None or not _close(num(block["marks"]["close"], "clock_us"), stop_us):
        raise ProbeError(f"run {label}: the close mark and the stop phase disagree")
    events = []
    for index, f in enumerate(block["events"]):
        if num(f, "seq") != index:
            raise ProbeError(f"run {label}: event sequence broken at {index}")
        ev = {"kind": f.get("kind"), "n": num(f, "n"), "from": f.get("from"),
              "to": f.get("to"), "due_us": num(f, "due_us"), "fed_us": num(f, "fed_us"),
              "phase": f.get("phase"), "env_milli": num(f, "env_milli")}
        if ev["kind"] not in EVENT_KINDS or ev["phase"] not in PHASES:
            raise ProbeError(f"run {label}: bad event {f}")
        if not 0 <= ev["n"] < TOTAL:
            raise ProbeError(f"run {label}: event sample {ev['n']} outside the record")
        if ev["fed_us"] < ev["due_us"]:
            raise ProbeError(f"run {label}: sample {ev['n']} fed before it was due")
        if ev["fed_us"] > stop_us:
            raise ProbeError(f"run {label}: sample {ev['n']} fed after the poll source stopped")
        if arm_us is None or not _close(ev["due_us"], arm_us + ev["n"] * 1000000 // FS_HZ):
            raise ProbeError(f"run {label}: sample {ev['n']} due time is off its schedule")
        if events and (ev["n"] < events[-1]["n"] or ev["fed_us"] < events[-1]["fed_us"]):
            raise ProbeError(f"run {label}: events out of order")
        events.append(ev)
    if num(end, "events") != len(events):
        raise ProbeError(f"run {label}: {end.get('events')} events announced, "
                         f"{len(events)} present")

    # Walk the decisions as a state machine.
    state, rel_in, on_dec, rel_dec = "REST", None, None, None
    false_contract = false_rest = onset_inputs = release_inputs = faults = 0
    for ev in events:
        if ev["kind"] == "onset_input":
            onset_inputs += 1
            if ev["n"] != ONSET_N:
                raise ProbeError(f"run {label}: onset input at sample {ev['n']}")
        elif ev["kind"] == "release_input":
            release_inputs += 1
            rel_in = ev
            if ev["n"] != RELEASE_N:
                raise ProbeError(f"run {label}: release input at sample {ev['n']}")
        elif ev["kind"] == "fault":
            faults += 1
        else:
            if ev["from"] != state or ev["to"] == state or ev["to"] not in ("REST", "CONTRACT"):
                raise ProbeError(f"run {label}: impossible decision {ev}")
            state = ev["to"]
            if state == "CONTRACT":
                if ev["n"] < ONSET_N or ev["n"] >= RELEASE_N:
                    false_contract += 1
                elif on_dec is None:
                    on_dec = ev
            elif ev["n"] < RELEASE_N:
                false_rest += 1
            elif rel_dec is None:
                rel_dec = ev
    if onset_inputs > 1 or release_inputs > 1:
        raise ProbeError(f"run {label}: an input event is logged twice")

    # Sample counters, cross-checked against what the events prove.
    fed, dropped = num(smp, "fed"), num(smp, "dropped")
    if fed + dropped != TOTAL or fed < 0 or dropped < 0:
        raise ProbeError(f"run {label}: fed={fed} dropped={dropped} do not add up to {TOTAL}")
    if (fed > ONSET_N) != (onset_inputs == 1) or (fed > RELEASE_N) != (release_inputs == 1):
        raise ProbeError(f"run {label}: input events do not match {fed} fed samples")
    late, max_batch, batch_caps = num(smp, "late"), num(smp, "max_batch"), num(smp, "batch_caps")
    polls, polls_armed, polls_fed = (num(smp, k) for k in ("polls", "polls_armed", "polls_fed"))
    max_late, mean_late = opt(smp, "max_late_us"), opt(smp, "mean_late_us")
    max_gap, span = opt(smp, "max_gap_us"), opt(smp, "record_span_us")
    if (fed > 0) != (max_late is not None) or (fed > 0) != (mean_late is not None) or \
       (fed > 0) != (span is not None) or (polls_armed >= 2) != (max_gap is not None):
        raise ProbeError(f"run {label}: a time is printed for something not observed, "
                         f"or missing for something observed: {smp}")
    if fed and mean_late > max_late:
        raise ProbeError(f"run {label}: mean_late_us is above max_late_us: {smp}")
    period_us = 1000000 // FS_HZ
    # A poll that feeds k samples proves that k-1 of them were at least one
    # period late, and that the first of them was k-1 periods late.
    if not (0 <= late <= fed and polls >= polls_armed >= polls_fed >= 0 and
            0 <= batch_caps <= polls_fed and 0 <= max_batch <= MAX_BATCH and
            polls_fed * max_batch >= fed and late >= fed - polls_fed and
            (batch_caps == 0 or max_batch == MAX_BATCH)):
        raise ProbeError(f"run {label}: sample counters are inconsistent: {smp}")
    if fed and (polls_fed < 1 or max_batch < 1):
        raise ProbeError(f"run {label}: samples fed without a poll")
    if fed and max_late + 2 < (max_batch - 1) * period_us:
        raise ProbeError(f"run {label}: max_late_us is below what max_batch proves: {smp}")
    if events:
        lateness = {ev["n"]: ev["fed_us"] - ev["due_us"] for ev in events}
        proven_late = sum(1 for v in lateness.values() if v >= 1000000 // FS_HZ + 2)
        if max_late is None or max_late + 2 < max(lateness.values()) or late < proven_late or \
           mean_late > max_late or span + 2 < events[-1]["fed_us"] - events[0]["fed_us"]:
            raise ProbeError(f"run {label}: the samples line understates what the events show")

    missed_onset, missed_release = on_dec is None, rel_dec is None
    for key, value in (("missed_onset", int(missed_onset)), ("missed_release", int(missed_release)),
                       ("false_contract", false_contract), ("false_rest", false_rest),
                       ("fault", int(faults > 0))):
        if num(end, key) != value:
            raise ProbeError(f"run {label}: {key}={end.get(key)} but the events give {value}")

    # Latency: recomputed, then compared with the guest's summary. A latency
    # without a decision event, or a decision without a latency, is rejected.
    lat_record = lat_clock = rel_late = dec_late = None
    if rel_in is not None:
        rel_late = rel_in["fed_us"] - rel_in["due_us"]
    if rel_dec is not None:
        lat_record = (rel_dec["n"] - RELEASE_N) * 1000000 // FS_HZ
        dec_late = rel_dec["fed_us"] - rel_dec["due_us"]
        if rel_in is None:
            raise ProbeError(f"run {label}: release decision without a release input")
        lat_clock = rel_dec["fed_us"] - rel_in["due_us"]
        if abs(rel_dec["n"] - ref["release_decision_n"]) > DECISION_TOLERANCE:
            raise ProbeError(f"run {label}: release decided at sample {rel_dec['n']}, the "
                             f"reference model gives {ref['release_decision_n']}")
        if lat_record <= 0 or lat_clock <= 0:
            raise ProbeError(f"run {label}: non-positive release latency")
    if on_dec is not None and abs(on_dec["n"] - ref["onset_decision_n"]) > DECISION_TOLERANCE:
        raise ProbeError(f"run {label}: onset decided at sample {on_dec['n']}, the "
                         f"reference model gives {ref['onset_decision_n']}")
    for key, value, tol in (
            ("release_due_us", rel_in["due_us"] if rel_in else None, 0),
            ("release_fed_us", rel_in["fed_us"] if rel_in else None, 0),
            ("release_input_late_us", rel_late, 2),
            ("decision_n", rel_dec["n"] if rel_dec else None, 0),
            ("decision_fed_us", rel_dec["fed_us"] if rel_dec else None, 0),
            ("decision_late_us", dec_late, 2),
            ("latency_record_us", lat_record, 0),
            ("latency_clock_us", lat_clock, 2),
            ("onset_decision_n", on_dec["n"] if on_dec else None, 0)):
        got = opt(lat, key)
        if (got is None) != (value is None) or (value is not None and not _close(got, value, tol)):
            raise ProbeError(f"run {label}: {key}={lat.get(key)} but the events give "
                             f"{'none' if value is None else value}")

    # Model phases and the window under test.
    tokens = num(model, "tokens")
    workload_failed = num(model, "workload_failed")
    gen_rc = model.get("gen_rc", "")
    if not re.fullmatch(r"-?\d{1,9}", gen_rc):
        raise ProbeError(f"run {label}: missing or non-numeric gen_rc: {model}")
    gen_rc = int(gen_rc)
    # The kernel sets workload_failed from a negative return code. The harness
    # sets it for any failed command; its return code is 0 or the token count.
    if (not hosted and (gen_rc < 0) != bool(workload_failed)) or \
       (hosted and not workload_failed and gen_rc < 0):
        raise ProbeError(f"run {label}: gen_rc={gen_rc} contradicts "
                         f"workload_failed={workload_failed}")
    asked = num(model, "tokens_asked")
    if (kind == "baseline" and (asked or tokens or gen_rc)) or \
       (kind != "baseline" and asked < 2) or \
       (not hosted and not workload_failed and (tokens > asked or gen_rc != tokens)):
        raise ProbeError(f"run {label}: inconsistent token counts or return code")
    rar = model.get("rest_at_resume")
    lead_us = LEAD_MS * 1000
    pause_over_us = None
    for key, ev in (("phase_at_release", rel_in), ("phase_at_decision", rel_dec)):
        if model.get(key) != (ev["phase"] if ev else "none"):
            raise ProbeError(f"run {label}: {key}={model.get(key)} contradicts the events")
    order = [phases[k] for k in ("register", "gen_start", "first_token", "pause_end",
                                 "gen_end", "stop") if k in phases]
    if order != sorted(order) or "register" not in phases:
        raise ProbeError(f"run {label}: the phases are out of order: {phases}")
    rel_due_us = None if arm_us is None else arm_us + RELEASE_N * 1000000 // FS_HZ
    overlap = None
    rest_in_pause = fed_while_generating = False
    if kind == "baseline":
        if any(ev["phase"] != "none" for ev in events) or rar != "na" or tokens or \
           any(k in phases for k in ("gen_start", "first_token", "pause_begin", "pause_end",
                                     "gen_end")):
            raise ProbeError(f"run {label}: model phase in a run without a model")
        if arm_us is not None and not lead_us <= arm_us - phases["register"] <= lead_us + 5000:
            raise ProbeError(f"run {label}: the record was not armed {LEAD_MS} ms after the start")
    else:
        if "gen_start" not in phases or "gen_end" not in phases:
            raise ProbeError(f"run {label}: generation phases missing")
        if ("first_token" in phases) != (tokens >= 1) or ("arm" in phases) != (tokens >= 1):
            raise ProbeError(f"run {label}: tokens={tokens} contradicts the phases")
        anchor = "pause_begin" if kind == "pause" else "first_token"
        if tokens >= 1 and (anchor not in phases or not _close(arm_us - phases[anchor], lead_us)):
            raise ProbeError(f"run {label}: the record was not armed {LEAD_MS} ms after {anchor}")
    if kind == "generate":
        if rar != "na" or "pause_begin" in phases or "pause_end" in phases:
            raise ProbeError(f"run {label}: pause data in a generate run")
        overlap = arm_us is not None and _before(
            rel_dec["due_us"] if rel_dec else rel_due_us, phases["gen_end"], model.get("overlap"))
        fed_while_generating = bool(rel_in and rel_dec and rel_in["phase"] == "generating"
                                    and rel_dec["phase"] == "generating")
        for ev in events:
            if (ev["phase"] == "generating") != (ev["fed_us"] <= phases["gen_end"]) and \
               abs(ev["fed_us"] - phases["gen_end"]) > 1:
                raise ProbeError(f"run {label}: event phase contradicts gen_end: {ev}")
    if kind == "pause":
        begin_us, end_us = phases.get("pause_begin"), phases.get("pause_end")
        if tokens >= 1:
            if begin_us is None or end_us is None:
                raise ProbeError(f"run {label}: pause phases missing")
            delay = begin_us - phases["first_token"]
            if delay < 0 or delay > (1000000 if hosted else 0):
                raise ProbeError(f"run {label}: invalid pause start relative to first token")
            want = num(model, "pause_ms") * 1000
            # Never shorter than asked. It can be longer: the hold ends when the
            # CPU next runs, and a stalled emulator or a late wake-up adds to it.
            # A longer hold cannot turn a late decision into a pass: the budget
            # rule and the pinned verdict of each run decide that.
            if end_us - begin_us < want:
                raise ProbeError(f"run {label}: pause lasted {end_us - begin_us} us, asked {want}")
            pause_over_us = end_us - begin_us - want
            if not _close(opt(model, "pause_us"), end_us - begin_us):
                raise ProbeError(f"run {label}: pause_us contradicts the phases")
            if rar not in ("0", "1"):
                raise ProbeError(f"run {label}: rest_at_resume={rar}")
            # The guest's own look at the resume instant must agree with the
            # event stream: a paused-phase decision exists exactly when it saw REST.
            paused_dec = bool(rel_dec and rel_dec["phase"] == "paused")
            if paused_dec != (rar == "1"):
                raise ProbeError(f"run {label}: rest_at_resume={rar} contradicts the events")
            for ev in events:
                inside = ev["fed_us"] <= end_us
                if (ev["phase"] == "paused" and not inside) or \
                   (ev["phase"] in ("resumed", "done") and ev["fed_us"] < end_us - 1) or \
                   ev["phase"] not in ("paused", "resumed", "done"):
                    raise ProbeError(f"run {label}: event phase contradicts pause_end: {ev}")
            overlap = _before(rel_due_us, end_us, model.get("overlap"))
            rest_in_pause = paused_dec and rel_dec["fed_us"] <= end_us and rar == "1"
        else:
            overlap = False
            if rar != "na" or begin_us is not None or end_us is not None:
                raise ProbeError(f"run {label}: pause data without a token")
    want_overlap = "na" if overlap is None else str(int(overlap))
    if model.get("overlap") != want_overlap:
        raise ProbeError(f"run {label}: overlap={model.get('overlap')}, events give {want_overlap}")

    timed_out = num(end, "timed_out")
    events_lost = num(end, "events_lost")
    if arm_us is None:
        verdict, reason = "FAIL", "not_armed"
    elif workload_failed:
        verdict, reason = "FAIL", "workload_failed"
    elif kind == "pause" and tokens < 2:
        verdict, reason = "FAIL", "generation_did_not_resume"
    elif faults:
        verdict, reason = "FAIL", "fault"
    elif events_lost:
        verdict, reason = "FAIL", "events_lost"
    elif dropped or timed_out:
        verdict, reason = "FAIL", "incomplete"
    elif num(smp, "fed_fnv") != fnv:
        verdict, reason = "FAIL", "trace_mismatch"
    elif missed_onset:
        verdict, reason = "FAIL", "missed_onset"
    elif false_contract or false_rest:
        verdict, reason = "FAIL", "false_trigger"
    elif missed_release:
        verdict, reason = "FAIL", "missed_release"
    elif lat_clock is None or lat_clock > BUDGET_US:
        verdict, reason = "FAIL", "release_over_budget"
    elif kind == "generate" and not overlap:
        verdict, reason = "NO_OVERLAP", "release_outside_generation"
    elif kind == "generate" and not fed_while_generating:
        verdict, reason = "FAIL", "decision_after_generation"
    elif kind == "pause" and not overlap:
        verdict, reason = "NO_OVERLAP", "release_outside_pause"
    elif kind == "pause" and not rest_in_pause:
        verdict, reason = "FAIL", "no_rest_before_resume"
    else:
        verdict, reason = "PASS", "ok"
    if (end.get("verdict"), end.get("reason")) != (verdict, reason):
        raise ProbeError(f"run {label}: guest says {end.get('verdict')}/{end.get('reason')}, "
                         f"the events give {verdict}/{reason}")

    # Guest clock against the host clock, from the two markers around the run.
    # A kernel log must carry them; the hosted harness reads the host clock itself.
    scale = None
    have_host = bool(host_us) and host_us.get("open") is not None and \
        host_us.get("close") is not None
    if not hosted and not have_host:
        raise ProbeError(f"run {label}: no host time markers, the guest clock cannot be checked")
    if have_host:
        host_window = host_us["close"] - host_us["open"]
        if host_window <= 0 or stop_us <= 0:
            raise ProbeError(f"run {label}: empty timing window")
        scale = stop_us / host_window
        if abs(scale - 1.0) > clock_tolerance:
            raise ProbeError(f"run {label}: guest clock ran at {scale:.2f}x the host clock; "
                             f"its microseconds cannot be trusted")
    nominal = (TOTAL - 1) * 1000000 // FS_HZ
    if fed == TOTAL and not (0.5 * nominal <= span <= 3 * nominal):
        raise ProbeError(f"run {label}: the record took {span} us, nominal {nominal}")

    return {
        "run": label, "kind": kind, "verdict": verdict, "reason": reason,
        "clock": clock, "clock_hz": clock_hz,
        "tick": tick, "tick_hz": tick_hz,
        "irq_off_mode": num(begin, "irq_off_mode"),
        "release_input_due_us": rel_in["due_us"] if rel_in else None,
        "release_input_fed_us": rel_in["fed_us"] if rel_in else None,
        "release_input_late_us": rel_late,
        "decision_n": rel_dec["n"] if rel_dec else None,
        "decision_fed_us": rel_dec["fed_us"] if rel_dec else None,
        "decision_late_us": dec_late,
        "latency_record_us": lat_record, "latency_clock_us": lat_clock,
        "budget_us": BUDGET_US,
        "onset_decision_n": on_dec["n"] if on_dec else None,
        "phase_at_release": rel_in["phase"] if rel_in else None,
        "phase_at_decision": rel_dec["phase"] if rel_dec else None,
        "overlap": overlap, "rest_at_resume": None if rar == "na" else int(rar),
        "missed_release": int(missed_release),
        "false_contract": false_contract, "false_rest": false_rest,
        "samples_fed": fed, "samples_dropped": dropped, "samples_late": late,
        "max_late_us": max_late, "mean_late_us": mean_late,
        "max_gap_us": max_gap, "max_batch": max_batch, "batch_caps": batch_caps,
        "polls_armed": polls_armed, "record_span_us": span, "window_us": stop_us,
        "tokens": tokens, "tokens_asked": num(model, "tokens_asked"),
        "workload_failed": workload_failed, "gen_rc": gen_rc,
        "pause_ms": num(model, "pause_ms"), "pause_over_us": pause_over_us,
        "phases_us": dict(phases),
        "calibration_milli": {k: num(cal, k) for k in cal if k != "run"},
        "guest_clock_vs_host": scale,
        "events": events,
        # Every time stamp of the run. Two real runs never share all of them.
        "timing": json.dumps([sorted(phases.items()),
                              [(e["n"], e["due_us"], e["fed_us"]) for e in events], stop_us]),
    }


def check_session(lines, expect, host=None, clock_tolerance=0.15, hosted=False):
    """Validate the EMGPROBE lines of one command.

    expect: list of (label, verdict, reason, commanded pause in ms). Every run
    must end in exactly that verdict and reason. Returns the run results."""
    session = parse_session(lines)
    if session["refused"]:
        raise ProbeError(f"emgprobe refused to run: {session['refused']}")
    if session["errors"]:
        raise ProbeError(f"emgprobe reported an error: {session['errors']}")
    if session["trace"] is None or session["done"] is None:
        raise ProbeError("no trace or done line (truncated log?)")
    trace = session["trace"]
    for key, want in (("fs_hz", FS_HZ), ("channels", 2), ("samples", TOTAL), ("rest", REST),
                      ("ramp", RAMP), ("hold", HOLD), ("tail", TAIL), ("onset_n", ONSET_N),
                      ("release_n", RELEASE_N), ("fnv", trace_fnv1a())):
        if num(trace, key) != want:
            raise ProbeError(f"the guest record differs from this script: {key}={trace.get(key)}, "
                             f"expected {want}")
    if [b["label"] for b in session["runs"]] != [item[0] for item in expect]:
        raise ProbeError(f"runs {[b['label'] for b in session['runs']]} do not match the "
                         f"expected {[item[0] for item in expect]}")
    results = []
    for block, (label, verdict, reason, pause_ms) in zip(session["runs"], expect):
        host_us = (host or {}).get(label)
        result = check_run(block, host_us, clock_tolerance, hosted)
        if result["kind"] != label or result["pause_ms"] != pause_ms:
            raise ProbeError(f"run {label}: kind={result['kind']} pause_ms={result['pause_ms']}, "
                             f"the command asked for {label} with pause_ms={pause_ms}")
        if (result["verdict"], result["reason"]) != (verdict, reason):
            hint = ""
            if result["reason"] == "release_outside_generation":
                hint = " (generation ended before the release was decided: raise --tokens)"
            raise ProbeError(f"run {label}: {result['verdict']} {result['reason']}, "
                             f"expected {verdict} {reason}{hint}")
        results.append(result)
    done = session["done"]
    counts = {v: sum(r["verdict"] == v for r in results) for v in ("PASS", "FAIL", "NO_OVERLAP")}
    want_result = "PASS" if counts["PASS"] == len(results) else "FAIL"
    if (num(done, "runs"), num(done, "pass"), num(done, "fail"), num(done, "no_overlap"),
            done.get("result")) != (len(results), counts["PASS"], counts["FAIL"],
                                    counts["NO_OVERLAP"], want_result):
        raise ProbeError(f"done line {done} contradicts the runs")
    return results


def check_same_record(results):
    """The decisions in record time depend on the record alone, so every run
    of one boot that fed the whole record must agree on them."""
    full = [r for r in results if r["samples_dropped"] == 0 and r["decision_n"] is not None]
    for key in ("decision_n", "onset_decision_n", "calibration_milli"):
        values = {json.dumps(r[key], sort_keys=True) for r in full}
        if len(values) > 1:
            raise ProbeError(f"{key} differs between runs of the same record: {sorted(values)}")
    # One boot has one clock and one tick source.
    for key in ("clock", "clock_hz", "tick", "tick_hz"):
        if len({r[key] for r in results}) > 1:
            raise ProbeError(f"{key} differs between runs of one log")
    # A copied run is not a second measurement.
    if len({r["timing"] for r in results}) != len(results):
        raise ProbeError("two runs of one log have the same time stamps in every line: "
                         "one run was copied")


# ---------------------------------------------------------------------------
# False-success check: every corrupted copy of a good log must be rejected
# ---------------------------------------------------------------------------

def _edit(lines, match, change, count=1):
    out, hits = [], 0
    for line in lines:
        if hits < count and re.search(match, line):
            hits += 1
            new = change(line)
            if new is not None:
                out.append(new)
        else:
            out.append(line)
    if hits == 0:
        raise RuntimeError(f"self-test mutation found nothing to change: {match}")
    return out


def _set(key, value):
    return lambda line: re.sub(rf"\b{key}=[^ ]+", f"{key}={value}", line)


def _chain(*changes):
    def apply(lines):
        for change in changes:
            lines = change(lines)
        return lines
    return apply


def _move_decision(run, new_n, lag_us=50):
    """Rewrite the release decision of one run to sample new_n and patch the
    due time, the fed time and the latency line so that the log stays
    self-consistent. Only the reference model can catch this one."""
    def apply(lines):
        arm = rel_due = None
        for line in lines:
            m = re.search(rf"phase run={run} name=arm t_us=(\d+)", line)
            if m:
                arm = int(m.group(1))
            m = re.search(rf"event run={run} .*kind=release_input .*due_us=(\d+)", line)
            if m:
                rel_due = int(m.group(1))
        due = arm + new_n * 1000000 // FS_HZ
        fed = due + lag_us
        lines = _edit(lines, rf"event run={run} .*kind=decision .*to=REST",
                      lambda s: _set("fed_us", fed)(_set("due_us", due)(_set("n", new_n)(s))))
        return _edit(lines, rf"latency run={run}", lambda s: _set("latency_clock_us", fed - rel_due)(
            _set("latency_record_us", (new_n - RELEASE_N) * 1000000 // FS_HZ)(
                _set("decision_late_us", lag_us)(_set("decision_fed_us", fed)(
                    _set("decision_n", new_n)(s))))))
    return apply


def _shorten_pause(by_ms=60):
    """Turn the pause run into a self-consistent run with a shorter pause that
    still contains the decision. Only the commanded pause can catch it."""
    def apply(lines):
        begin = next(int(m.group(1)) for m in (re.search(
            r"phase run=pause name=pause_begin t_us=(\d+)", line) for line in lines) if m)
        asked = next(int(m.group(1)) for m in (re.search(
            r"model run=pause .*pause_ms=(\d+)", line) for line in lines) if m)
        new_ms = asked - by_ms
        lines = _edit(lines, r"phase run=pause name=pause_end",
                      _set("t_us", begin + new_ms * 1000 + 40))
        return _edit(lines, r"model run=pause", lambda s: _set("pause_us", new_ms * 1000 + 40)(
            _set("pause_ms", new_ms)(s)))
    return apply


def _delay_decision(run, by_us):
    """Feed the release decision later and keep the latency line consistent."""
    def apply(lines):
        fed = late = clock = None
        for line in lines:
            m = re.search(rf"latency run={run} .*decision_fed_us=(\d+) decision_late_us=(\d+) "
                          rf".*latency_clock_us=(\d+)", line)
            if m:
                fed, late, clock = (int(v) for v in m.groups())
        lines = _edit(lines, rf"event run={run} .*kind=decision .*to=REST",
                      _set("fed_us", fed + by_us))
        return _edit(lines, rf"latency run={run}", lambda s: _set("latency_clock_us", clock + by_us)(
            _set("decision_late_us", late + by_us)(_set("decision_fed_us", fed + by_us)(s))))
    return apply


def _end_generation_early(by_us=5000):
    """Move gen_end to just before the time the release decision was due."""
    def apply(lines):
        due = next(int(m.group(1)) for m in (re.search(
            r"event run=generate .*kind=decision .*to=REST due_us=(\d+)", line)
            for line in lines) if m)
        return _edit(lines, r"phase run=generate name=gen_end", _set("t_us", due - by_us))
    return apply


def mutations():
    """(name, function) pairs. Each turns a valid `emgprobe all` log into one
    that must not pass."""
    dec = r"event run=pause .*kind=decision .*to=REST"
    drop = lambda line: None
    return [
        ("release decision event removed",
         lambda l: _edit(l, dec, drop)),
        ("decision removed and the event count patched",
         _chain(lambda l: _edit(l, dec, drop),
                lambda l: _edit(l, r"end run=pause", _set("events", 3)))),
        ("decision removed, latency set to none, verdict still PASS",
         _chain(lambda l: _edit(l, dec, drop),
                lambda l: _edit(l, r"end run=pause", _set("events", 3)),
                lambda l: _edit(l, r"latency run=pause", lambda s: re.sub(
                    r"(decision_n|decision_fed_us|decision_late_us|latency_record_us|"
                    r"latency_clock_us)=\d+", r"\1=none", s)),
                lambda l: _edit(l, r"model run=pause", _set("phase_at_decision", "none")))),
        ("missing transition replaced by a zero latency",
         _chain(lambda l: _edit(l, dec, drop),
                lambda l: _edit(l, r"end run=pause", _set("events", 3)),
                lambda l: _edit(l, r"latency run=pause", lambda s: _set("latency_clock_us", 0)(
                    _set("latency_record_us", 0)(s))))),
        ("decision moved onto the release sample (zero record latency)",
         _chain(lambda l: _edit(l, dec, _set("n", RELEASE_N)),
                lambda l: _edit(l, r"latency run=pause", lambda s: _set("latency_record_us", 0)(
                    _set("decision_n", RELEASE_N)(s))))),
        ("latency summary lowered without touching the events",
         lambda l: _edit(l, r"latency run=generate", _set("latency_clock_us", 1000))),
        ("log cut off before the end of the pause run",
         lambda l: l[:next(i for i, s in enumerate(l) if "latency run=pause" in s) + 1]),
        ("done line missing",
         lambda l: _edit(l, r" done runs=", drop)),
        ("pause decision retagged as resumed, verdict still PASS",
         lambda l: _edit(l, dec, _set("phase", "resumed"))),
        ("pause ended before the decision, verdict still PASS",
         lambda l: _edit(l, r"phase run=pause name=pause_end", _set("t_us", 1))),
        ("rest_at_resume flipped to 0, verdict still PASS",
         lambda l: _edit(l, r"model run=pause", _set("rest_at_resume", 0))),
        ("release input retagged outside the pause",
         lambda l: _edit(l, r"event run=pause .*kind=release_input", _set("phase", "resumed"))),
        ("fed checksum changed",
         lambda l: _edit(l, r"samples run=baseline", _set("fed_fnv", 12345))),
        ("record checksum changed in the trace line",
         lambda l: _edit(l, r" trace fs_hz=", _set("fnv", 12345))),
        ("one sample dropped, verdict still PASS",
         lambda l: _edit(l, r"samples run=generate",
                         lambda s: _set("dropped", 1)(_set("fed", TOTAL - 1)(s)))),
        ("event sequence number duplicated",
         lambda l: _edit(l, r"event run=baseline seq=1 ", _set("seq", 0))),
        ("event fed before it was due",
         lambda l: _edit(l, r"event run=baseline .*kind=release_input", _set("fed_us", 1))),
        ("whole generate run removed",
         lambda l: [s for s in l if "run=generate" not in s]),
        ("FAIL rewritten as PASS in a failed run",
         _chain(lambda l: _edit(l, dec, drop),
                lambda l: _edit(l, r"end run=pause", lambda s: _set("events", 3)(
                    _set("missed_release", 0)(s))))),
        ("baseline with a token request",
         lambda l: _edit(l, r"model run=baseline ", _set("tokens_asked", 7))),
        ("line damaged in transit",
         lambda l: _edit(l, r"latency run=baseline", lambda s: s[:len(s) // 2])),
        ("false activation at rest, counters left at 0",
         lambda l: _edit(l, r"event run=baseline seq=0 ", lambda s: _set("kind", "decision")(
             _set("to", "CONTRACT")(_set("from", "REST")(_set("n", 10)(s)))))),
        ("release decision before the release input (false REST), verdict still PASS",
         lambda l: _edit(l, r"event run=baseline .*kind=decision .*to=REST",
                         _set("n", RELEASE_N - 5))),
        ("generate run: decision retagged after the end of generation",
         lambda l: _edit(l, r"event run=generate .*kind=decision .*to=REST",
                         _set("phase", "done"))),
        ("generate run: generation ended before the decision, verdict still PASS",
         _end_generation_early()),
        ("pause_begin moved away from the first token",
         lambda l: _edit(l, r"phase run=pause name=pause_begin", _set("t_us", 2200000))),
        ("record armed long after the first token",
         lambda l: _edit(l, r"phase run=pause name=first_token", _set("t_us", 900000))),
        ("model produced one token only, verdict still PASS",
         lambda l: _edit(l, r"model run=pause", _set("tokens", 1))),
        ("failed return code of the model run, flag left at 0",
         lambda l: _edit(l, r"model run=pause", _set("gen_rc", "-1"))),
        ("workload failed, verdict still PASS",
         lambda l: _edit(l, r"model run=generate", _set("workload_failed", 1))),
        ("self-consistent log with the decision on the sample after the release",
         _move_decision("pause", RELEASE_N + 1)),
        ("self-consistent log with the decision 12 samples early",
         _move_decision("generate", RELEASE_N + 50)),
        ("self-consistent log with a shorter pause than the command asked for",
         _shorten_pause()),
        ("self-consistent log with the decision fed 200 ms late, verdict still PASS",
         _delay_decision("baseline", 200000)),
        ("worst lateness understated in the samples line",
         lambda l: _edit(l, r"samples run=generate", _set("max_late_us", 0))),
        ("a time printed as none although samples were fed",
         lambda l: _edit(l, r"samples run=pause", _set("record_span_us", "none"))),
        ("clock source differs between runs of one log",
         lambda l: _edit(l, r"begin run=generate", _set("clock_hz", 99999999))),
        ("close mark moved away from the stop time",
         lambda l: _edit(l, r"mark run=pause name=close", _set("clock_us", 5000000))),
        ("sample counters understated: no late sample, one poll",
         lambda l: _edit(l, r"samples run=pause", lambda s: _set("late", 0)(
             _set("polls_fed", 1)(_set("max_batch", 1)(s))))),
        ("late count below what the poll count proves",
         lambda l: _edit(l, r"samples run=generate", lambda s: _set("late", 0)(
             _set("polls_fed", 700)(_set("max_batch", 2)(s))))),
        ("a negative time in the samples line",
         lambda l: _edit(l, r"samples run=baseline", _set("mean_late_us", "-5"))),
        ("tick source renamed",
         lambda l: _edit(l, r"begin run=baseline", _set("tick", "other"))),
        ("done line claims PASS for fewer runs",
         lambda l: _edit(l, r" done runs=", lambda s: _set("runs", 2)(_set("pass", 2)(s)))),
    ]


def control_mutations():
    """Damage that a negative control must not hide behind its expected verdict."""
    return [
        ("control: the generator never resumed",
         lambda l: _edit(l, r"model run=pause", _set("tokens", 1))),
        ("control: the release decision fed 200 ms late, self-consistent",
         _delay_decision("pause", 200000)),
        ("control: release decision removed, counters patched",
         _chain(lambda l: _edit(l, r"event run=pause .*kind=decision .*to=REST", lambda s: None),
                lambda l: _edit(l, r"end run=pause", _set("events", 3)))),
        ("control: one sample dropped",
         lambda l: _edit(l, r"samples run=pause",
                         lambda s: _set("dropped", 1)(_set("fed", TOTAL - 1)(s)))),
    ]


def control_self_test(lines, expect, host=None):
    """A damaged negative control must be rejected, not accepted as "expected"."""
    check_session(lines, expect, host)
    rejected = 0
    for name, mutate in control_mutations():
        bad = mutate(list(lines))
        if bad == list(lines):
            raise RuntimeError(f"self-test mutation changed nothing: {name}")
        try:
            check_session(bad, expect, host)
        except ProbeError:
            rejected += 1
        else:
            raise ProbeError(f"false success: a damaged negative control was accepted ({name})")
    return rejected


def self_test(lines, expect, host=None, hosted=False):
    """Return the number of corrupted logs rejected; raise if any is accepted
    or if the unmodified log is not accepted."""
    results = check_session(lines, expect, host, hosted=hosted)
    check_same_record(results)
    cases = [(name, mutate(list(lines)), host) for name, mutate in mutations()]
    if not hosted:
        cases.append(("host time markers removed", list(lines), {}))
    rejected = 0
    for name, bad, bad_host in cases:
        if bad == list(lines) and bad_host is host:
            raise RuntimeError(f"self-test mutation changed nothing: {name}")
        try:
            check_same_record(check_session(bad, expect, bad_host, hosted=hosted))
        except ProbeError:
            rejected += 1
        else:
            raise ProbeError(f"false success: a corrupted log was accepted ({name})")
    return rejected


# ---------------------------------------------------------------------------
# Export for a run on Linux
# ---------------------------------------------------------------------------

def export(directory, observed=None):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    with open(directory / "emg_release_trace.csv", "w", encoding="ascii") as out:
        out.write("n,due_us,ch0,ch1\n")
        for n in range(TOTAL):
            out.write(f"{n},{n * 1000000 // FS_HZ},{stream_sample('record', n, 0)},"
                      f"{stream_sample('record', n, 1)}\n")
    ref = reference()
    data = {
        "format": FORMAT,
        "note": "Synthetic record and reference events. Simulation input, not a recording "
                "of a person. input_events and reference_decisions are in record time: "
                "sample index / fs.",
        "fs_hz": FS_HZ, "channels": 2, "samples": TOTAL,
        "segments": {"rest": REST, "ramp": RAMP, "hold": HOLD, "tail": TAIL},
        "trace_fnv1a32": trace_fnv1a(),
        "trace_file": "emg_release_trace.csv",
        "release_budget_us": BUDGET_US,
        "input_events": [
            {"kind": "onset_input", "n": ONSET_N, "t_us": ONSET_N * 1000000 // FS_HZ},
            {"kind": "release_input", "n": RELEASE_N, "t_us": RELEASE_N * 1000000 // FS_HZ},
        ],
        "reference_decisions": {
            "source": "host double-precision model of kernel/core/emg/dsp.c and classify.c",
            "onset": {"from": "REST", "to": "CONTRACT", "n": ref["onset_decision_n"]},
            "release": {"from": "CONTRACT", "to": "REST", "n": ref["release_decision_n"]},
            "tolerance_samples": DECISION_TOLERANCE,
            "calibration_milli": {"baseline": ref["baseline_milli"], "mvc": ref["mvc_milli"]},
        },
        "observed_runs_note": "Runs of the session that wrote this file, for information. "
                              "latency_clock_us is time on the clock named in each entry, "
                              "not record time. Entries with negative_control=true are runs "
                              "that must not pass.",
        "observed_runs": observed or [],
    }
    with open(directory / "emg_release_reference.json", "w", encoding="ascii") as out:
        json.dump(data, out, indent=2)
        out.write("\n")
    return directory


# ---------------------------------------------------------------------------
# QEMU
# ---------------------------------------------------------------------------

KEEP = ("EMGPROBE:", "EMGTEST:", "EMG:", "PROBE:", "MOTOR:", "JITTER:")
ANSI = re.compile(r"\x1b\[[0-9;]*m")


class Guest:
    def __init__(self, cmd):
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        self.start = time.monotonic()
        self.pending = bytearray()

    def read_prompt(self, timeout):
        """Read to the next shell prompt. Returns [(host_us, line)]."""
        deadline = time.monotonic() + timeout
        lines, total = [], 0
        while True:
            if b"embodios>" in self.pending:
                self.pending.clear()
                return lines
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.proc.stdout], [], [], left)[0]:
                tail = "\n".join(text for _, text in lines[-6:])
                raise ProbeError(f"no shell prompt within {timeout}s (stalled guest?):\n{tail}")
            chunk = os.read(self.proc.stdout.fileno(), 8192)
            stamp = int((time.monotonic() - self.start) * 1000000)
            if not chunk:
                raise ProbeError("QEMU closed the serial port")
            total += len(chunk)
            if total > 8 * 1024 * 1024:
                raise ProbeError("serial output exceeded 8 MiB without a prompt")
            self.pending.extend(chunk)
            while b"\n" in self.pending:
                raw, _, rest = bytes(self.pending).partition(b"\n")
                self.pending = bytearray(rest)
                text = ANSI.sub("", raw.decode(errors="replace")).replace("\r", "")
                lines.append((stamp, text))

    def command(self, text, timeout):
        self.proc.stdin.write((text + "\r").encode())
        self.proc.stdin.flush()
        return self.read_prompt(timeout)

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


def emit(command, stamped):
    """Print one command the way docs/*.txt store it; return its kept lines."""
    print(f"> {command}", flush=True)
    kept = []
    for host_us, line in stamped:
        if line.startswith(KEEP):
            print(line, flush=True)
            kept.append(line)
            m = re.match(r"EMGPROBE: v=\d+ mark run=(\w+) name=(open|close)", line)
            if m:
                extra = f"HOST: mark run={m.group(1)} name={m.group(2)} host_us={host_us}"
                print(extra, flush=True)
                kept.append(extra)
    return kept


def split_host(kept):
    """Separate EMGPROBE lines from the HOST marker lines."""
    lines, host = [], {}
    for line in kept:
        if line.startswith("EMGPROBE:"):
            lines.append(line)
        elif line.startswith("HOST:"):
            m = re.fullmatch(r"HOST: mark run=(\w+) name=(open|close) host_us=(\d+)", line)
            if not m or m.group(2) in host.get(m.group(1), {}):
                raise ProbeError(f"malformed or repeated line: {line!r}")
            host.setdefault(m.group(1), {})[m.group(2)] = int(m.group(3))
    return lines, host


def pause_outcome(pause_ms):
    """The one verdict and reason a pause of this length must end in."""
    release_ms = LEAD_MS + RELEASE_N                    # release due, from the pause start
    decision_ms = release_ms + reference()["release_decision_n"] - RELEASE_N
    if pause_ms >= MIN_PAUSE_MS:
        return "PASS", "ok"
    if pause_ms <= release_ms - 20:
        return "NO_OVERLAP", "release_outside_pause"
    if release_ms + 10 <= pause_ms <= decision_ms - 10:
        return "FAIL", "no_rest_before_resume"
    raise ProbeError(f"a {pause_ms} ms pause ends too close to the release or its decision; "
                     f"this script has no fixed expectation for it")


def expectation(command):
    """Expected runs for an emgprobe command: (label, verdict, reason, pause_ms)."""
    words = command.split()
    if words[:2] == ["emgprobe", "all"]:
        pause_ms = int(words[3]) if len(words) > 3 else DEFAULT_PAUSE_MS
        return [("baseline", "PASS", "ok", 0), ("generate", "PASS", "ok", 0),
                ("pause", *pause_outcome(pause_ms), pause_ms)]
    if words[:2] == ["emgprobe", "pause"]:
        pause_ms = int(words[2]) if len(words) > 2 else DEFAULT_PAUSE_MS
        return [("pause", *pause_outcome(pause_ms), pause_ms)]
    raise ProbeError(f"no expectation for: {command}")


def build_plan(tokens, pause_ms, repeat, controls, legacy, hosted):
    """The commands a log must contain, in order. tokens=None matches any count."""
    all_cmd = f"emgprobe all {tokens if tokens else '*'} {pause_ms}"
    if hosted:
        return ["emgprobe trace", all_cmd]
    plan = []
    if legacy:
        plan += ["emgtest synthetic", "emg"]
    plan += ["emgprobe trace"]
    plan += [all_cmd] * max(1, repeat)
    if controls:
        plan += [f"emgprobe pause {CONTROL_DECISION_AFTER_RESUME_MS}",
                 f"emgprobe pause {CONTROL_RELEASE_AFTER_RESUME_MS}"]
    if legacy:
        plan += ["emg", "emgtest synthetic", "motor probe"]
    return plan


def check_plan(transcript, plan):
    """Every planned section must be present, in order, and nothing else."""
    got = [command for command, _ in transcript]
    ok = len(got) == len(plan) and all(
        re.fullmatch(re.escape(want).replace(r"\*", r"\d+"), have)
        for want, have in zip(plan, got))
    if not ok:
        raise ProbeError(f"the log holds the sections {got}; the plan is {plan} "
                         f"(a cut-off or edited log, or different options)")


def evaluate(transcript, plan, clock_tolerance=0.15, hosted=False):
    """transcript: [(command, kept lines)]. Returns (results, notes)."""
    check_plan(transcript, plan)
    results, notes = [], []
    emg_dumps, emgtests, main_logs, control_logs = [], [], [], []
    last_host = -1
    for command, kept in transcript:
        if command == "emg":
            emg_dumps.append([line for line in kept if line.startswith("EMG:")])
        elif command == "emgtest synthetic":
            if "EMGTEST: PASS" not in kept or "EMGTEST: FAIL" in kept:
                raise ProbeError("emgtest synthetic did not pass")
            emgtests.append([line for line in kept if line.startswith("EMGTEST: t=")])
        elif command == "emgprobe trace":
            lines, _ = split_host(kept)
            if len(lines) != 1 or parse_line(lines[0])[0] != "trace" or \
               num(parse_line(lines[0])[1], "fnv") != trace_fnv1a():
                raise ProbeError("emgprobe trace: the guest record differs from this script")
        elif command.startswith("emgprobe"):
            lines, host = split_host(kept)
            expect = expectation(command)
            runs = check_session(lines, expect, host, clock_tolerance, hosted)
            if command.split()[1] == "all":
                if runs[1]["tokens_asked"] != int(command.split()[2]):
                    raise ProbeError("generate token budget contradicts the command")
            if not hosted and any(r["kind"] == "pause" and r["tokens_asked"] != 3 for r in runs):
                raise ProbeError("unexpected kernel pause token budget")
            for label, *_ in expect:        # host time only moves forward through a log
                for name in ("open", "close"):
                    stamp = host.get(label, {}).get(name)
                    if stamp is not None:
                        if stamp < last_host:   # one read can stamp two lines alike
                            raise ProbeError("host time markers are out of order")
                        last_host = stamp
            for run in runs:
                run["command"] = command
                run["negative_control"] = run["verdict"] != "PASS"
            results.extend(runs)
            if command.split()[1] == "all":
                main_logs.append((lines, expect, host))
            else:
                control_logs.append((lines, expect, host))
        elif command == "motor probe":
            from control_probe import check_probe
            check_probe("\n".join(kept))
    check_same_record(results)
    rejected = sum(self_test(*log, hosted=hosted) for log in main_logs)
    rejected += sum(control_self_test(*log) for log in control_logs)
    for run in results:
        if run["pause_over_us"] is not None and run["pause_over_us"] > 2000:
            notes.append(f"NOTE: run {run['run']} ({run['command']}): the pause lasted "
                         f"{run['pause_over_us']} us longer than asked")
    notes.append(f"SELFTEST: {rejected} corrupted copies of the log rejected, 0 accepted")
    if "emg" in plan:
        if len(emg_dumps) != 2 or emg_dumps[0] != emg_dumps[1] or not emg_dumps[0]:
            raise ProbeError("the `emg` state dump changed across emgprobe")
        notes.append("STATE: `emg` dump identical before and after emgprobe")
        if len(emgtests) != 2 or emgtests[0] != emgtests[1] or len(emgtests[0]) != 2:
            raise ProbeError("emgtest synthetic changed its transitions after emgprobe")
        notes.append("LEGACY: emgtest synthetic transitions identical before and after")
    if hosted:
        notes.append("CLOCK: hosted harness log; its clock is the host clock, there is no "
                     "second clock to compare with")
    return results, notes


def ms(value):
    return "none" if value is None else f"{value / 1000:.2f}"


def print_table(results):
    print("RESULT: run          verdict    reason                 latency_record_ms "
          "latency_clock_ms release_in_late_ms late/1400 dropped max_late_ms missed_release "
          "false phase@release phase@decision rest@resume irq_off clock_vs_host")
    for r in results:
        label = r["run"] + ("*" if r["negative_control"] else "")
        scale = "n/a" if r["guest_clock_vs_host"] is None else f"{r['guest_clock_vs_host']:.3f}"
        resume = "n/a" if r["rest_at_resume"] is None else ("yes" if r["rest_at_resume"] else "no")
        print(f"RESULT: {label:<12} {r['verdict']:<10} {r['reason']:<22} "
              f"{ms(r['latency_record_us']):>17} "
              f"{ms(r['latency_clock_us']):>16} {ms(r['release_input_late_us']):>18} "
              f"{r['samples_late']:>9} {r['samples_dropped']:>7} {ms(r['max_late_us']):>11} "
              f"{r['missed_release']:>14} {r['false_contract'] + r['false_rest']:>5} "
              f"{str(r['phase_at_release']):>13} {str(r['phase_at_decision']):>14} "
              f"{resume:>11} {r['irq_off_mode']:>7} {scale:>13}")
    if any(r["negative_control"] for r in results):
        print("RESULT: * negative control: a pause too short to contain the decision. "
              "It must end in exactly the verdict and reason shown.")
    print(f"RESULT: latency_clock_ms is counted from the time the release sample was due. "
          f"Budget {BUDGET_US // 1000} ms.")
    print(f"RESULT: {len(results)} runs listed one by one. The sample is small: "
          "no percentile is reported.")


def read_transcript(path):
    """Returns ([(command, kept lines)], header lines before the first command)."""
    transcript, command, kept, header = [], None, [], []
    for raw in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        line = ANSI.sub("", raw).replace("\r", "")
        if line.startswith("EMGPROBE-RUNNER: FAIL"):
            raise ProbeError(f"{path} is the output of a failed run: {line}")
        if line.startswith("> "):
            if command is not None:
                transcript.append((command, kept))
            command, kept = line[2:].strip(), []
        elif command is not None and line.startswith(KEEP + ("HOST:",)):
            kept.append(line)
        elif command is None and line.startswith("HARNESS:"):
            header.append(line)
    if command is not None:
        transcript.append((command, kept))
    if not transcript:
        raise ProbeError(f"{path}: no '> command' sections")
    return transcript, header


def check_harness_header(header, results):
    """A hosted log must start with the harness's own description of the run."""
    fields = {}
    for line in header:
        fields.update(dict(part.split("=", 1) for part in line.split()[1:] if "=" in part))
    missing = [key for key in ("os", "release", "machine", "preempt_rt", "poll", "policy",
                               "workload") if key not in fields]
    if missing:
        raise ProbeError(f"not a harness log: the HARNESS header lacks {missing}")
    if any(r["tick"] != fields["poll"] for r in results):
        raise ProbeError("the HARNESS header and the runs name different poll sources")
    if fields["workload"] not in ("cmd", "spin"):
        raise ProbeError("unknown hosted workload")
    for r in results:       # a command must return 0; the burner returns its token count
        want = 0 if fields["workload"] == "cmd" or r["kind"] == "baseline" else r["tokens"]
        if not r["workload_failed"] and r["gen_rc"] != want:
            raise ProbeError(f"run {r['run']}: gen_rc={r['gen_rc']} with workload_failed=0 "
                             f"in a {fields['workload']} run")
    return fields


def file_sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--pi3", action="store_true", help="use the raspi3b machine")
    parser.add_argument("--timeout", type=int, default=600, help="host seconds per command")
    parser.add_argument("--tokens", type=int, default=0,
                        help="tokens in the generate run (default 4 on x86-64, 8 on raspi3b; "
                             "with --from-log: the count the log must show, default any)")
    parser.add_argument("--pause-ms", type=int, default=DEFAULT_PAUSE_MS,
                        help="pause window in guest ms")
    parser.add_argument("--repeat", type=int, default=1, help="repeat `emgprobe all` N times")
    parser.add_argument("--no-controls", action="store_true",
                        help="skip the two negative-control pause runs")
    parser.add_argument("--no-legacy", action="store_true",
                        help="skip the emgtest / emg / motor probe regression checks")
    parser.add_argument("--clock-tolerance", type=float, default=0.15,
                        help="allowed guest/host clock ratio error (default 0.15)")
    parser.add_argument("--from-log", metavar="FILE",
                        help="re-check a saved output of this script instead of booting QEMU. "
                             "Give the same options as for the run that wrote it")
    parser.add_argument("--hosted", action="store_true",
                        help="with --from-log: the file is a tools/linux-release-replay log")
    parser.add_argument("--export", metavar="DIR",
                        help="after a passing run, write the input record and reference events")
    parser.add_argument("--export-only", metavar="DIR",
                        help="write the input record and reference events and stop; "
                             "nothing is run")
    parser.add_argument("--json", metavar="FILE", help="write the results as JSON")
    args = parser.parse_args()
    if args.timeout <= 0 or args.repeat <= 0 or not 0 <= args.clock_tolerance < 1:
        parser.error("timeout and repeat must be positive, clock tolerance must be in [0,1)")
    if args.tokens and not 2 <= args.tokens <= (4096 if args.hosted else 64):
        parser.error("requested token count is outside the target's supported range")
    if args.pause_ms > 20000:
        parser.error("the largest supported pause is 20000 ms")
    if args.pause_ms < MIN_PAUSE_MS:
        parser.error(f"--pause-ms: the main run is checked with a pause of {MIN_PAUSE_MS} ms or "
                     f"more (release due at {LEAD_MS + RELEASE_N} ms, {BUDGET_US // 1000} ms "
                     f"budget, 100 ms margin). Shorter pauses are run as negative controls only")
    if args.hosted and not args.from_log:
        parser.error("--hosted needs --from-log")

    if args.export_only:
        export(args.export_only)
        print(f"EXPORT: wrote {args.export_only}/emg_release_trace.csv and "
              f"emg_release_reference.json. Nothing was run.")
        return

    meta = {"script": "emg_release_probe.py", "format": FORMAT, "trace_fnv1a32": trace_fnv1a(),
            "reference": reference()}
    if args.from_log:
        plan = build_plan(args.tokens or None, args.pause_ms, args.repeat,
                          not args.no_controls, not args.no_legacy, args.hosted)
        transcript, header = read_transcript(args.from_log)
        for line in header:
            print(line)
        meta["source"] = str(args.from_log)
        for command, kept in transcript:
            print(f"> {command}")
            for line in kept:
                print(line)
    else:
        if args.pi3:
            cmd = ["qemu-system-aarch64", "-M", "raspi3b", "-m", "1G"]
            image = ROOT / "kernel/kernel8.img"
        else:
            cmd = ["qemu-system-x86_64", "-m", "1024M"]
            image = ROOT / "kernel/embodios.elf"
        if not image.is_file():
            parser.error(f"build {image} first")
        tokens = args.tokens or (8 if args.pi3 else 4)
        version = subprocess.run([cmd[0], "--version"], capture_output=True, text=True,
                                 check=False).stdout.splitlines()
        meta.update(target="raspi3b" if args.pi3 else "x86-64", image=str(image.name),
                    image_sha256=file_sha256(image), qemu=version[0] if version else "unknown")
        cmd += ["-kernel", str(image), "-display", "none", "-serial", "stdio",
                "-monitor", "none", "-nic", "none", "-no-reboot"]
        plan = build_plan(tokens, args.pause_ms, args.repeat, not args.no_controls,
                          not args.no_legacy, False)

        def stop(signum, _frame):       # so that `finally` ends QEMU on kill/hangup too
            raise ProbeError(f"stopped by signal {signum}")
        for sig in (signal.SIGTERM, signal.SIGHUP):
            signal.signal(sig, stop)
        guest = Guest(cmd)
        transcript = []
        try:
            guest.read_prompt(args.timeout)
            for command in plan:
                transcript.append((command, emit(command, guest.command(command, args.timeout))))
        finally:
            guest.close()

    results, notes = evaluate(transcript, plan, args.clock_tolerance, args.hosted)
    if args.hosted:
        harness = check_harness_header(header, results)
        meta["harness"] = harness
        notes.append(f"HARNESS: os={harness['os']} release={harness['release']} "
                     f"machine={harness['machine']} preempt_rt={harness['preempt_rt']} "
                     f"policy={harness['policy']} workload={harness['workload']}")
    for note in notes:
        print(note)
    print_table(results)
    if args.json:
        with open(args.json, "w", encoding="ascii") as out:
            json.dump({"meta": meta, "plan": plan, "runs": results, "notes": notes}, out,
                      indent=2)
            out.write("\n")
    if args.export:
        observed = [{k: r[k] for k in ("run", "command", "negative_control", "verdict", "reason",
                                       "decision_n", "onset_decision_n", "latency_record_us",
                                       "latency_clock_us", "clock", "tick")} for r in results]
        export(args.export, observed)
        print(f"EXPORT: wrote {args.export}/emg_release_trace.csv and emg_release_reference.json")
    print("EMGPROBE-RUNNER: PASS")


if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        main()
    except (OSError, ProbeError, RuntimeError) as error:
        sys.exit(f"EMGPROBE-RUNNER: FAIL: {error}")
