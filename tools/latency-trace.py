#!/usr/bin/env python3
"""Summarize timing events in melonDS latency trace CSVs.

Frame 0 identifies events recorded without an active emulation frame, such as
startup, paused refreshes, and host input arrivals. The summary counts these
events separately. Timing statistics use events with a nonzero frame ID.
Vulkan reports CPU API calls and GPU command spans. Shared present calls
contribute one batch sample. Legacy traces use window outcomes for attribution.
"""

import argparse
from collections import Counter, defaultdict
import csv
from pathlib import Path
from statistics import median


HEADER = ["timestamp_ns", "instance", "frame", "event", "value"]
SPANS = (
    ("Guest frame", "guest.frame.begin", "guest.frame.end", False),
    ("Input apply to guest", "input.apply", "guest.keypad.first_read", False),
    ("Guest line 192 to 215", "gpu.line192.vblank", "gpu.line215.hblank", False),
    ("Capture readback", "gpu.capture.readback.begin", "gpu.capture.readback.end", False),
    ("GL swap", "gl.swap.begin", "gl.swap.end", True),
    ("Native buffer to paint", "native.buffer", "native.paint.begin", True),
    ("Audio sync", "audio.sync.begin", "audio.sync.end", False),
    ("Audio sync wait", "audio.sync.wait.begin", "audio.sync.wait.end", False),
    ("Deadline wait", "pacer.deadline.wait.begin", "pacer.deadline.wait.end", False),
    ("Early frame dispatch", "gpu.frame.ready", "vk.early.begin", True),
    ("Early present attempt", "vk.early.begin", ("vk.early.presented", "vk.early.retry", "vk.early.duplicate"), True),
)
MEASURED_VALUES = (
    ("Limiter overshoot", "limiter.sleep.end"),
    ("Deadline overshoot", "pacer.deadline.wait.end"),
    ("Deadline rebase lateness", "pacer.deadline.rebase"),
    ("Early disable duration", "vk.early.disabled"),
)
VULKAN_SPANS = (
    ("Vulkan acquire", "vk_acquire_begin", "vk_acquire_end"),
    ("Vulkan submit", "vk_submit_begin", "vk_submit_end"),
    ("Vulkan present", "vk_present_begin", "vk_present_end"),
)
VULKAN_BEGINS = {begin: phase for phase, (_, begin, _) in enumerate(VULKAN_SPANS)}
VULKAN_TIMING_EVENTS = {event for _, begin, end in VULKAN_SPANS for event in (begin, end)}
VULKAN_OUTCOMES = {"vk.presented", "vk.skipped", "vk.failed"}
VULKAN_BATCH_EVENTS = {"vk.batch.begin", "vk.batch.end"}
VULKAN_BATCH_PRESENT = {"vk_present_batch_begin", "vk_present_batch_end"}
VULKAN_GPU_TIMES = {f"vk_gpu_ns.window{window}": window for window in range(4)}
VULKAN_WINDOW_SCHEMA = VULKAN_BATCH_PRESENT | VULKAN_GPU_TIMES.keys() | {"vk.trace.window_ids"}
DURATION_HEADER = f"\n  {'Duration':<23}{'Samples':>8}{'Median ms':>12}{'P95 ms':>12}{'P99 ms':>12}{'Unpaired':>11}"


def read_events(path):
    instances = defaultdict(dict)
    malformed = duplicate = 0
    with path.open(encoding="utf-8-sig", newline="") as stream:
        rows = csv.reader(stream)
        if next(rows, None) != HEADER:
            raise ValueError("expected timestamp_ns,instance,frame,event,value header")

        for row in rows:
            try:
                timestamp, instance, frame, event, value = row
                timestamp, instance, frame, value = map(int, (timestamp, instance, frame, value))
                if timestamp < 0 or instance < -1 or frame < 0 or not event:
                    raise ValueError
            except ValueError:
                malformed += 1
                continue

            record = (timestamp, frame, event, value)
            if record in instances[instance]:
                duplicate += 1
            instances[instance][record] = None

    return instances, malformed, duplicate


def pair(frame_events, begin, ends, match_value):
    pending = {}
    samples = []
    unmatched = 0
    for timestamp, frame, event, value in frame_events:
        if event != begin and event not in ends:
            continue

        key = (frame, value if match_value else 0)
        if event == begin:
            # A new begin supersedes an earlier begin whose end is missing.
            unmatched += key in pending
            pending[key] = timestamp
        else:
            start = pending.pop(key, None)
            if start is None:
                unmatched += 1
            else:
                samples.append(timestamp - start)

    return samples, unmatched + len(pending)


def percentile(samples, fraction):
    position = fraction * (len(samples) - 1)
    lower = int(position)
    upper = min(lower + 1, len(samples) - 1)
    return samples[lower] + (position - lower) * (samples[upper] - samples[lower])


def print_metric(label, samples, unmatched=0):
    if not samples and not unmatched:
        return

    timing = "           -           -           -"
    if samples:
        samples.sort()
        stats = median(samples), percentile(samples, 0.95), percentile(samples, 0.99)
        timing = "".join(f"{value / 1_000_000:12.3f}" for value in stats)
    print(f"  {label:<23}{len(samples):>8}{timing}{unmatched:>11}")


def vulkan_attempt(block, outcome):
    if len(block) % 2:
        return None

    samples = []
    last_phase = -1
    for (started, begin), (finished, end) in zip(block[::2], block[1::2]):
        phase = VULKAN_BEGINS.get(begin)
        if phase is None or end != VULKAN_SPANS[phase][2]:
            return None
        # Calls run in acquire, submit, present order. Acquire may retry.
        if phase != last_phase + 1 and (phase, last_phase) != (0, 0):
            return None
        samples.append((phase, finished - started))
        last_phase = phase

    if outcome == "vk.presented" and last_phase != len(VULKAN_SPANS) - 1:
        return None
    return samples


def print_vulkan_windows(frame_events, tagged_calls):
    pending = defaultdict(list)
    outcomes = defaultdict(Counter)
    timings = defaultdict(lambda: [[] for _ in VULKAN_SPANS])
    window_calls = defaultdict(list)
    gpu_times = defaultdict(list)
    unattributed = incomplete = 0
    open_batches = {}
    batch_outcomes = {}
    batch_times = []
    batch_present_times = []
    batch_unpaired = batch_present_unpaired = missing_outcomes = 0

    for record in frame_events:
        timestamp, frame, event, value = record
        if event == "vk.batch.begin":
            previous = open_batches.get(frame)
            if previous is not None:
                batch_unpaired += 1
                unattributed += len(previous[2])
            missing_outcomes += batch_outcomes.pop(frame, 0)
            unattributed += len(pending.pop(frame, ()))
            open_batches[frame] = (timestamp, value, [])
        elif event == "vk.batch.end":
            batch = open_batches.pop(frame, None)
            missing_outcomes += batch_outcomes.pop(frame, 0)
            batch_outcomes[frame] = max(0, value)
            if batch is None:
                batch_unpaired += 1
                unattributed += len(pending.pop(frame, ()))
            elif value <= 0 or value != batch[1]:
                batch_unpaired += 2
                unattributed += len(batch[2])
            else:
                started, _, events = batch
                batch_times.append(timestamp - started)
                samples, unmatched = pair(events, "vk_present_begin", ("vk_present_end",), False)
                batch_present_times.extend(samples)
                batch_present_unpaired += unmatched
        elif event in VULKAN_TIMING_EVENTS:
            if frame not in open_batches:
                missing_outcomes += batch_outcomes.pop(frame, 0)
            if tagged_calls:
                window_calls[value].append(record)
            elif frame in open_batches:
                open_batches[frame][2].append(record)
            else:
                pending[frame].append((timestamp, event))
        elif event in VULKAN_GPU_TIMES:
            gpu_times[VULKAN_GPU_TIMES[event]].append(value)
        elif event in VULKAN_OUTCOMES:
            outcomes[value][event] += 1
            batch = open_batches.pop(frame, None)
            if batch is not None:
                batch_unpaired += 1
                unattributed += len(batch[2])
                batch_outcomes[frame] = max(0, batch[1])
            if batch_outcomes.get(frame, 0):
                batch_outcomes[frame] -= 1
                continue
            if tagged_calls:
                continue
            block = pending.pop(frame, ())
            samples = vulkan_attempt(block, event)
            if samples is None:
                unattributed += len(block)
                incomplete += 1
                continue
            for phase, elapsed in samples:
                timings[value][phase].append(elapsed)

    batch_unpaired += len(open_batches)
    missing_outcomes += sum(batch_outcomes.values())
    unattributed += sum(len(batch[2]) for batch in open_batches.values()) + sum(map(len, pending.values()))
    if tagged_calls:
        batch_present_times, batch_present_unpaired = pair(
            frame_events, "vk_present_batch_begin", ("vk_present_batch_end",), True
        )
    if batch_times or batch_unpaired or batch_present_times or batch_present_unpaired:
        print("\nVulkan batches")
        print(DURATION_HEADER)
        print_metric("Vulkan batch", batch_times, batch_unpaired)
        print_metric("Batched Vulkan present", batch_present_times, batch_present_unpaired)
        if missing_outcomes:
            print(f"  Missing window outcomes {missing_outcomes}")

    for window in sorted(outcomes.keys() | timings.keys() | window_calls.keys() | gpu_times.keys()):
        counts = outcomes[window]
        print(f"\nVulkan window {window}  Presented {counts['vk.presented']}"
              f"  Skipped {counts['vk.skipped']}  Failed {counts['vk.failed']}")
        if window in window_calls or window in timings or window in gpu_times:
            print(DURATION_HEADER)
            if tagged_calls:
                for label, begin, end in VULKAN_SPANS:
                    samples, unmatched = pair(window_calls[window], begin, (end,), True)
                    print_metric(label, samples, unmatched)
            else:
                for (label, _, _), samples in zip(VULKAN_SPANS, timings[window]):
                    print_metric(label, samples)
            print_metric("Vulkan GPU commands", gpu_times[window])

    if unattributed or incomplete:
        print(f"\nVulkan unattributed timing events {unattributed}  Outcomes with incomplete timing {incomplete}")


def summarize(path):
    instances, malformed, duplicate = read_events(path)
    dropped = [
        value for records in instances.values()
        for _, _, event, value in records if event == "trace.dropped"
    ]
    dropped_count = sum(dropped) if dropped else "unknown (no recorder footer)"
    print(path)
    print(f"  Dropped by recorder {dropped_count}  Malformed rows {malformed}  Duplicate rows {duplicate}")
    events = {event for records in instances.values() for _, _, event, _ in records}
    tagged_calls = bool(events & VULKAN_WINDOW_SCHEMA) or any(
        event in VULKAN_TIMING_EVENTS and value != 0 for records in instances.values()
        for _, _, event, value in records
    )
    has_vulkan_windows = tagged_calls or bool(events & (VULKAN_OUTCOMES | VULKAN_BATCH_EVENTS))
    span_specs = SPANS if has_vulkan_windows else SPANS + tuple(
        (label, begin, end, False) for label, begin, end in VULKAN_SPANS
    )

    for instance, records in sorted(instances.items()):
        frame_events = sorted((record for record in records if record[1]), key=lambda record: record[0])
        name = "Unbound" if instance == -1 else f"Instance {instance}"
        completed = {frame for _, frame, event, _ in frame_events if event == "frame.end"}
        print(f"\n{name}  Completed frames {len(completed)}  Events in frames {len(frame_events)}"
              f"  Frame 0 events {len(records) - len(frame_events)}")
        counts = Counter(event for _, _, event, _ in frame_events)
        frame_zero_counts = Counter(event for _, frame, event, _ in records if frame == 0)
        print(f"  {'Event':<32}{'In frame':>10}{'Frame 0':>10}")
        for event in sorted(counts.keys() | frame_zero_counts.keys()):
            print(f"  {event:<32}{counts[event]:>10}{frame_zero_counts[event]:>10}")

        spans = []
        for label, begin, ends, match_value in span_specs:
            if isinstance(ends, str):
                ends = (ends,)
            if begin in counts or any(end in counts for end in ends):
                spans.append((label, begin, ends, match_value))
        measured_values = {label: [value for _, _, event, value in frame_events if event == marker]
                           for label, marker in MEASURED_VALUES if marker in counts}
        if spans or measured_values:
            print(DURATION_HEADER)
            for label, begin, ends, match_value in spans:
                samples, unmatched = pair(frame_events, begin, ends, match_value)
                print_metric(label, samples, unmatched)
            for label, samples in measured_values.items():
                print_metric(label, samples)

        if counts['audio.underrun'] or frame_zero_counts['audio.underrun']:
            missing_samples = sum(value for _, _, event, value in records if event == "audio.underrun")
            print(f"\nAudio underrun missing samples {missing_samples}")

        if has_vulkan_windows:
            print_vulkan_windows(frame_events, tagged_calls)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("traces", type=Path, nargs="+", help="latency trace CSV files")
    args = parser.parse_args()

    for index, path in enumerate(args.traces):
        if index:
            print()
        try:
            summarize(path)
        except (OSError, ValueError, csv.Error) as error:
            parser.exit(1, f"{path}: {error}\n")


if __name__ == "__main__":
    main()
