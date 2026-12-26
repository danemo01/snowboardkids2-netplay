#!/usr/bin/env python3
"""Compare the committed branch of a corrected re-simulation run (COR) with a straight reference run (REF) (Gate H).

Both runs play the same input tape. REF never checkpoints/restores (checkpoint markers are allowed and ignored; a
restore marker is exit 2). COR checkpoints at a paused frontier, plays frames with a deliberately wrong (mispredicted)
input (the ABANDONED pass), restores, replays them with the correct input (the corrected branch) and continues; this may
repeat, with several restores per checkpoint and several checkpoints (nested ones included).

Inputs: SK2_CHECKPOINT_TRACE files (see compare-restore.py; its strict loader is reused) and, with --determinism, two
version 6 SK2_DETERMINISM_LOG files with audits (frontier/checkpoint/restore records; older logs are refused).

Committed history of a trace. Frontier lines are kept in order. A restore marker (c, v) must equal a checkpoint marker
seen earlier whose checkpoint was not itself abandoned by an earlier restore (checkpoints with completed > c are forgotten
by a restore to c), and the kept history must hold the frontier with completed == c. Every kept frontier with completed >
c is dropped and becomes that restore's ABANDONED pass (in order). The forced frontier line right after the restore marker
must equal the kept frontier c in every compared field (else exit 1, "restored frontier differs from its checkpoint") and
is not appended. The kept completed values strictly increase.

Determinism log. The committed record stream is built the same way: a checkpoint record remembers the stream length; a
restore record to key K truncates the stream to the length remembered by the checkpoint record with that key, the
dropped records are the abandoned pass, and the restored-frontier record that must follow is dropped. The boundary
record sequence (frontier/checkpoint/restore, completed, logical_vis) of each log must equal the same run's trace
sequence (exit 2 otherwise). Both committed streams are cut at frontier records; a slice (a -> b) present in BOTH runs
(same start and end key) must hold equal record counts and records equal by logical identity with compare-restore.py's
logical_view, counters (request/os_call/tick/race) compared BY VALUE; seq, correlation and drain are never compared.

Frontier fields compared: logical_vis, rdram_hash (first differing 64 KiB chunk), the 128 chunk hashes, every domain
digest (same domain names), park_digest. Frontiers/slices present in only one run are INFO.

Non-vacuity is about STATE: an abandoned pass counts as diverged only if at least one of its frontiers differs from REF
at the same completed. With --determinism the first applied-input difference (input_before/input_after at the same
frame) is reported as INFO but never counts: a wrong input that changes no state proves nothing. If no abandoned pass of
the whole file diverged the test is VACUOUS (exit 1) unless --allow-identical-abandoned.

Coverage (exit 2 if missing): COR has at least one restore; at least one common frontier with completed > the last
restore's checkpoint completed; at least one common frontier inside every non-empty corrected window (c, max completed
of that restore's abandoned pass]; with --determinism at least one compared slice starting at completed >= the last
restore's.

Straight mode (--straight): compares TWO STRAIGHT runs (e.g. normally rendered versus frames not rendered). Neither
trace nor determinism log may contain a restore marker/record (exit 2 naming the file); checkpoint markers are allowed
and ignored. Every frontier with a `completed` in both traces is compared in the fields above (first difference: exit 1,
"DIFFERENCE: frontier completed=..."); frontiers only in one run are INFO (step granularity may differ). With
--determinism every slice present in both streams is compared exactly as above; slices only in one run are INFO.
Coverage (exit 2): at least one common frontier (at least N with --require-common N, default 1) and, with
--determinism, at least one compared slice. The non-vacuity and corrected-window rules do not apply; --straight is
mutually exclusive with --allow-identical-abandoned (argparse error, exit 2). Success prints "MATCH (straight runs
equal)".

Exit 0: committed branch == reference in the selected fields; 1: a difference (or a vacuous test); 2: invalid input or
nothing to compare."""

import argparse
import importlib.util
from pathlib import Path
import sys

spec = importlib.util.spec_from_file_location("sk2_compare_restore", Path(__file__).with_name("compare-restore.py"))
restore = importlib.util.module_from_spec(spec)
spec.loader.exec_module(restore)

determinism = restore.determinism
Invalid = restore.Invalid
BOUNDARY = ("frontier", "checkpoint", "restore")
INPUTS = ("input_before", "input_after")


class Difference(Exception):
    """A real difference between COR and REF: exit 1 with the message."""


class Restore:
    def __init__(self, key, abandoned):
        self.key, self.abandoned = key, abandoned  # abandoned: frontier records with completed > key[0]


class History:
    def __init__(self, frontiers, restores, sequence):
        self.frontiers, self.restores, self.sequence = frontiers, restores, sequence


def describe(field, left, right, note):
    return f"field={field} REF={left} COR={right}" + (f" ({note})" if note else "")


def committed_trace(items, path, allow_restore):
    kept, checkpoints, restores, sequence, pending = [], set(), [], [], None
    for kind, line, record in items:
        key = (record["completed"], record["logical_vis"])
        sequence.append((record["event"] if kind == "marker" else "frontier", *key))
        if pending is not None:
            if kind != "item":
                raise Invalid(f"trace {path}:{line}: the line after a restore marker must be the restored frontier")
            difference = restore.frontier_difference(pending, record)
            if difference:
                field, left, right, note = difference
                raise Difference(f"restored frontier differs from its checkpoint: trace {path}:{line} completed="
                                 f"{pending['completed']} field={field} checkpoint={left} restored={right}"
                                 + (f" ({note})" if note else ""))
            pending = None
        elif kind == "marker" and record["event"] == "checkpoint":
            checkpoints.add(key)
        elif kind == "marker":
            if not allow_restore:
                raise Invalid(f"trace {path}:{line}: the reference run must not contain a restore marker")
            if key not in checkpoints:
                raise Invalid(f"trace {path}:{line}: restore {key} does not equal a checkpoint marker seen earlier "
                              "(or that checkpoint was abandoned by an earlier restore)")
            if not any(frontier["completed"] == key[0] and frontier["logical_vis"] == key[1] for frontier in kept):
                raise Invalid(f"trace {path}:{line}: restore {key} refers to a frontier that is not in the kept history")
            abandoned = []
            while kept[-1]["completed"] > key[0]:
                abandoned.append(kept.pop())
            abandoned.reverse()
            checkpoints = {entry for entry in checkpoints if entry[0] <= key[0]}
            restores.append(Restore(key, abandoned))
            pending = kept[-1]
        else:
            if kept and record["completed"] <= kept[-1]["completed"]:
                raise Invalid(f"trace {path}:{line}: completed {record['completed']} does not increase (previous "
                              f"{kept[-1]['completed']}) in the committed history")
            kept.append(record)
    if pending is not None:
        raise Invalid(f"trace {path}: the last restore marker has no restored frontier line")
    return History(kept, restores, sequence)


class Stream:
    def __init__(self, records, sequence, abandoned):
        self.records, self.sequence, self.abandoned = records, sequence, abandoned  # abandoned: [(count, inputs)]


def committed_stream(path, allow_restore):
    records, checkpoints, abandoned, sequence, pending, last = [], {}, [], [], None, None
    try:
        with Path(path).open("r", encoding="utf-8", newline="") as stream:
            reader = determinism.TraceReader(stream, path, None, markers=True)
            if reader.audit is None:
                raise ValueError("a determinism log with audits is required")
            while True:
                record = reader.next_record()
                if record is None:
                    break
                kind = record["type"]
                if kind == "event":
                    continue
                if kind not in BOUNDARY:
                    records.append(record)
                    continue
                key = (record["completed"], record["logical_vis"])
                sequence.append((kind, *key))
                if pending is not None:
                    pending = None  # the reader guarantees: a frontier record with the restore's key
                elif kind == "checkpoint":
                    checkpoints[key] = len(records)
                elif kind == "restore":
                    if not allow_restore:
                        raise ValueError("the reference log must not contain a restore record")
                    if key not in checkpoints:
                        raise ValueError(f"restore record {key} does not equal a checkpoint record of the committed "
                                         "history")
                    position = checkpoints[key]
                    dropped = records[position:]
                    del records[position:]
                    checkpoints = {entry: at for entry, at in checkpoints.items() if at <= position}
                    abandoned.append((sum(item["type"] not in BOUNDARY for item in dropped),
                                      [item for item in dropped if item["type"] in INPUTS]))
                    last = next(((item["completed"], item["logical_vis"]) for item in reversed(records)
                                 if item["type"] == "frontier"), None)
                    pending = key
                else:
                    if last is not None and key[0] <= last[0]:
                        raise ValueError(f"frontier record completed {key[0]} does not increase (previous {last[0]}) "
                                         "in the committed stream")
                    last = key
                    records.append(record)
    except (OSError, ValueError) as error:
        raise Invalid(f"determinism log {path}: {error}") from error
    if pending is not None:
        raise Invalid(f"determinism log {path}: the last restore record has no restored frontier record")
    return Stream(records, sequence, abandoned)


def slices(records):
    result, last, current = {}, None, []
    for record in records:
        if record["type"] == "frontier":
            key = (record["completed"], record["logical_vis"])
            if last is not None:
                result[(last, key)] = current
            last, current = key, []
        else:
            current.append(record)
    return result


def input_difference(abandoned_inputs, reference):
    """(compared, first difference text or None) of an abandoned pass's input records against REF's."""
    compared, first = 0, None
    for record in abandoned_inputs:
        other = reference.get((record["type"], record["frame"]))
        if other is None:
            continue
        compared += 1
        view = restore.logical_view(record, False)
        if first is None:
            for field in sorted(view):
                if view[field] != other[field]:
                    first = f"frame {record['frame']} {record['type']} field={field} REF={other[field]} COR={view[field]}"
                    break
    return compared, first


def run(ref_trace, cor_trace, determinism_paths=None, allow_identical=False):
    ref = committed_trace(restore.load_trace(ref_trace), ref_trace, False)
    cor = committed_trace(restore.load_trace(cor_trace), cor_trace, True)
    if not cor.restores:
        raise Invalid(f"COR trace {cor_trace} contains no restore marker: nothing to prove")
    ref_det = cor_det = None
    if determinism_paths is not None:
        ref_det = committed_stream(determinism_paths[0], False)
        cor_det = committed_stream(determinism_paths[1], True)
        for label, path, stream, history in (("REF", determinism_paths[0], ref_det, ref),
                                             ("COR", determinism_paths[1], cor_det, cor)):
            trace_path = ref_trace if label == "REF" else cor_trace
            if stream.sequence != history.sequence:
                raise Invalid(f"{label} determinism log {path} boundary records differ from the trace's frontier/"
                              f"marker lines of {trace_path} ({len(stream.sequence)} vs {len(history.sequence)}; kind, "
                              "completed and logical_vis must agree in order)")
    ref_by = {frontier["completed"]: frontier for frontier in ref.frontiers}
    cor_by = {frontier["completed"]: frontier for frontier in cor.frontiers}
    ref_inputs = {}
    if ref_det is not None:
        for record in ref_det.records:
            if record["type"] in INPUTS:
                ref_inputs.setdefault((record["type"], record["frame"]), restore.logical_view(record, False))

    diverged = 0
    for index, item in enumerate(cor.restores, 1):
        compared = differ = 0
        first = None
        for frontier in item.abandoned:
            other = ref_by.get(frontier["completed"])
            if other is None:
                continue
            compared += 1
            difference = restore.frontier_difference(other, frontier)
            if difference:
                differ += 1
                first = first or (frontier["completed"], difference)
        text = (f"INFO restore {index} to completed={item.key[0]}: abandoned pass {len(item.abandoned)} frontier(s); "
                f"{compared} compared with REF, {differ} differ")
        if first:
            text += f"; first at completed={first[0]} {describe(*first[1])}"
        diverges = differ > 0
        input_differs = False
        if cor_det is not None:
            count, inputs = cor_det.abandoned[index - 1]
            input_compared, input_first = input_difference(inputs, ref_inputs)
            text += (f"; {count} abandoned determinism record(s), {input_compared} applied-input record(s) compared; "
                     + (f"first applied-input difference: {input_first}" if input_first else "no applied-input difference"))
            input_differs = input_first is not None
        diverged += diverges
        if diverges:
            print(text)
        elif input_differs:
            print(text + " [input differed, state identical: does not count as divergence]")
        else:
            print(text + " [identical to REF: control case]")

    common = sorted(set(ref_by) & set(cor_by))
    print(f"INFO frontiers: {len(ref_by)} REF, {len(cor_by)} COR committed, {len(common)} common, "
          f"{len(ref_by) - len(common)} only in REF, {len(cor_by) - len(common)} only in COR")
    for completed in common:
        difference = restore.frontier_difference(ref_by[completed], cor_by[completed])
        if difference:
            print(f"DIFFERENCE: committed frontier completed={completed} {describe(*difference)}")
            return 1
    for index, item in enumerate(cor.restores, 1):
        if item.abandoned:
            top = max(frontier["completed"] for frontier in item.abandoned)
            if not any(item.key[0] < completed <= top for completed in common):
                raise Invalid(f"no common frontier inside the corrected window ({item.key[0]}, {top}] of restore "
                              f"{index}: the correction is not proven")
        else:
            print(f"INFO restore {index}: empty abandoned pass, no corrected window to check")
    last = cor.restores[-1].key[0]
    if not any(completed > last for completed in common):
        raise Invalid(f"no common frontier after the last restore (completed > {last}): the correction is not proven")

    slice_count = record_count = 0
    if cor_det is not None:
        ref_slices, cor_slices = slices(ref_det.records), slices(cor_det.records)
        after = 0
        for key, right in cor_slices.items():
            left = ref_slices.get(key)
            if left is None:
                continue
            for position, (x, y) in enumerate(zip(left, right)):
                difference = restore.record_difference(x, y, False)
                if difference:
                    field, a, b, note = difference
                    print(f"DIFFERENCE: slice {key[0][0]} -> {key[1][0]} record {position} "
                          f"{restore.describe_record(x)} {describe(field, a, b, note)}")
                    return 1
            if len(left) != len(right):
                longer = left if len(left) > len(right) else right
                print(f"DIFFERENCE: slice {key[0][0]} -> {key[1][0]} record {min(len(left), len(right))} "
                      f"{restore.describe_record(longer[min(len(left), len(right))])} "
                      f"{describe('record count', len(left), len(right), 'the slice holds a different number of records')}")
                return 1
            slice_count += 1
            record_count += len(left)
            after += key[0][0] >= last
        only_ref, only_cor = len(ref_slices) - slice_count, len(cor_slices) - slice_count
        print(f"INFO slices: {len(ref_slices)} REF, {len(cor_slices)} COR committed, {slice_count} compared, "
              f"{only_ref} only in REF, {only_cor} only in COR")
        if after == 0:
            raise Invalid(f"no compared determinism slice after the last restore (start completed >= {last})")
    if diverged == 0 and not allow_identical:
        print("VACUOUS TEST: no abandoned pass differs from the reference anywhere (the misprediction equalled the "
              "truth or was never applied); nothing proves the restore corrected anything. Use "
              "--allow-identical-abandoned only for a deliberate control run.")
        return 1
    print(f"MATCH (committed branch == reference): {len(common)} frontiers, {slice_count} slices, {record_count} "
          f"determinism records; {len(cor.restores)} abandoned passes, {diverged} of them diverged from the reference; "
          "selected fields only, not proof of full determinism.")
    return 0


def slice_difference(key, left, right):
    """First difference text between two committed slices with the same key, or None."""
    for position, (x, y) in enumerate(zip(left, right)):
        difference = restore.record_difference(x, y, False)
        if difference:
            field, a, b, note = difference
            return (f"slice {key[0][0]} -> {key[1][0]} record {position} "
                    f"{restore.describe_record(x)} {describe(field, a, b, note)}")
    if len(left) != len(right):
        shorter = min(len(left), len(right))
        longer = left if len(left) > len(right) else right
        return (f"slice {key[0][0]} -> {key[1][0]} record {shorter} {restore.describe_record(longer[shorter])} "
                f"{describe('record count', len(left), len(right), 'the slice holds a different number of records')}")
    return None


def run_straight(ref_trace, other_trace, determinism_paths=None, require_common=1):
    """Compare two straight runs (no restore in either): every common frontier and, with logs, every common slice."""
    ref = committed_trace(restore.load_trace(ref_trace), ref_trace, False)
    other = committed_trace(restore.load_trace(other_trace), other_trace, False)
    ref_det = other_det = None
    if determinism_paths is not None:
        ref_det = committed_stream(determinism_paths[0], False)
        other_det = committed_stream(determinism_paths[1], False)
        for label, path, stream, history, trace_path in (("REF", determinism_paths[0], ref_det, ref, ref_trace),
                                                         ("COR", determinism_paths[1], other_det, other, other_trace)):
            if stream.sequence != history.sequence:
                raise Invalid(f"{label} determinism log {path} boundary records differ from the trace's frontier/"
                              f"marker lines of {trace_path} ({len(stream.sequence)} vs {len(history.sequence)}; kind, "
                              "completed and logical_vis must agree in order)")
    ref_by = {frontier["completed"]: frontier for frontier in ref.frontiers}
    other_by = {frontier["completed"]: frontier for frontier in other.frontiers}
    common = sorted(set(ref_by) & set(other_by))
    print(f"INFO frontiers: {len(ref_by)} REF, {len(other_by)} COR committed, {len(common)} common, "
          f"{len(ref_by) - len(common)} only in REF, {len(other_by) - len(common)} only in COR")
    for completed in common:
        difference = restore.frontier_difference(ref_by[completed], other_by[completed])
        if difference:
            print(f"DIFFERENCE: frontier completed={completed} {describe(*difference)}")
            return 1
    slice_count = record_count = 0
    if other_det is not None:
        ref_slices, other_slices = slices(ref_det.records), slices(other_det.records)
        for key, right in other_slices.items():
            left = ref_slices.get(key)
            if left is None:
                continue
            difference = slice_difference(key, left, right)
            if difference:
                print(f"DIFFERENCE: {difference}")
                return 1
            slice_count += 1
            record_count += len(left)
        print(f"INFO slices: {len(ref_slices)} REF, {len(other_slices)} COR committed, {slice_count} compared, "
              f"{len(ref_slices) - slice_count} only in REF, {len(other_slices) - slice_count} only in COR")
        if slice_count == 0:
            raise Invalid("no common determinism slice to compare")
    if not common:
        raise Invalid("no common frontier to compare")
    if len(common) < require_common:
        raise Invalid(f"only {len(common)} common frontier(s) compared, --require-common demands {require_common}")
    print(f"MATCH (straight runs equal): {len(common)} frontiers, {slice_count} slices, {record_count} determinism "
          "records; selected fields only, not proof of full determinism.")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("ref_trace", metavar="REF_TRACE", help="SK2_CHECKPOINT_TRACE of the straight run")
    parser.add_argument("cor_trace", metavar="COR_TRACE", help="SK2_CHECKPOINT_TRACE of the corrected run")
    parser.add_argument("--determinism", nargs=2, metavar=("REF_DET", "COR_DET"),
                        help="SK2_DETERMINISM_LOG (version 6) of the reference and of the corrected run")
    parser.add_argument("--allow-identical-abandoned", action="store_true",
                        help="do not fail when no abandoned pass differs from the reference (control runs)")
    parser.add_argument("--straight", action="store_true",
                        help="compare two STRAIGHT runs (no restore marker/record in either; see the module docstring)")
    parser.add_argument("--require-common", type=int, default=1, metavar="N",
                        help="with --straight: exit 2 if fewer than N common frontiers were compared (default 1)")
    args = parser.parse_args(argv)
    if args.straight and args.allow_identical_abandoned:
        parser.error("--straight cannot be combined with --allow-identical-abandoned")
    try:
        if args.straight:
            return run_straight(args.ref_trace, args.cor_trace, args.determinism, args.require_common)
        return run(args.ref_trace, args.cor_trace, args.determinism, args.allow_identical_abandoned)
    except Difference as error:
        print(f"DIFFERENCE: {error}")
        return 1
    except Invalid as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
