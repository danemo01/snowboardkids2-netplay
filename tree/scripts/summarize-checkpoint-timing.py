#!/usr/bin/env python3
"""Validate and summarise an SK2_CHECKPOINT_TIMING file.

The file is JSONL written by the runtime (one object per line, bare LF): a `header`, then `checkpoint`, `restore`,
`verify` (verify-only restore), `frame` and `settle` lines, then an `end` footer whose `lines` is the number of lines
between header and footer. All times are monotonic host nanoseconds. The file is validated strictly (exact key sets,
unsigned integers, phases never exceeding their total, operation numbers 1, 2, 3 ... in order, every operation line's
`lean` equal to the header's); a file that does not validate is rejected (exit 2) and nothing is summarised.

For each operation kind and phase the summary gives count, median, p95 (nearest rank) and max in milliseconds, and the
bytes of the memory copies. Phases are classed:
  inherent      cost every checkpoint/restore pays (validation, domain save/restore, thread save/rewind, memory copy);
  verification  fail-closed checks kept in lean mode (park comparison, post-restore domain digest comparison);
  diagnostic    hashing, the extent scan, log/trace writes and markers: not needed to save or restore.
`inherent_ns` is the sum of a line's inherent phases (what a lean run is meant to expose). Frames: `frame` is
admission to frame_complete; `settle` is admission of the first frame since the previous settle to the idle frontier
(without the observer and frontier-hook time, reported separately), `render_ns` the time inside the canonical renderer
calls, `frontier_hook_ns` the trace/determinism frontier callbacks. With `step 1` a settle line is one frame.

Version 2 files (hidden frames) add to `frame`: `hidden` and `gap_before_ns` (the coordinator time before the frame's
admission: from the step request for a batch's first frame, from the previous completion otherwise; it holds the VI ticks and
renders the main thread waits for, so it is NOT inside admit_to_complete_ns); and to `settle`: `hidden_frames`,
`visible_frames`, `request_to_settle_ns` (step request to idle frontier: the whole cost of the batch, unlike
admit_to_settle_ns which starts at the first admission and therefore leaves out the first frame's pre-admission work),
`render_hidden_ns/_calls` (a hidden frame's work that was drawn anyway) and the skipped display lists/screen updates.
The summary gives the per-frame cost (`request_to_settle_ns` / frames) separately for all-hidden, all-visible and mixed
settle lines. Version 1 files are still read.

Usage: summarize-checkpoint-timing.py FILE [--json]
Exit 0: valid and summarised; 2: unreadable or invalid.
"""

import argparse
import json
import math
import statistics
import sys
from pathlib import Path

U64_MAX = (1 << 64) - 1
HEADER_KEYS = {"type", "format", "version", "clock", "lean", "trace", "verify_extent"}
VERSIONS = (1, 2)
OP_COMMON = ("type", "op", "completed", "result", "lean", "total_ns")
SCHEMAS = {
    "checkpoint": OP_COMMON + ("validation_ns", "domain_save_ns", "extent_check_ns", "verify_extent_ns", "thread_save_ns",
                               "memcpy_ns", "memcpy_bytes", "hash_ns", "log_ns"),
    "restore": OP_COMMON + ("validation_ns", "marker_ns", "memcpy_ns", "memcpy_bytes", "zero_ns", "zero_bytes",
                            "domain_restore_ns", "thread_rewind_ns", "threads", "verify_park_ns", "verify_domain_ns",
                            "verify_hash_ns", "log_ns"),
    "verify": OP_COMMON + ("domain_ns", "hash_ns", "park_ns"),
    "frame": ("type", "completed", "admit_to_complete_ns"),
    "settle": ("type", "completed", "frames", "admit_to_settle_ns", "complete_to_settle_ns", "render_ns", "render_calls",
               "frontier_hook_ns", "observer_ns"),
}
SCHEMAS_V2 = {
    "frame": ("type", "completed", "hidden", "gap_before_ns", "admit_to_complete_ns"),
    "settle": ("type", "completed", "frames", "hidden_frames", "visible_frames", "request_to_settle_ns", "admit_to_settle_ns",
               "complete_to_settle_ns", "render_ns", "render_calls", "render_hidden_ns", "render_hidden_calls",
               "skipped_display_lists", "skipped_screen_updates", "frontier_hook_ns", "observer_ns"),
}
RESULTS = {"checkpoint": ("saved", "refused"), "restore": ("restored", "refused"), "verify": ("verified",)}
# Phase keys that must sum to at most total_ns, and their class.
PHASES = {
    "checkpoint": {"validation_ns": "inherent", "domain_save_ns": "inherent", "extent_check_ns": "inherent",
                   "thread_save_ns": "inherent", "memcpy_ns": "inherent", "verify_extent_ns": "diagnostic",
                   "hash_ns": "diagnostic", "log_ns": "diagnostic"},
    "restore": {"validation_ns": "inherent", "memcpy_ns": "inherent", "zero_ns": "inherent", "domain_restore_ns": "inherent",
                "thread_rewind_ns": "inherent", "verify_park_ns": "verification", "verify_domain_ns": "verification",
                "marker_ns": "diagnostic", "verify_hash_ns": "diagnostic", "log_ns": "diagnostic"},
    "verify": {"domain_ns": "diagnostic", "hash_ns": "diagnostic", "park_ns": "diagnostic"},
}
FRAME_FIELDS = {"frame": ("gap_before_ns", "admit_to_complete_ns"),
                "settle": ("request_to_settle_ns", "admit_to_settle_ns", "complete_to_settle_ns", "render_ns", "render_hidden_ns",
                           "frontier_hook_ns", "observer_ns")}


class Invalid(Exception):
    pass


def u64(value):
    return type(value) is int and 0 <= value <= U64_MAX


def load(path):
    try:
        data = Path(path).read_bytes()
    except OSError as error:
        raise Invalid(f"cannot read {path}: {error}") from error
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as error:
        raise Invalid(f"{path} is not UTF-8: {error}") from error
    if not text.endswith("\n") or "\r" in text:
        raise Invalid("lines must end with a bare LF (and the file with one)")
    lines = []
    for number, raw in enumerate(text.split("\n")[:-1], 1):
        try:
            value = json.loads(raw)
        except ValueError as error:
            raise Invalid(f"line {number} is not JSON: {error}") from error
        if not isinstance(value, dict) or not isinstance(value.get("type"), str):
            raise Invalid(f"line {number} is not a typed JSON object")
        lines.append((number, value))
    return lines


def validate(lines):
    if len(lines) < 2:
        raise Invalid("a timing file has at least a header and a footer")
    number, header = lines[0]
    if set(header) != HEADER_KEYS or header["type"] != "header" or header["format"] != "sk2-checkpoint-timing" or \
            type(header["version"]) is not int or header["version"] not in VERSIONS or header["clock"] != "steady_clock_ns" or \
            any(type(header[key]) is not bool for key in ("lean", "trace", "verify_extent")):
        raise Invalid("line 1 is not a version 1 or 2 sk2-checkpoint-timing header")
    schemas = dict(SCHEMAS)
    if header["version"] == 2:
        schemas.update(SCHEMAS_V2)
    number, footer = lines[-1]
    if set(footer) != {"type", "lines"} or footer["type"] != "end" or not u64(footer["lines"]):
        raise Invalid(f"line {number} is not the end footer")
    body = lines[1:-1]
    if footer["lines"] != len(body):
        raise Invalid(f"the footer counts {footer['lines']} lines, the file has {len(body)}")
    operation = 0
    for number, line in body:
        kind = line["type"]
        if kind not in schemas:
            raise Invalid(f"line {number}: unknown type {kind!r}")
        if set(line) != set(schemas[kind]):
            raise Invalid(f"line {number}: keys of a {kind} line are not exactly {sorted(schemas[kind])}")
        for key in schemas[kind]:
            if key in ("type", "result", "lean", "threads"):
                continue
            if key == "hidden":
                if type(line[key]) is not bool:
                    raise Invalid(f"line {number}: hidden must be a boolean")
                continue
            if not u64(line[key]):
                raise Invalid(f"line {number}: {key} must be an unsigned 64-bit integer")
        if kind in RESULTS:
            operation += 1
            if line["op"] != operation:
                raise Invalid(f"line {number}: operation number {line['op']}, expected {operation}")
            if line["result"] not in RESULTS[kind]:
                raise Invalid(f"line {number}: result {line['result']!r} is not valid for {kind}")
            if line["lean"] is not header["lean"]:
                raise Invalid(f"line {number}: lean differs from the header")
            if sum(line[key] for key in PHASES[kind]) > line["total_ns"]:
                raise Invalid(f"line {number}: the phases exceed total_ns")
        if kind == "restore":
            threads = line["threads"]
            if not isinstance(threads, list) or any(
                    not isinstance(item, dict) or set(item) != {"id", "ns"} or type(item["id"]) is not int or
                    not u64(item["ns"]) for item in threads):
                raise Invalid(f"line {number}: threads must be a list of {{id, ns}}")
            if sum(item["ns"] for item in threads) > line["thread_rewind_ns"]:
                raise Invalid(f"line {number}: per-thread rewind times exceed thread_rewind_ns")
        if kind == "settle":
            if line["frames"] == 0 or line["admit_to_settle_ns"] < line["complete_to_settle_ns"]:
                raise Invalid(f"line {number}: a settle line needs frames > 0 and admit_to_settle_ns >= complete_to_settle_ns")
            if header["version"] == 2 and line["hidden_frames"] + line["visible_frames"] != line["frames"]:
                raise Invalid(f"line {number}: hidden_frames + visible_frames must equal frames")
    return header, [line for _, line in body]


def percentile(values, fraction):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(fraction * len(ordered)) - 1)]


def stats(values):
    return {"count": len(values), "median_ms": statistics.median(values) / 1e6, "p95_ms": percentile(values, 0.95) / 1e6,
            "max_ms": max(values) / 1e6}


def summarise(header, body):
    result = {"header": header, "operations": {}, "frames": {}}
    for kind in ("checkpoint", "restore"):
        done = [line for line in body if line["type"] == kind and line["result"] == RESULTS[kind][0]]
        refused = [line for line in body if line["type"] == kind and line["result"] == "refused"]
        entry = {"count": len(done), "refused": len(refused)}
        if done:
            entry["total"] = stats([line["total_ns"] for line in done])
            entry["inherent"] = stats([sum(line[key] for key, cls in PHASES[kind].items() if cls == "inherent") for line in done])
            entry["phases"] = {key: dict(stats([line[key] for line in done]), **{"class": cls})
                               for key, cls in PHASES[kind].items()}
            entry["memcpy_bytes"] = stats_bytes([line["memcpy_bytes"] for line in done])
            if kind == "restore":
                entry["zero_bytes"] = stats_bytes([line["zero_bytes"] for line in done])
                per_thread = {}
                for line in done:
                    for item in line["threads"]:
                        per_thread.setdefault(item["id"], []).append(item["ns"])
                entry["threads"] = {str(key): stats(values) for key, values in sorted(per_thread.items())}
        result["operations"][kind] = entry
    verified = [line for line in body if line["type"] == "verify"]
    if verified:
        result["operations"]["verify"] = {"count": len(verified), "total": stats([line["total_ns"] for line in verified])}
    for kind, fields in FRAME_FIELDS.items():
        lines = [line for line in body if line["type"] == kind]
        if lines:
            result["frames"][kind] = {"count": len(lines), **{field: stats([line[field] for line in lines]) for field in fields
                                                              if field in lines[0]}}
            if kind == "settle":
                result["frames"][kind]["multi_frame_settles"] = sum(1 for line in lines if line["frames"] > 1)
    if header["version"] == 2:
        result["modes"] = summarise_modes(body)
    return result


def summarise_modes(body):
    """Version 2: frame lines split by their mode, settle lines grouped by the modes they cover."""
    modes = {}
    for name, hidden in (("hidden", True), ("visible", False)):
        lines = [line for line in body if line["type"] == "frame" and line["hidden"] is hidden]
        if lines:
            modes[f"frame_{name}"] = {"count": len(lines), "gap_before_ns": stats([line["gap_before_ns"] for line in lines]),
                                      "admit_to_complete_ns": stats([line["admit_to_complete_ns"] for line in lines])}
    settles = [line for line in body if line["type"] == "settle"]
    groups = {"all_hidden": [line for line in settles if line["visible_frames"] == 0],
              "all_visible": [line for line in settles if line["hidden_frames"] == 0],
              "mixed": [line for line in settles if line["hidden_frames"] and line["visible_frames"]]}
    for name, lines in groups.items():
        if not lines:
            continue
        modes[f"settle_{name}"] = {
            "count": len(lines), "frames": sum(line["frames"] for line in lines),
            "request_to_settle_per_frame_ns": stats([line["request_to_settle_ns"] / line["frames"] for line in lines]),
            "render_per_frame_ns": stats([line["render_ns"] / line["frames"] for line in lines]),
            "render_hidden_per_frame_ns": stats([line["render_hidden_ns"] / line["frames"] for line in lines]),
            "skipped_display_lists": sum(line["skipped_display_lists"] for line in lines),
            "skipped_screen_updates": sum(line["skipped_screen_updates"] for line in lines),
            "render_calls": sum(line["render_calls"] for line in lines),
            "render_hidden_calls": sum(line["render_hidden_calls"] for line in lines)}
    return modes


def stats_bytes(values):
    return {"count": len(values), "median": statistics.median(values), "max": max(values)}


def render(summary):
    header = summary["header"]
    out = [f"lean={header['lean']} trace={header['trace']} verify_extent={header['verify_extent']}"]
    for kind, entry in summary["operations"].items():
        out.append(f"{kind}: {entry['count']} done" + (f", {entry['refused']} refused" if "refused" in entry else ""))
        if "total" in entry:
            line = entry["total"]
            out.append(f"  total            median {line['median_ms']:9.3f} ms  p95 {line['p95_ms']:9.3f}  max {line['max_ms']:9.3f}")
        if "inherent" in entry:
            line = entry["inherent"]
            out.append(f"  inherent (sum)   median {line['median_ms']:9.3f} ms  p95 {line['p95_ms']:9.3f}  max {line['max_ms']:9.3f}")
            for key, line in entry["phases"].items():
                out.append(f"  {key:<16} median {line['median_ms']:9.3f} ms  p95 {line['p95_ms']:9.3f}  max {line['max_ms']:9.3f}  [{line['class']}]")
            out.append(f"  memcpy_bytes     median {entry['memcpy_bytes']['median']:.0f}  max {entry['memcpy_bytes']['max']}")
            if "threads" in entry:
                for thread, line in entry["threads"].items():
                    out.append(f"  thread {thread:<9} median {line['median_ms']:9.3f} ms  p95 {line['p95_ms']:9.3f}  max {line['max_ms']:9.3f}")
        if kind == "verify":
            line = entry["total"]
            out.append(f"  total            median {line['median_ms']:9.3f} ms  p95 {line['p95_ms']:9.3f}  max {line['max_ms']:9.3f}")
    for kind, entry in summary["frames"].items():
        out.append(f"{kind}: {entry['count']} lines" + (f" ({entry['multi_frame_settles']} cover several frames)" if "multi_frame_settles" in entry else ""))
        for key, line in entry.items():
            if isinstance(line, dict):
                out.append(f"  {key:<20} median {line['median_ms']:9.3f} ms  p95 {line['p95_ms']:9.3f}  max {line['max_ms']:9.3f}")
    for name, entry in summary.get("modes", {}).items():
        if name.startswith("frame_"):
            out.append(f"{name}: {entry['count']} frames")
            for key in ("gap_before_ns", "admit_to_complete_ns"):
                line = entry[key]
                out.append(f"  {key:<30} median {line['median_ms']:9.3f} ms  p95 {line['p95_ms']:9.3f}  max {line['max_ms']:9.3f}")
        else:
            out.append(f"{name}: {entry['count']} settles, {entry['frames']} frames; draws {entry['render_calls']}, "
                       f"drawn-anyway {entry['render_hidden_calls']}, skipped lists {entry['skipped_display_lists']}, "
                       f"skipped screen updates {entry['skipped_screen_updates']}")
            for key in ("request_to_settle_per_frame_ns", "render_per_frame_ns", "render_hidden_per_frame_ns"):
                line = entry[key]
                out.append(f"  {key:<30} median {line['median_ms']:9.3f} ms  p95 {line['p95_ms']:9.3f}  max {line['max_ms']:9.3f}")
    return "\n".join(out)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("file", type=Path)
    parser.add_argument("--json", action="store_true", help="print the summary as one JSON object")
    args = parser.parse_args(argv)
    try:
        header, body = validate(load(args.file))
    except Invalid as error:
        print(f"invalid: {error}", file=sys.stderr)
        return 2
    summary = summarise(header, body)
    print(json.dumps(summary, sort_keys=True) if args.json else render(summary))
    return 0


if __name__ == "__main__":
    sys.exit(main())
