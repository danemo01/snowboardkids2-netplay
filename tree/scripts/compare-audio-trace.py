#!/usr/bin/env python3
"""Compare the audio a rollback session committed with the audio of a straight replay (audio stage A3, test T3).

Input: two SK2_AUDIO_TRACE files. The runtime writes one line per guest audio buffer at the moment the game hands it over
(osAiSetNextBuffer), after a header line:

    {"format":"sk2-audio-trace","version":1}
    {"pass":0,"from":0,"completed":12,"vis":25,"rate":22050,"bytes":1472,"fnv":"0123456789abcdef","muted":false}

`completed` is the number of frames completed when the buffer was queued: the buffer belongs to the frame that starts at
that frontier. `pass` counts the restores before the line and `from` is the frontier the last restore went back to (0, 0
before the first). `fnv` is the 64-bit FNV-1a hash of the buffer's bytes as the host holds them, `muted` says that the
buffer was not given to the audio device, `vis` and `rate` are the logical VI count and the guest sample rate.

A pass simulates consecutive frames, so the frames of pass P are `from .. last line of P`. The COMMITTED buffers of a frame
are those of the LAST pass that contains it (a frame of that range without a line has no buffers). REF is a straight
replay of the session's committed tape: it has no restore, so its buffers are the reference for every frame. A frame
without a buffer in both runs (the frames before the game starts its audio) is not counted.

Default mode (REF RUN). For every frame committed by RUN that REF reached: the same number of buffers, and for each
buffer the same bytes, rate and hash, in order. First difference: exit 1 ("DIFFERENCE: frame ..."). Unless
--no-mute-check, RUN must also follow the session's rule "every frame is heard once, at its first simulation": the lines
of a frame's first simulation are all unmuted, the lines of every re-simulation are all muted (exit 1 otherwise).
REF's own `muted` flags are ignored (a replay stepped with hidden frames mutes them).
INFO lines report the frames only one file has and the frames that were HEARD differently from what was committed (the
first simulation's buffers differ from the committed ones): a wrong or late sound the players could hear. That is
expected with prediction and never a difference.

--straight: RUN is a straight run too (two replays, two machines, hidden versus visible). Neither file may contain a
restore; every frame both have is compared as above; `muted` is ignored in both.

--check FILE: validate one file and print what it holds.

Coverage (exit 2): at least --require-common N frames (default 1) must be compared; with --require-restore RUN must
contain at least one restore (a session without a rollback proves nothing about re-simulated audio).

Exit 0: equal; 1: a difference; 2: invalid input or nothing to compare."""

import argparse
import json
import re
import sys

FIELDS = {"pass": int, "from": int, "completed": int, "vis": int, "rate": int, "bytes": int, "fnv": str, "muted": bool}
HASH = re.compile(r"[0-9a-f]{16}\Z")


class TraceError(Exception):
    pass


def load(path):
    """The lines of a trace as dicts, strictly validated."""
    try:
        with open(path, "r", encoding="utf-8") as handle:
            text = handle.read()
    except OSError as error:
        raise TraceError(f"{path}: {error.strerror or error}") from None
    except UnicodeDecodeError:
        raise TraceError(f"{path}: not UTF-8 text") from None
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    else:
        raise TraceError(f"{path}: the last line is not terminated (the run was cut off while writing)")
    if not lines:
        raise TraceError(f"{path}: empty file")
    entries = []
    last_pass, last_completed, highest = 0, -1, -1
    for number, line in enumerate(lines, 1):
        try:
            record = json.loads(line)
        except json.JSONDecodeError as error:
            raise TraceError(f"{path}:{number}: not JSON ({error.msg})") from None
        if not isinstance(record, dict):
            raise TraceError(f"{path}:{number}: not a JSON object")
        if number == 1:
            if record != {"format": "sk2-audio-trace", "version": 1}:
                raise TraceError(f"{path}:1: not an sk2-audio-trace version 1 header")
            continue
        if set(record) != set(FIELDS):
            raise TraceError(f"{path}:{number}: fields must be exactly {', '.join(FIELDS)}")
        for name, kind in FIELDS.items():
            value = record[name]
            if type(value) is not kind:
                raise TraceError(f"{path}:{number}: {name} must be {'true or false' if kind is bool else 'a string' if kind is str else 'an integer'}")
            if kind is int and value < 0:
                raise TraceError(f"{path}:{number}: {name} must not be negative")
        if not HASH.match(record["fnv"]):
            raise TraceError(f"{path}:{number}: fnv must be 16 lowercase hex digits")
        if record["bytes"] == 0 or record["bytes"] % 2:
            raise TraceError(f"{path}:{number}: bytes must be a positive even number")
        if record["rate"] == 0:
            raise TraceError(f"{path}:{number}: rate must not be 0")
        if record["pass"] < last_pass:
            raise TraceError(f"{path}:{number}: pass goes backwards")
        if record["pass"] == 0 and record["from"] != 0:
            raise TraceError(f"{path}:{number}: pass 0 starts at frontier 0")
        if record["completed"] < record["from"]:
            raise TraceError(f"{path}:{number}: completed lies before the frontier the pass was restored to")
        if record["pass"] == last_pass:
            if record["completed"] < last_completed:
                raise TraceError(f"{path}:{number}: completed goes backwards without a restore")
            if entries and record["from"] != entries[-1]["from"]:
                raise TraceError(f"{path}:{number}: one pass has two restore frontiers")
        elif record["from"] > highest + 1:
            raise TraceError(f"{path}:{number}: a restore to frontier {record['from']}, which was never reached")
        last_pass, last_completed = record["pass"], record["completed"]
        highest = max(highest, last_completed)
        record["line"] = number
        entries.append(record)
    return entries


class Trace:
    """Passes of a trace: for each, the frames it simulated with their buffers."""

    def __init__(self, path):
        self.path = path
        self.entries = load(path)
        # [{"pass": P, "first": frame, "last": frame, "frames": {frame: [entries]}}]. A pass after a restore starts at the
        # restore frontier; pass 0 starts where the audio starts (the frames before the first buffer have none in any run).
        self.passes = []
        for entry in self.entries:
            if not self.passes or self.passes[-1]["pass"] != entry["pass"]:
                first = entry["from"] if entry["pass"] else entry["completed"]
                self.passes.append({"pass": entry["pass"], "first": first, "last": entry["completed"], "frames": {}})
            current = self.passes[-1]
            current["last"] = entry["completed"]
            current["frames"].setdefault(entry["completed"], []).append(entry)
        self.restores = sum(1 for item in self.passes if item["pass"] != 0)

    def committed(self):
        """{frame: (pass number, buffers)} of the last pass that contains each frame."""
        result = {}
        for item in self.passes:
            for frame in range(item["first"], item["last"] + 1):
                result[frame] = (item["pass"], item["frames"].get(frame, []))
        return result

    def first_simulations(self):
        """{frame: buffers} of the first pass that contains each frame (what was heard)."""
        result = {}
        for item in self.passes:
            for frame, buffers in item["frames"].items():
                result.setdefault(frame, buffers)
        return result

    def mute_violation(self):
        """The first line that breaks "heard once, at the first simulation", as text, or None."""
        reached = -1
        for item in self.passes:
            for frame in sorted(item["frames"]):
                forward = frame > reached
                for entry in item["frames"][frame]:
                    if forward and entry["muted"]:
                        return (f"frame {frame} (pass {item['pass']}, line {entry['line']}) is simulated for the first time "
                                "but its audio was muted")
                    if not forward and not entry["muted"]:
                        return (f"frame {frame} (pass {item['pass']}, line {entry['line']}) is a re-simulation "
                                "but its audio was not muted")
            reached = max(reached, item["last"])
        return None


def signature(buffers):
    return [(entry["bytes"], entry["rate"], entry["fnv"]) for entry in buffers]


def first_difference(frame, left, right, left_name, right_name):
    """Text of the first difference between two buffer lists of one frame, or None."""
    for index, (a, b) in enumerate(zip(left, right)):
        for field in ("bytes", "rate", "fnv"):
            if a[field] != b[field]:
                return (f"frame {frame} buffer {index} field={field} {left_name}={a[field]} (line {a['line']}) "
                        f"{right_name}={b[field]} (line {b['line']})")
    if len(left) != len(right):
        return f"frame {frame} buffers {left_name}={len(left)} {right_name}={len(right)}"
    return None


def frame_range(text):
    match = re.fullmatch(r"(\d+):(\d+)", text)
    if not match or int(match.group(1)) > int(match.group(2)):
        raise argparse.ArgumentTypeError("expected FIRST:LAST with FIRST <= LAST")
    return int(match.group(1)), int(match.group(2))


def summary(trace):
    buffers = len(trace.entries)
    size = sum(entry["bytes"] for entry in trace.entries)
    muted = sum(1 for entry in trace.entries if entry["muted"])
    frames = sum(1 for _, committed in trace.committed().values() if committed) # frames whose committed pass has audio
    return f"{frames} frames, {buffers} buffers ({muted} muted), {size} bytes, {trace.restores} restores"


def compare(args):
    reference, run = Trace(args.reference), Trace(args.run)
    if reference.restores:
        raise TraceError(f"{args.reference}: REF contains a restore (pass {reference.passes[1]['pass']}); it must be a straight run")
    if args.straight and run.restores:
        raise TraceError(f"{args.run}: contains a restore (pass {run.passes[1]['pass']}); --straight compares two straight runs")
    if args.require_restore and not run.restores:
        raise TraceError(f"{args.run}: contains no restore, so no re-simulated audio was compared")
    left, right = reference.committed(), run.committed()
    reference_last = reference.passes[0]["last"] if reference.passes else -1
    # A frame without a buffer in both runs (before the game starts its audio) is not a compared frame.
    frames = sorted(frame for frame in right if right[frame][1] or left.get(frame, (0, []))[1])
    if args.frames:
        frames = [frame for frame in frames if args.frames[0] <= frame <= args.frames[1]]
    common = [frame for frame in frames if frame <= reference_last]
    only_run = len(frames) - len(common)
    only_reference = sum(1 for frame in left if frame not in right and (not args.frames or args.frames[0] <= frame <= args.frames[1]))
    if len(common) < args.require_common:
        raise TraceError(f"only {len(common)} frames to compare (required: {args.require_common})")
    if not args.straight and not args.no_mute_check:
        violation = run.mute_violation()
        if violation:
            print(f"DIFFERENCE: {violation}")
            return 1
    buffers = size = 0
    for frame in common:
        ours = right[frame][1]
        theirs = left.get(frame, (0, []))[1]
        difference = first_difference(frame, theirs, ours, "REF", "RUN")
        if difference:
            where = "" if args.straight else f" (committed by pass {right[frame][0]})"
            print(f"DIFFERENCE: {difference}{where}")
            return 1
        buffers += len(ours)
        size += sum(entry["bytes"] for entry in ours)
    if only_run:
        print(f"INFO: {only_run} frames only in RUN (REF ends at frame {reference_last})")
    if only_reference:
        print(f"INFO: {only_reference} frames only in REF")
    if args.straight:
        print(f"MATCH (straight runs equal): {len(common)} frames, {buffers} buffers, {size} bytes")
        return 0
    heard = run.first_simulations()
    resimulated = sum(len(item["frames"]) for item in run.passes) - len(heard)
    different = [frame for frame in common if signature(heard.get(frame, [])) != signature(right[frame][1])]
    if different:
        shown = ", ".join(str(frame) for frame in different[:10]) + (", ..." if len(different) > 10 else "")
        print(f"INFO: {len(different)} frames were heard differently from what was committed (frames {shown})")
    print(f"MATCH (committed audio == reference): {len(common)} frames, {buffers} buffers, {size} bytes; "
          f"{run.restores} restores, {resimulated} re-simulated frames, {len(different)} heard differently")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description="Compare SK2_AUDIO_TRACE files: a session's committed audio against a straight replay.")
    parser.add_argument("reference", metavar="REF", nargs="?", help="trace of the straight replay")
    parser.add_argument("run", metavar="RUN", nargs="?", help="trace of the session (or of a second straight run with --straight)")
    parser.add_argument("--check", metavar="FILE", help="validate one trace and print a summary")
    parser.add_argument("--straight", action="store_true", help="RUN is a straight run too")
    parser.add_argument("--no-mute-check", action="store_true", help="do not check which simulations were muted")
    parser.add_argument("--require-common", type=int, default=1, metavar="N", help="frames that must be compared (default 1)")
    parser.add_argument("--require-restore", action="store_true", help="RUN must contain at least one restore")
    parser.add_argument("--frames", type=frame_range, metavar="FIRST:LAST", help="compare only these frames")
    try:
        args = parser.parse_args(argv)
    except SystemExit as stop:
        return 2 if stop.code else 0
    try:
        if args.check:
            if args.reference or args.run or args.straight:
                raise TraceError("--check takes one file and no other trace")
            trace = Trace(args.check)
            print(f"OK: {summary(trace)}")
            return 0
        if not args.reference or not args.run:
            raise TraceError("two traces are required: REF RUN")
        if args.straight and (args.no_mute_check or args.require_restore):
            raise TraceError("--straight excludes --no-mute-check and --require-restore")
        return compare(args)
    except TraceError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
