#!/usr/bin/env python3
"""Compare software frame and capture hashes from two melonDS latency traces."""

import argparse
import csv
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path


SCREEN_HASHES = ("frame.hash.top", "frame.hash.bottom")
EARLY_HASHES = ("frame.hash.early.top", "frame.hash.early.bottom")
CAPTURE = "frame.hash.capture_active"
VRAM_HASHES = tuple(f"frame.hash.vram_{bank}" for bank in "abcd")
EARLY_BEGIN = "vk.early.begin"
EARLY_SUCCESS = "vk.early.presented"
EARLY_RETRY = "vk.early.retry"
EARLY_DUPLICATE = "vk.early.duplicate"  # deliberately not displayed
PRESENTED = "vk.presented"


@dataclass(frozen=True, order=True)
class Event:
    timestamp: int
    row: int
    value: int


def read_trace(path, instance):
    by_instance = defaultdict(lambda: defaultdict(lambda: defaultdict(list)))
    dropped = []
    with path.open(encoding="utf-8-sig", newline="") as stream:
        rows = csv.reader(stream)
        if next(rows, None) != ["timestamp_ns", "instance", "frame", "event", "value"]:
            raise ValueError(f"{path}: invalid latency trace header")
        for number, row in enumerate(rows, 2):
            try:
                timestamp, instance_id, frame_id, name, value = row
                timestamp, instance_id, frame_id, value = map(int, (timestamp, instance_id, frame_id, value))
                if timestamp < 0 or instance_id < -1 or frame_id < 0 or not name:
                    raise ValueError
            except ValueError as error:
                raise ValueError(f"{path}:{number}: malformed row") from error
            if name == "trace.dropped":
                dropped.append(value)
            elif instance_id >= 0:
                by_instance[instance_id][frame_id][name].append(Event(timestamp, number, value))

    if dropped != [0]:
        raise ValueError(f"{path}: expected one recorder footer and zero dropped events, got {dropped}")
    candidates = [key for key, frames in by_instance.items()
                  if any(frame_id and "guest.frame.begin" in events for frame_id, events in frames.items())]
    if instance is None and len(candidates) == 1:
        instance = candidates[0]
    if instance not in candidates:
        raise ValueError(f"{path}: select an instance with guest frames from {candidates}")

    frames = by_instance[instance]
    zero = frames.pop(0, {})
    startup_presents = len(zero.get(PRESENTED, ()))
    guest = sorted((single(events, "guest.frame.begin"), frame_id, events)
                   for frame_id, events in frames.items() if "guest.frame.begin" in events)
    if guest and "guest.frame.end" not in guest[-1][2]:
        guest.pop()  # The recorder may close while the final guest frame is in flight.
    for begin, frame_id, events in guest:
        if single(events, "guest.frame.end") <= begin:
            raise ValueError(f"{path}: guest frame {frame_id} ended before it began")
    return instance, guest, startup_presents


def single(events, name):
    records = events.get(name, ())
    if len(records) != 1:
        raise ValueError(f"expected one {name}, got {len(records)}")
    return records[0]


def check_frame(events, versions):
    values = {name: single(events, name).value for name in (*SCREEN_HASHES, CAPTURE)}
    values["guest.frame.end"] = single(events, "guest.frame.end").value
    active = values[CAPTURE]
    if active not in (0, 1):
        raise ValueError(f"invalid {CAPTURE} value {active}")
    if active:
        values.update((name, single(events, name).value) for name in VRAM_HASHES)
    elif any(name in events for name in VRAM_HASHES):
        raise ValueError("VRAM hashes recorded with capture inactive")

    if "vk.failed" in events:
        raise ValueError("Vulkan presentation failed")
    if "video.renderer.vulkan_fallback" in events:
        raise ValueError("Vulkan renderer fell back during comparison")

    presents = events.get(PRESENTED, ())
    for window, count in Counter(event.value for event in presents).items():
        if count > 1:
            raise ValueError(f"window {window} presented {count} times in one guest frame")
    if presents:
        pairs = {event.value for event in events.get("vk.frame", ())}
        if len(pairs) != 1:
            raise ValueError(f"expected one presented software pair ID, got {sorted(pairs)}")
        pair = pairs.pop()
        for present in presents:
            window_pair = present.value, pair
            if window_pair in versions:
                raise ValueError(f"window {present.value} presented software pair {pair} again")
            versions.add(window_pair)

    early = EARLY_SUCCESS in events
    if any(name in events for name in (*EARLY_HASHES, EARLY_BEGIN, EARLY_SUCCESS,
                                       EARLY_RETRY, EARLY_DUPLICATE, "gpu.frame.ready")):
        ready = single(events, "gpu.frame.ready")
        begin = single(events, EARLY_BEGIN)
        outcomes = [name for name in (EARLY_SUCCESS, EARLY_RETRY, EARLY_DUPLICATE) if name in events]
        if len(outcomes) != 1:
            raise ValueError(f"expected one outcome of the early callback, got {outcomes}")
        end = single(events, outcomes[0])
        if EARLY_DUPLICATE in events and presents:
            raise ValueError("a frame was presented after it was skipped as a duplicate")
        if not ready < begin < end or ready.value != begin.value or begin.value != end.value:
            raise ValueError("early callback markers are out of order or disagree on software pair ID")
        for earlier, normal in zip(EARLY_HASHES, SCREEN_HASHES):
            if single(events, earlier).value != values[normal]:
                raise ValueError(f"{earlier} disagrees with the normal swap")
        if early:
            line192 = single(events, "gpu.line192.vblank")
            line215 = single(events, "gpu.line215.hblank")
            submitted_pair = single(events, "vk.frame")
            present_begin = single(events, "vk_present_begin")
            present_end = single(events, "vk_present_end")
            present = single(events, PRESENTED)
            if (submitted_pair.value != ready.value
                    or not line192 < ready < begin < submitted_pair < present_begin
                    < present_end < present < end < line215):
                raise ValueError("successful early present did not complete between lines 192 and 215")
    return values, early


def check_run(path, instance, skip, count, guest):
    versions = set()
    results = []
    for ordinal, (_, frame_id, events) in enumerate(guest[skip:skip + count], skip + 1):
        try:
            results.append(check_frame(events, versions))
        except ValueError as error:
            raise ValueError(f"{path}: instance {instance}, guest frame {ordinal} (trace ID {frame_id}): {error}") from error
    return results


def compare(args):
    ref_instance, ref, ref_zero = read_trace(args.reference, args.reference_instance)
    exp_instance, exp, exp_zero = read_trace(args.experimental, args.experimental_instance)
    available = min(len(ref), len(exp)) - args.skip
    count = available if args.frames is None else args.frames
    if count <= 0 or count > available:
        raise ValueError(f"requested frame range exceeds overlap after skipping {args.skip} guest frames "
                         f"(reference has {len(ref)}, experimental has {len(exp)})")

    ref_results = check_run(args.reference, ref_instance, args.skip, count, ref)
    exp_results = check_run(args.experimental, exp_instance, args.skip, count, exp)
    early, captures = 0, 0
    for ordinal, ((expected, _), (actual, presented_early)) in enumerate(zip(ref_results, exp_results), args.skip + 1):
        for name in ("guest.frame.end", *SCREEN_HASHES, CAPTURE, *VRAM_HASHES):
            if expected.get(name) != actual.get(name):
                raise ValueError(f"guest frame {ordinal} (trace IDs {ref[ordinal - 1][1]}/{exp[ordinal - 1][1]}): "
                                 f"{name} differs, reference {expected.get(name)}, experimental {actual.get(name)}")
        captures += actual[CAPTURE]
        early += presented_early
    if args.require_capture and not captures:
        raise ValueError("no active capture frames in the comparison range")
    if args.require_early and not early:
        raise ValueError("no successful early presents in the experimental comparison range")

    print(f"Matched {count} guest frames by ordinal ({args.skip + 1}–{args.skip + count}), "
          f"including {captures} active capture frames.")
    print(f"Validated {early} successful experimental early presents before line 215; "
          "each guest frame presented at most once per window.")
    print(f"Frame 0 presents outside guest comparison: reference {ref_zero}, experimental {exp_zero}.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("experimental", type=Path)
    parser.add_argument("--skip", type=int, default=4, help="guest frames to skip at startup (default: 4)")
    parser.add_argument("--frames", type=int, help="number of guest frames to compare (default: overlapping remainder)")
    parser.add_argument("--reference-instance", type=int, help="instance in a multi-instance reference trace")
    parser.add_argument("--experimental-instance", type=int, help="instance in a multi-instance experimental trace")
    parser.add_argument("--require-capture", action="store_true", help="fail if no compared frames captured")
    parser.add_argument("--require-early", action="store_true", help="fail if no experimental frames presented early")
    args = parser.parse_args()
    if args.skip < 0:
        parser.error("--skip must be nonnegative")
    try:
        compare(args)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
