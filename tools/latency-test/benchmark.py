#!/usr/bin/env python3
"""Report matched host timings from a manifest of melonDS latency traces."""

import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass
import json
from math import isfinite
from pathlib import Path
import runpy
from statistics import median
import sys


TRACE = runpy.run_path(str(Path(__file__).resolve().parents[1] / "latency-trace.py"))
PRESENT = "vk.presented"
OUTCOMES = TRACE["VULKAN_OUTCOMES"]
GPU_TIMES = TRACE["VULKAN_GPU_TIMES"]
VULKAN_SPANS = TRACE["VULKAN_SPANS"]
RENDERER_SPANS = (
    ("Vulkan 2D submit → rows available", "vk.2d.submit", "vk.2d.complete"),
    ("Vulkan 2D host wait", "vk.2d.wait.begin", "vk.2d.wait.end"),
    ("Vulkan 3D host wait", "vk3d.wait.begin", "vk3d.wait.end"),
)
RENDERER_ACTIVITY = ("vk.2d.submit", "vk.2d.complete", "vk.2d.capture.hit", "vk.2d.capture.miss",
                     "vk3d.submitted", "vk3d.reused", "vk3d.failed", "vk.2d.fallback")
# The frame was deliberately not displayed, so it has no window outcomes.
DUPLICATE_SKIPS = ("vk.duplicate.skipped", "vk.duplicate.deferred")
RENDERERS = {"software", "vulkan_2d", "vulkan_3d", "opengl", "opengl_compute"}
RENDERER_MARKERS = {f"video.renderer.{renderer}": renderer for renderer in RENDERERS}
NS_PER_SECOND = 1_000_000_000


@dataclass
class Run:
    key: str
    spec: dict
    settings: dict
    windows: tuple
    records: list
    guest: list
    dropped: object
    malformed: int
    duplicate: int
    orphaned: int


def events_named(records, name):
    return [event for event in records if event[2] == name]


def load_run(root, key, spec):
    path = root / spec["trace"]
    instances, malformed, duplicate = TRACE["read_events"](path)
    candidates = [instance for instance, records in instances.items()
                  if instance >= 0 and events_named(records, "guest.frame.begin")]
    instance = spec.get("instance", candidates[0] if len(candidates) == 1 else None)
    if instance not in candidates:
        raise ValueError(f"{key}: specify a guest instance from {candidates}")

    windows = tuple(spec["windows"])
    if not windows or len(set(windows)) != len(windows) or any(type(window) is not int or window < 0 for window in windows):
        raise ValueError(f"{key}: windows must list distinct nonnegative Vulkan window IDs in the desired order")
    settings = dict(spec["settings"], windows=len(windows))
    rate = settings["target_hz"]
    if type(rate) not in (float, int) or not isfinite(rate) or not 0 < rate <= 1000:
        raise ValueError(f"{key}: target_hz must be a positive numeric frame rate")
    records = sorted(instances[instance], key=lambda event: event[0])
    grouped = defaultdict(list)
    for record in records:
        if record[1]:
            grouped[record[1]].append(record)
    orphaned = sum(bool(events_named(group, "guest.frame.end")) and not events_named(group, "guest.frame.begin")
                   for group in grouped.values())
    guest = [group for group in grouped.values() if events_named(group, "guest.frame.begin")]
    guest.sort(key=lambda group: events_named(group, "guest.frame.begin")[0][0])
    dropped = events_named(instances.get(-1, {}), "trace.dropped")
    dropped_count = dropped[0][3] if len(dropped) == 1 else None
    return Run(key, spec, settings, windows, records, guest, dropped_count, malformed, duplicate, orphaned)


def span(records, begin, end, match=False):
    ends = (end,) if isinstance(end, str) else end
    return TRACE["pair"](records, begin, ends, match)


def audio(run, low, high):
    markers = events_named(run.records, "audio.underrun")
    available = run.spec.get("audio_counters", bool(markers))
    if not available:
        return "underrun counters unavailable"
    counts = [value for timestamp, _, _, value in markers if low <= timestamp < high]
    return f"{len(counts)} underruns / {sum(counts)} missing input samples"


def startup(run, skip):
    first_guest = events_named(run.guest[0], "guest.frame.begin")[0][0]
    startup_records = [event for event in run.records if event[0] < first_guest]
    frame_zero_presents = sum(event[1] == 0 and event[2] == PRESENT for event in startup_records)
    guest_presents = [event[0] for event in events_named(run.records, PRESENT) if event[1] and event[0] >= first_guest]
    shaders, unmatched = span(startup_records, "video.shader_compile.begin", "video.shader_compile.end")
    first_measured = events_named(run.guest[skip], "guest.frame.begin")[0][0]
    warming = [event for event in run.records if first_guest <= event[0] < first_measured]
    warm_shaders, warm_unpaired = span(warming, "video.shader_compile.begin", "video.shader_compile.end")
    first_present = min(guest_presents) if guest_presents else None
    return (f"cache {run.settings.get('cache', 'unspecified')}; trace start → first guest {ms(first_guest)} ms; "
            f"first queued guest presentation {ms(first_present)} ms; frame 0 presents before guest {frame_zero_presents}; "
            f"shader time before guest {ms(sum(shaders))} ms ({len(shaders)} spans, {unmatched} unpaired) and "
            f"during warmup {ms(sum(warm_shaders))} ms ({len(warm_shaders)} spans, {warm_unpaired} unpaired); "
            f"pre-guest audio {audio(run, 0, first_guest)}.")


def ms(value):
    return "—" if value is None else f"{(round(value / 1_000_000, 3) or 0.0):.3f}"


def collect(run, skip, length):
    metrics = defaultdict(dict)
    unmatched = Counter()
    counts = Counter()
    outcomes = {window: Counter() for window in run.windows}
    timings = {window: Counter() for window in run.windows}
    active_renderers = set()
    low = high = previous_start = None
    previous_lines = None
    window_names = {window: f"window {index}" for index, window in enumerate(run.windows, start=1)}
    tagged = any(event[2] in TRACE["VULKAN_WINDOW_SCHEMA"]
                 or (event[2] in TRACE["VULKAN_TIMING_EVENTS"] and event[3] != 0) for event in run.records)
    seen_pairs = set()

    def store(label, ordinal, values, missing=0):
        if values:
            metrics[label][ordinal] = values
        if missing:
            unmatched[label] += missing

    for ordinal, records in enumerate(run.guest[skip:skip + length], skip + 1):
        starts = events_named(records, "guest.frame.begin")
        ends = events_named(records, "guest.frame.end")
        host_ends = events_named(records, "frame.end")
        if (len(starts) != 1 or len(ends) != 1 or len(host_ends) != 1
                or not starts[0][0] <= ends[0][0] <= host_ends[0][0] or ends[0][3] <= 0):
            counts["incomplete guest frames"] += 1
            previous_start = None
            continue
        guest_start = starts[0][0]
        host_end = host_ends[0][0]
        if low is None:
            low = guest_start
        high = host_end + 1
        counts["complete guest frames"] += 1
        if previous_start is not None:
            cadence = guest_start - previous_start
            ideal = previous_lines * NS_PER_SECOND / (263 * run.settings["target_hz"])
            store("Guest start interval", ordinal, [cadence])
            store("Absolute guest interval error", ordinal, [abs(cadence - ideal)])
        previous_start, previous_lines = guest_start, ends[0][3]

        for label, begin, end, match in TRACE["SPANS"]:
            store(label, ordinal, *span(records, begin, end, match))
        for label, marker in TRACE["MEASURED_VALUES"]:
            store(label, ordinal, [event[3] for event in events_named(records, marker)])
        for label, begin, end in RENDERER_SPANS:
            store(label, ordinal, *span(records, begin, end))
        store("Legacy limiter wait", ordinal, *span(records, "limiter.sleep.begin", "limiter.sleep.end"))
        store("Admission check", ordinal, *span(records, "vk.admission.begin", "vk.admission.end"))
        store("All-window batch CPU span", ordinal, *span(records, "vk.batch.begin", "vk.batch.end", True))

        frame_outcomes = defaultdict(Counter)
        for _, _, event, value in records:
            if event in OUTCOMES:
                frame_outcomes[value][event] += 1
                if value in outcomes:
                    outcomes[value][event] += 1
                else:
                    counts["unexpected window outcomes"] += 1
            elif event in ("vk.early.presented", "vk.early.retry", "vk.early.disabled", "video.renderer.vulkan_fallback"):
                counts[event] += 1
            elif event in RENDERER_ACTIVITY or event in DUPLICATE_SKIPS:
                counts[event] += 1

        pairs = {event[3] for event in events_named(records, "vk.frame")}
        deliberate = not frame_outcomes and any(event[2] in DUPLICATE_SKIPS for event in records)
        for window in run.windows:
            window_label = window_names[window]
            counts["missing window outcomes"] += not frame_outcomes[window] and not deliberate
            counts["duplicate window presents"] += max(0, frame_outcomes[window][PRESENT] - 1)
            counts["extra window outcomes"] += max(0, sum(frame_outcomes[window].values()) - 1)
            if frame_outcomes[window][PRESENT] and len(pairs) == 1:
                pair = (window, next(iter(pairs)))
                counts["repeated software pairs"] += pair in seen_pairs
                seen_pairs.add(pair)
            window_records = [event for event in records if event[3] == window]
            if tagged or len(run.windows) == 1:
                for label, begin, end in VULKAN_SPANS:
                    store(f"{label} CPU • {window_label}", ordinal, *span(window_records, begin, end, True))
            gpu = [value for _, _, event, value in records if GPU_TIMES.get(event) == window]
            store(f"Vulkan GPU commands • {window_label}", ordinal, gpu)
            sources = events_named(window_records, "vk_gpu_source")
            timings[window]["GPU source frames"] += bool(sources)
            timings[window]["GPU sampled frames"] += bool(gpu)
            submits = events_named(window_records, "vk_submit_end")
            timings[window]["submits without GPU query result"] += max(0, len(submits) - len(gpu))
            timings[window]["GPU query duplicates"] += max(0, len(gpu) - max(1, len(submits)))

        serial, missing_serial = span(records, "vk_present_begin", "vk_present_end", tagged)
        batch, missing_batch = span(records, "vk_present_batch_begin", "vk_present_batch_end", True)
        store("Batched Vulkan present CPU call", ordinal, batch, missing_batch)
        present_end = events_named(records, "vk_present_end") + events_named(records, "vk_present_batch_end")
        expected_windows = {window: Counter({PRESENT: 1}) for window in run.windows}
        primary = run.windows[0]
        if frame_outcomes[primary] == Counter({PRESENT: 1}):
            primary_return = [event[0] for event in events_named(records, "vk_present_end") if event[3] == primary]
            if not primary_return and not missing_batch and len(batch) == 1:
                # A combined call has one return timestamp for every submitted window.
                primary_return = [events_named(records, "vk_present_batch_end")[0][0]]
            if len(primary_return) == 1 and primary_return[0] >= guest_start:
                store("Guest start → primary present return", ordinal, [primary_return[0] - guest_start])
            else:
                unmatched["Guest start → primary present return"] += 1
        if dict(frame_outcomes) != expected_windows:
            counts["frames without all window presents"] += not deliberate
            continue
        batch_sizes = sum(event[3] for event in events_named(records, "vk_present_batch_end"))
        if missing_serial or missing_batch or len(serial) + batch_sizes != len(run.windows) or not present_end:
            counts["frames with incomplete present timing"] += 1
            continue
        queue_return = max(event[0] for event in present_end)
        counts["frames with all window presents timed"] += 1
        store("Vulkan present CPU total per frame", ordinal, [sum(serial) + sum(batch)])
        store("Guest start → last present return", ordinal, [queue_return - guest_start])
        line192 = events_named(records, "gpu.line192.vblank")
        line215 = events_named(records, "gpu.line215.hblank")
        for line, label in ((line192, "Line 192 → last present return"), (line215, "Line 215 → last present return")):
            if len(line) == 1:
                store(label, ordinal, [queue_return - line[0][0]])
            elif line:
                unmatched[label] += len(line)

    if low is not None:
        activated = [RENDERER_MARKERS[event] for timestamp, _, event, _ in run.records
                     if timestamp < low and event in RENDERER_MARKERS]
        if activated:
            active_renderers.add(activated[-1])
        active_renderers.update(RENDERER_MARKERS[event] for timestamp, _, event, _ in run.records
                                if low <= timestamp < high and event in RENDERER_MARKERS)
        counts["audio wait results other than success"] = sum(
            value != 0 for timestamp, _, event, value in run.records
            if low <= timestamp < high and event == "audio.sync.wait.end"
        )
    audio_summary = audio(run, low, high) if low is not None else "no complete guest frames"
    return metrics, unmatched, counts, outcomes, timings, audio_summary, active_renderers


def statistics(by_frame, unmatched):
    values = sorted(value for samples in by_frame.values() for value in samples)
    if not values:
        return f"— / — (n=0, unpaired={unmatched})"
    return (f"{ms(median(values))} / {ms(TRACE['percentile'](values, 0.95))} "
            f"(n={len(values)}, unpaired={unmatched})")


def print_run(run, skip, data):
    metrics, _, counts, outcomes, timings, audio_summary, active_renderers = data
    print(f"\n**{run.key}** · {startup(run, skip)}")
    print(f"- Trace {run.spec['trace']} · actual renderer(s) {', '.join(sorted(active_renderers)) or 'unreported'} "
          f"· actual present mode {run.spec.get('present_mode', 'unreported')} "
          f"· run order {run.spec.get('order', 'unreported')}")
    print(f"- Read integrity: dropped {run.dropped if run.dropped is not None else 'unknown'}, "
          f"malformed {run.malformed}, duplicate rows {run.duplicate}, guest ends without begins {run.orphaned}.")
    for window, outcome in outcomes.items():
        timing = timings[window]
        print(f"- Window ID {window}: presented {outcome[PRESENT]}, skipped {outcome['vk.skipped']}, "
              f"failed {outcome['vk.failed']}; GPU sampled {timing['GPU sampled frames']} frames, "
              f"submit calls without a GPU query result {timing['submits without GPU query result']}, "
              f"extra query results {timing['GPU query duplicates']}; GPU-resident source on {timing['GPU source frames']} frames.")
    starts = [value for intervals in metrics["Guest start interval"].values() for value in intervals]
    if starts and sum(starts) > 0:
        print(f"- Guest cadence {NS_PER_SECOND * len(starts) / sum(starts):.4f} frames/s ({len(starts)} intervals).")
    mandatory = {"complete guest frames", "incomplete guest frames", "duplicate window presents", "repeated software pairs",
                 "missing window outcomes", "frames without all window presents", "frames with incomplete present timing"}
    print("- Warm coverage: " + ", ".join(f"{name} {counts[name]}" for name in sorted(counts.keys() | mandatory)
                                          if counts[name] or name in mandatory)
          + f"; audio {audio_summary}.")


def print_pair(base, experiment, pair):
    change = pair["change"]
    changed = {key for key in base.settings.keys() | experiment.settings.keys()
               if base.settings.get(key) != experiment.settings.get(key)}
    if changed != {change}:
        raise ValueError(f"{base.key} / {experiment.key}: expected only {change} to change, got {sorted(changed)}")
    skip = pair.get("skip", 60)
    available = min(len(base.guest), len(experiment.guest)) - skip
    length = pair.get("frames", available)
    if skip < 0 or length <= 0 or length > available:
        raise ValueError(f"{base.key} / {experiment.key}: requested range exceeds the available guest ordinals "
                         f"({len(base.guest)} and {len(experiment.guest)} frames)")

    print(f"\n## {pair.get('label', change)}")
    print(f"\nGuest ordinals {skip + 1}–{skip + length} · A = {base.key}, B = {experiment.key} · "
          f"{change} {base.settings.get(change)} → {experiment.settings.get(change)}")
    fixed = {key: value for key, value in base.settings.items() if key != change}
    print(f"\nMatched settings `{json.dumps(fixed, sort_keys=True)}`")
    diagnostic = any(run.settings.get(option) for run in (base, experiment) for option in ("validation", "frame_hashes"))
    if diagnostic:
        print("\nDiagnostic run: validation or frame hashing was enabled.")
    ref = collect(base, skip, length)
    exp = collect(experiment, skip, length)
    print_run(base, skip, ref)
    print_run(experiment, skip, exp)
    print("\n| Host timing (ms) | A median / p95 | B median / p95 | B−A paired median / p95 |")
    print("| --- | ---: | ---: | ---: |")
    for label in sorted(ref[0].keys() | exp[0].keys() | ref[1].keys() | exp[1].keys()):
        a = ref[0].get(label, {})
        b = exp[0].get(label, {})
        paired = {ordinal: [b[ordinal][0] - a[ordinal][0]] for ordinal in a.keys() & b.keys()
                  if len(a[ordinal]) == len(b[ordinal]) == 1}
        if not a and not b and not ref[1][label] and not exp[1][label]:
            continue
        print(f"| {label} | {statistics(a, ref[1][label])} | {statistics(b, exp[1][label])} | {statistics(paired, 0)} |")


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, help="JSON with runs and their matched pairs")
    args = parser.parse_args()
    try:
        manifest = json.loads(args.manifest.read_text(encoding="utf-8-sig"))
        runs = {key: load_run(args.manifest.parent, key, spec) for key, spec in manifest["runs"].items()}
        print("# Matched host benchmark")
        print("\nQueue return records completion of the host present call. GPU samples time the recorded GPU command span. "
              "Paired differences use guest ordinals with exactly one sample on each side. Adjacent guest frames "
              "share run conditions, so use counterbalanced repeat runs to estimate run-to-run variation.")
        for pair in manifest["pairs"]:
            print_pair(runs[pair["baseline"]], runs[pair["experimental"]], pair)
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
