#!/usr/bin/env python3
"""Validate and display an sk2-scheduler startup/early-frame timeline sidecar.

Run-local diagnostic evidence only: slot numbers are reservation order and the
clock is local to one process, so nothing here is a cross-run identity, proof of
GPU completion, or proof of full determinism. Exit 0: valid and complete;
1: valid but incomplete (overflow or I/O failure, or no records); 2: invalid. An early
game stop before the frame limit is a complete capture with window_closed=false.
"""

import argparse
import importlib.util
import json
from pathlib import Path
import sys


spec = importlib.util.spec_from_file_location("sk2_compare", Path(__file__).with_name("compare-determinism.py"))
trace = importlib.util.module_from_spec(spec)
spec.loader.exec_module(trace)

FORMAT = "sk2-scheduler"
KINDS = ("enqueue_begin", "enqueue_end", "drain_begin", "drain_end", "queue_send", "queue_send_fail",
         "queue_receive", "queue_receive_fail", "block_send", "block_recv", "runnable", "baton",
         "task_submit", "task_begin", "task_end", "input_prepare", "input_end")
LANES = ("guest", "native")
PHASES = ("boot", "pre_input", "post_input")
APIS = ("none", "send", "jam", "recv")
# Wire order; also the display order of non-default fields.
COUNTERS = ("baton_epoch", "drain_epoch", "role", "thread", "generation", "os_call", "requested_queue",
            "callsite_pc", "source", "producer_role", "producer_thread", "producer_generation", "request",
            "correlation", "attempt", "queue", "enqueued_generation", "queue_generation", "message",
            "jam", "requeue", "occupancy_before", "occupancy_after", "capacity", "peer_thread",
            "peer_generation", "count", "task_id", "task_address", "task_type", "task_data")
RECORD_KEYS = ("type", "seq", "monotonic_ns", "kind", "lane", "frame", "phase", "input_started") + COUNTERS + ("api",)
HEX_FIELDS = ("requested_queue", "callsite_pc", "queue", "message", "task_id", "task_address", "task_data")
HEADER_KEYS = ("type", "format", "version", "capacity", "last_frame", "determinism_log", "clock", "scope")
CAPACITY = 65536  # fixed by the runtime
MAX_LAST_FRAME = (1 << 62) - 2  # the runtime packs frame, phase and boot into one 64-bit anchor
FOOTER_KEYS = ("type", "records", "overflow", "identity_overflow", "window_closed", "complete", "reason")
REASONS = ("frame_limit", "game_stop", "overflow", "io_error", "identity_overflow")
# (signed, bits) for every counter; booleans are listed separately.
WIDTHS = {key: (False, 64) for key in COUNTERS}
WIDTHS.update({"role": (False, 8), "thread": (True, 32), "requested_queue": (False, 32), "callsite_pc": (False, 32),
               "source": (False, 8), "producer_role": (False, 8), "producer_thread": (True, 32),
               "attempt": (False, 32), "queue": (False, 32), "message": (False, 32),
               "occupancy_before": (True, 32), "occupancy_after": (True, 32), "capacity": (True, 32),
               "peer_thread": (True, 32), "task_address": (False, 32), "task_type": (False, 32),
               "task_data": (False, 32)})
SIGNED = ("occupancy_before", "occupancy_after", "capacity")
SOURCES = (0, 1, 2, 3, 4, 5, 6, 255)
GUEST_ROLE = 5
BOOLEANS = ("jam", "requeue")
U64_MAX = trace.U64_MAX


class Invalid(ValueError):
    pass


def read_line(stream, number):
    line = stream.readline()
    if not line:
        raise Invalid(f"line {number}: unexpected EOF (missing header or end footer)")
    if not line.endswith("\n") or line.endswith("\r\n"):
        raise Invalid(f"line {number}: each record must end in a bare LF")
    try:
        record = json.loads(line, object_pairs_hook=trace.unique_object, parse_constant=trace.reject_constant)
    except (ValueError, RecursionError) as error:
        raise Invalid(f"line {number}: invalid JSON: {error}") from error
    if not isinstance(record, dict):
        raise Invalid(f"line {number}: record must be a JSON object")
    return record


def check_header(header):
    if any(key not in header for key in HEADER_KEYS):
        raise ValueError("header must contain " + ", ".join(HEADER_KEYS))
    if header["type"] != "header" or header["format"] != FORMAT:
        raise ValueError(f"expected {FORMAT} header")
    if type(header["version"]) is not int or header["version"] != 1:
        raise ValueError("unsupported sk2-scheduler version (expected integer 1)")
    if type(header["capacity"]) is not int or header["capacity"] != CAPACITY:
        raise ValueError(f"capacity must be the fixed {CAPACITY}")
    trace.integer(header["last_frame"], "last_frame", MAX_LAST_FRAME)
    if not isinstance(header["determinism_log"], str):
        raise ValueError("determinism_log must be a string")
    for key in ("clock", "scope"):
        if not isinstance(header[key], str) or not header[key]:
            raise ValueError(f"{key} must be a nonempty string")


def check_record(record, seq, header):
    if set(record) != set(RECORD_KEYS):
        raise ValueError("timeline record must contain exactly " + ", ".join(RECORD_KEYS))
    if type(record["seq"]) is not int or record["seq"] != seq:
        raise ValueError(f"noncontiguous slot sequence (expected {seq})")
    trace.integer(record["monotonic_ns"], "monotonic_ns", U64_MAX)
    for key, allowed in (("kind", KINDS), ("lane", LANES), ("phase", PHASES), ("api", APIS)):
        if not isinstance(record[key], str) or record[key] not in allowed:
            raise ValueError(f"{key} must be one of {', '.join(allowed)}")
    if trace.integer(record["frame"], "frame", U64_MAX) > header["last_frame"]:
        raise ValueError("frame lies beyond the bounded window (last_frame)")
    trace.flag(record["input_started"], "input_started")
    if (record["phase"] == "boot") != (not record["input_started"]):
        raise ValueError("input_started must be false exactly in the boot phase")
    if record["phase"] == "boot" and record["frame"] != 0:
        raise ValueError("boot records must be frame 0")
    for key in COUNTERS:
        value = record[key]
        if key in BOOLEANS:
            trace.flag(value, key)
            continue
        signed, bits = WIDTHS[key]
        if type(value) is not int:
            raise ValueError(f"{key} must be an integer")
        low = -(1 << (bits - 1)) if signed else 0
        high = (1 << (bits - 1)) - 1 if signed else (1 << bits) - 1
        if not low <= value <= high:
            raise ValueError(f"{key} is outside its {'i' if signed else 'u'}{bits} range")
        if key in SIGNED and value < -1:
            raise ValueError(f"{key} must be -1 (unavailable) or nonnegative")
    if record["role"] > GUEST_ROLE or record["producer_role"] > GUEST_ROLE:
        raise ValueError("role must be 0..5")
    if record["source"] not in SOURCES:
        raise ValueError("source must be 0..6 or 255")
    if (record["lane"] == "guest") != (record["role"] == GUEST_ROLE):
        raise ValueError("lane must be guest exactly when role is 5")
    if record["count"] and record["kind"] != "drain_end":
        raise ValueError("count is nonzero only on drain_end")


def check_footer(footer, count, header):
    if set(footer) != set(FOOTER_KEYS):
        raise ValueError("end footer must contain exactly " + ", ".join(FOOTER_KEYS))
    if footer["type"] != "end":
        raise ValueError("expected end footer")
    if type(footer["records"]) is not int or footer["records"] != count:
        raise ValueError(f"footer records {footer['records']!r} does not match {count} timeline records")
    if count > header["capacity"]:
        raise ValueError("more records than the declared capacity")
    overflow = trace.integer(footer["overflow"], "overflow", U64_MAX)
    closed = trace.flag(footer["window_closed"], "window_closed")
    complete = trace.flag(footer["complete"], "complete")
    reason = footer["reason"]
    if not isinstance(reason, str) or reason not in REASONS:
        raise ValueError(f"reason must be one of {', '.join(REASONS)}")
    expected = {"frame_limit": (True, True, True), "game_stop": (False, True, True),
                "overflow": (None, False, False), "io_error": (None, False, None),
                "identity_overflow": (None, False, None)}[reason]
    if expected[0] is not None and closed != expected[0]:
        raise ValueError(f"reason {reason} requires window_closed={str(expected[0]).lower()}")
    if complete != expected[1]:
        raise ValueError(f"reason {reason} requires complete={str(expected[1]).lower()}")
    if expected[2] is True and overflow != 0:
        raise ValueError(f"reason {reason} requires overflow=0")
    if reason == "overflow" and overflow == 0:
        raise ValueError("reason overflow requires overflow>0")
    if overflow != 0 and reason in ("frame_limit", "game_stop"):
        raise ValueError("overflow contradicts a complete footer")
    identity = trace.flag(footer["identity_overflow"], "identity_overflow")
    if identity and complete:
        raise ValueError("identity_overflow contradicts a complete footer")
    if reason == "identity_overflow" and not identity:
        raise ValueError("reason identity_overflow requires identity_overflow=true")


def matches(record, args):
    if args.frame is not None and not args.frame[0] <= record["frame"] <= args.frame[1]:
        return False
    if args.kind and record["kind"] not in args.kind:
        return False
    if args.lane is not None and record["lane"] != args.lane:
        return False
    if args.phase is not None and record["phase"] != args.phase:
        return False
    if args.thread is not None:
        emitter = record["thread"] == args.thread
        peer = record["peer_generation"] != 0 and record["peer_thread"] == args.thread
        producer = ((record["producer_role"] != 0 or record["producer_generation"] != 0)
                    and record["producer_thread"] == args.thread)
        if not (emitter or peer or producer):
            return False
    return True


def row(record, origin):
    parts = [f"seq={record['seq']}", f"t=+{record['monotonic_ns'] - origin}ns", record["kind"], record["lane"],
             f"frame={record['frame']}/{record['phase']}", f"started={int(record['input_started'])}"]
    for key in COUNTERS:
        value = record[key]
        if key in BOOLEANS:
            value = int(bool(value))
        default = 255 if key == "source" else -1 if key in SIGNED else 0
        if key == "api" or (value == default and not (key == "count" and record["kind"] == "drain_end")):
            continue
        parts.append(f"{key}=0x{value:x}" if key in HEX_FIELDS else f"{key}={value}")
    if record["api"] != "none":
        parts.append(f"api={record['api']}")
    return " ".join(parts)


def frame_range(value):
    parts = value.split(":")
    if len(parts) != 2:
        raise argparse.ArgumentTypeError("expected inclusive START:END")
    try:
        start, end = (trace.integer(int(part, 0), "filter", U64_MAX) for part in parts)
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error)) from error
    if start > end:
        raise argparse.ArgumentTypeError("START must not exceed END")
    return start, end


def kinds(value):
    names = value.split(",")
    for name in names:
        if name not in KINDS:
            raise argparse.ArgumentTypeError(f"unknown kind {name!r}; choose from {', '.join(KINDS)}")
    return names


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("timeline", type=Path)
    parser.add_argument("--frame", type=frame_range, metavar="START:END",
                        help="inclusive input-frame filter; frame 0 includes the boot phase")
    parser.add_argument("--kind", type=kinds, metavar="K[,K...]", help="comma-separated record kinds")
    parser.add_argument("--lane", choices=LANES)
    parser.add_argument("--phase", choices=PHASES)
    parser.add_argument("--thread", type=lambda v: int(v, 0), metavar="ID",
                        help="guest thread id as executing, peer or producer thread")
    parser.add_argument("--limit", type=lambda v: trace.integer(int(v, 0), "limit"), default=200, metavar="N",
                        help="maximum rows to print (default 200; 0 prints no rows); counts are always complete")
    parser.add_argument("--by-time", action="store_true",
                        help="print matching rows by run-local monotonic time instead of slot order "
                             "(neither order proves atomic publication)")
    args = parser.parse_args(argv)
    try:
        with args.timeline.open(encoding="utf-8", newline="") as stream:
            header = read_line(stream, 1)
            try:
                check_header(header)
            except ValueError as error:
                raise Invalid(f"line 1: {error}") from error
            counts = dict.fromkeys(KINDS, 0)
            selected = []
            origin = None
            total = 0
            number = 1
            footer = None
            while footer is None:
                number += 1
                record = read_line(stream, number)
                try:
                    if record.get("type") == "end":
                        check_footer(record, total, header)
                        footer = record
                        break
                    if record.get("type") != "timeline":
                        raise ValueError("expected timeline record or end footer")
                    if total >= header["capacity"]:
                        raise ValueError("more records than the declared capacity")
                    check_record(record, total, header)
                except ValueError as error:
                    raise Invalid(f"line {number}: {error}") from error
                if origin is None:
                    origin = record["monotonic_ns"]
                origin = min(origin, record["monotonic_ns"])
                counts[record["kind"]] += 1
                total += 1
                if matches(record, args):
                    selected.append(record)
            if stream.readline():
                raise Invalid(f"line {number + 1}: extra data after end footer")
    except (OSError, UnicodeError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2
    if args.by_time:
        selected.sort(key=lambda record: record["monotonic_ns"])
    origin = origin or 0
    for record in selected[:args.limit]:
        print(row(record, origin))
    if len(selected) > args.limit:
        print(f"... {len(selected) - args.limit} further matching rows not shown (--limit {args.limit})")
    summary = ", ".join(f"{kind}={count}" for kind, count in counts.items() if count)
    print(f"{len(selected)} of {total} records matched. Kinds: {summary or 'none'}.")
    print(f"Window: last_frame={header['last_frame']} capacity={header['capacity']} overflow={footer['overflow']} "
          f"identity_overflow={str(footer['identity_overflow']).lower()} "
          f"window_closed={str(footer['window_closed']).lower()} complete={str(footer['complete']).lower()} "
          f"reason={footer['reason']}.")
    print("Run-local evidence: seq is slot reservation, not chronology; times are one process's monotonic clock "
          "with origin at the earliest record; epochs and context fields are separate atomic snapshots; "
          "a bracket cut at the window end is expected. Not cross-run identity, GPU completion, "
          "or proof of full determinism.")
    if total == 0 or not footer["complete"]:
        print("INCOMPLETE: valid file, but not a complete bounded capture "
              + ("(no records)." if total == 0 else f"(reason: {footer['reason']})."))
        return 1
    stopped = "" if footer["window_closed"] else " The game stopped before the frame limit; the window was not closed."
    print(f"VALID: complete timeline of {total} records.{stopped}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
