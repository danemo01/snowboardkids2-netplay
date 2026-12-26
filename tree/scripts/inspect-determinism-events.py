#!/usr/bin/env python3
"""Inspect context-only events and optional audit records; validate the entire complete v2-v6 recording.

A marked recording (version 5, written after a checkpoint restore; version 6 with at least one restore record) is
refused unless --segment N is given; see compare-determinism.py for the exact segment definition. Version 6 frontier,
checkpoint and restore records are validated strictly and counted, never displayed."""

import argparse
import importlib.util
import json
from pathlib import Path
import sys


spec = importlib.util.spec_from_file_location("sk2_compare", Path(__file__).with_name("compare-determinism.py"))
trace = importlib.util.module_from_spec(spec)
spec.loader.exec_module(trace)


def u32(value):
    try:
        result = int(value, 0)
        return trace.integer(result, "filter", trace.UINT32_MAX)
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error)) from error


def tick_range(value):
    parts = value.split(":")
    if len(parts) != 2:
        raise argparse.ArgumentTypeError("expected inclusive START:END")
    start, end = map(u32, parts)
    if start > end:
        raise argparse.ArgumentTypeError("START must not exceed END")
    return start, end


def frame_range(value):
    parts = value.split(":")
    if len(parts) != 2:
        raise argparse.ArgumentTypeError("expected inclusive START:END")
    try:
        start, end = (trace.integer(int(part, 0), "filter", trace.U64_MAX) for part in parts)
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error)) from error
    if start > end:
        raise argparse.ArgumentTypeError("START must not exceed END")
    return start, end


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recording", type=Path)
    parser.add_argument("--global-tick", type=tick_range, metavar="START:END")
    parser.add_argument("--asset", type=u32, metavar="ID")
    parser.add_argument("--task", type=u32, metavar="ID")
    parser.add_argument("--audits", action="store_true",
                        help="display version 4 audit records (physical and run-local fields are labelled provenance)")
    parser.add_argument("--frame", type=frame_range, metavar="START:END",
                        help="inclusive absolute input-frame filter for --audits")
    parser.add_argument("--segment", type=trace.segment_number, metavar="N",
                        help="required for a marked recording (version 5); display only segment N (0 = before the first "
                             "restore record, k = after the k-th restore record); the whole file is still validated")
    args = parser.parse_args(argv)
    if args.frame is not None and not args.audits:
        parser.error("--frame requires --audits")
    displayed = 0
    try:
        with args.recording.open(encoding="utf-8", newline="") as stream:
            reader = trace.TraceReader(stream, args.recording, args.segment)
            has_events = "events" in reader.header
            event_filters = (args.global_tick, args.asset, args.task)
            if args.audits and reader.audit is None:
                raise ValueError("--audits requires a version 4 recording with audits")
            if not has_events and (reader.audit is None or any(f is not None for f in event_filters)):
                raise ValueError("event inspection requires a recording with an events schema (version 2, 3 or 4)")
            while True:
                event = reader.next_record()
                if event is None:
                    break
                if event["type"] in trace.AUDIT_TYPES:
                    if args.audits and (args.frame is None or args.frame[0] <= event["frame"] <= args.frame[1]):
                        print("audit " + json.dumps(event, separators=(",", ":")))
                        displayed += 1
                    continue
                if event["type"] != "event":
                    continue
                if args.audits and not any(f is not None for f in event_filters):
                    continue
                if args.global_tick is not None and not args.global_tick[0] <= event["global_tick"] <= args.global_tick[1]:
                    continue
                if args.asset is not None and event["asset"] != args.asset:
                    continue
                if args.task is not None and event["task"] != args.task:
                    continue
                words = " ".join(f"{name}=0x{event[name]:08x} ({event[name]})" for name in trace.EVENT_FIELDS)
                print(f"seq={event['seq']} kind={event['kind']} {words}")
                displayed += 1
        marked = ""
        if reader.version == 5 or (reader.version == 6 and reader.restores):
            marked = (f" Marked recording: {reader.restores} restore records; counts are totals over all segments, "
                      f"displayed records are segment {args.segment} only.")
        if reader.version == 6:
            counts = reader.marker_counts
            marked += (f" Version 6 markers validated: {counts['frontier']} frontier, {counts['checkpoint']} "
                       f"checkpoint, {counts['restore']} restore records.")
        audits = ""
        if reader.audit is not None:
            audits = (f" {reader.audit.after} input boundaries and {reader.audit.deliveries} deliveries validated"
                      " (file integrity only; physical/run-local fields are not cross-run equality).")
        print(f"VALID: {reader.event_count} events, {reader.count} ticks; {displayed} displayed. "
              f"Context only; raw guest IDs can be recycled, not deterministic state.{audits}{marked}")
        return 0
    except (OSError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
