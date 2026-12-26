#!/usr/bin/env python3
"""Validate and summarize an SK2_SITE_AUDIT_LOG parked-site audit.

One JSON line per distinct paused frontier of a frame-stepped run (SK2_FRAME_STEP=1): for every registered guest
thread, where it is parked (receive/send/admission wait), the queue it is blocked on, the hook-stamped call site and
whether the RDRAM blocked chain (or the native admission waiter) independently agrees. Diagnostic evidence only: a
sample of the frontiers one run happened to pause at. It is not a checkpoint, a resume proof or a coverage proof.

The whole file is validated before anything is printed. Exit 0: valid, normal quit, at least one frontier and clean
sanity fields; 1: valid but not a clean capture (no frontier, a runtime error in the footer, or a false native sanity
field); 2: invalid (nothing is summarized).

Header version 2 is a log in which an SK2_CHECKPOINT run checkpointed or restored: marker records
{"type":"marker","event":"checkpoint|restore","completed":N,"logical_vis":N} sit between settle records, consume no
settle seq, and a restore marker resets the monotone-frontier baseline (the run legitimately returns to the checkpoint
frontier). Version 1 files never contain a marker.
"""

import argparse
import collections
import json
from pathlib import Path
import sys


FORMAT = "sk2-site-audit"
POLICY = "idle-frontier-v1"
HEADER_KEYS = ("type", "format", "version", "policy", "tick_vram")
MARKER_KEYS = ("type", "event", "completed", "logical_vis")
EVENTS = ("checkpoint", "restore")
SETTLE_KEYS = ("type", "seq", "admitted", "completed", "logical_vis", "logical_ticks", "main_tick",
               "run_queue_empty", "ingress_empty", "polling_zero", "tasks_pending_zero", "threads")
THREAD_KEYS = ("id", "os_thread", "kind", "queue", "args", "site", "site_id", "deep", "verified")
FOOTER_KEYS = ("type", "settles", "records", "error")
SANITY = ("run_queue_empty", "ingress_empty", "polling_zero", "tasks_pending_zero")
KINDS = ("running", "recv", "send", "jam", "admission_waiter", "unknown")
QUEUED = ("recv", "send", "jam")
PARKED = QUEUED + ("admission_waiter",)
TICKS_PER_VI = 781250  # 46.875 MHz / 60 Hz, as the runtime's virtual clock
U16, U32, U64 = (1 << 16) - 1, (1 << 32) - 1, (1 << 64) - 1
I32_MIN, I32_MAX = -(1 << 31), (1 << 31) - 1
AT_REST, TRANSIENT, CONDITIONAL, DEEP = "at-rest", "transient", "conditional", "deep"

# Call-site vram -> (label, category, guest thread id or None). From local analysis of the generated code
# (sk2-parked-thread-map.md); the log itself is the evidence, this table only annotates it. The category is what the
# source analysis predicted for a paused frontier: observing anything but at-rest is a finding.
SITES = {
    0x80070474: ("vi: recv viEventQueue", AT_REST, 4),
    0x800706E0: ("sched: recv schedQueue", AT_REST, 10),
    0x800708F0: ("sched: send SP-done queue", CONDITIONAL, 10),
    0x80070A00: ("display D1: recv displayQueue", AT_REST, 5),
    0x80070A40: ("display D2: recv displayViFrameQueue", AT_REST, 5),
    0x80070A58: ("display D3: send schedQueue", TRANSIENT, 5),
    0x80070A6C: ("display D4: recv displaySpDoneQueue", TRANSIENT, 5),
    0x80070A80: ("display D5: recv dpDoneQueue", TRANSIENT, 5),
    0x80070AA4: ("display D6: send gfxTask->messageQueue", TRANSIENT, 5),
    0x80070B18: ("display D7: recv displayViFrameQueue", AT_REST, 5),
    0x80070938: ("audio: recv audioTaskQueue", AT_REST, 9),
    0x8007094C: ("audio: send schedQueue", TRANSIENT, 9),
    0x80070960: ("audio: recv audioSpDoneQueue", TRANSIENT, 9),
    0x80070974: ("audio: send task->messageQueue", TRANSIENT, 9),
    0x800397F4: ("controller: recv gControllerCommandQueue", AT_REST, 6),
    0x80039938: ("controller: recv gSerialEventQueue", TRANSIENT, 6),
    0x80071044: ("audioManager: recv retraceQueue", AT_REST, 3),
    0x80071098: ("audioManager: recv taskDoneQueue", TRANSIENT, 3),
    0x8003B6E8: ("pi: recv gDmaMsgQueue", AT_REST, 7),
    0x8003B758: ("pi: recv gDmaIoMsgQueue (first)", TRANSIENT, 7),
    0x8003B7E0: ("pi: recv gDmaIoMsgQueue (second)", TRANSIENT, 7),
    0x80057648: ("audioCommand: recv audioCommandQueue", AT_REST, 11),
    0x80057844: ("audioCommand: send audioResultQueue", CONDITIONAL, 11),
    0x8006DB08: ("main A: recv mainMessageQueue", AT_REST, 2),
    0x8006DBB0: ("main B: processControllerInputs admission wait", AT_REST, 2),
    0x800709A4: ("submitAudioTask: send audioTaskQueue", DEEP, None),
}
for _vram, _name in ((0x8003B1E0, "eepromProbe"), (0x8003B310, "eepromRead"), (0x8003B468, "eepromWrite"),
                     (0x8003B58C, "eepromWriteAll"), (0x8003A264, "initControllerPack"),
                     (0x8003A4F0, "controllerPackReadFile"), (0x8003A828, "controllerPackWriteFile"),
                     (0x8003A9B0, "controllerPackListFiles"), (0x8003AAA0, "controllerPackDeleteFile"),
                     (0x8003AB58, "controllerPackDeleteFileFromHeader"), (0x8003AC18, "controllerPackReadStatus")):
    SITES[_vram] = (f"{_name}: send gControllerIoResultQueue", DEEP, 6)


class Invalid(ValueError):
    pass


def reject_constant(value):
    raise ValueError(f"non-JSON numeric constant {value}")


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key {key!r}")
        result[key] = value
    return result


def integer(value, label, low=0, high=U64):
    if type(value) is not int or not low <= value <= high:
        raise ValueError(f"{label} must be an integer in {low}..{high} (booleans are not integers)")
    return value


def flag(value, label):
    if type(value) is not bool:
        raise ValueError(f"{label} must be a boolean")
    return value


def exact_keys(record, keys, label):
    if set(record) != set(keys):
        raise ValueError(f"{label} must contain exactly " + ", ".join(keys))


def read_line(stream, number):
    try:
        line = stream.readline()
    except UnicodeError as error:
        raise Invalid(f"line {number}: invalid UTF-8: {error}") from error
    if not line:
        raise Invalid(f"line {number}: unexpected EOF (missing end footer: the game did not quit normally)")
    if not line.endswith("\n") or line.endswith("\r\n"):
        raise Invalid(f"line {number}: each record must end in a bare LF")
    try:
        record = json.loads(line, object_pairs_hook=unique_object, parse_constant=reject_constant)
    except (ValueError, RecursionError) as error:
        raise Invalid(f"line {number}: invalid JSON: {error}") from error
    if not isinstance(record, dict):
        raise Invalid(f"line {number}: record must be a JSON object")
    return record


def check_header(header):
    exact_keys(header, HEADER_KEYS, "header")
    if header["type"] != "header" or header["format"] != FORMAT:
        raise ValueError(f"expected {FORMAT} header")
    if type(header["version"]) is not int or header["version"] not in (1, 2):
        raise ValueError("unsupported sk2-site-audit version (expected integer 1, or 2 for a log with markers)")
    if header["policy"] != POLICY:
        raise ValueError(f"policy must be {POLICY}")
    integer(header["tick_vram"], "tick_vram", 0, U32)


def check_thread(entry):
    if not isinstance(entry, dict):
        raise ValueError("thread entry must be an object")
    exact_keys(entry, THREAD_KEYS, "thread entry")
    integer(entry["id"], "id", I32_MIN, I32_MAX)
    integer(entry["os_thread"], "os_thread", 1, U32)
    kind = entry["kind"]
    if not isinstance(kind, str) or kind not in KINDS:
        raise ValueError("kind must be one of " + ", ".join(KINDS))
    queue, args, site = entry["queue"], entry["args"], entry["site"]
    if kind in QUEUED:
        integer(queue, "queue", 1, U32)
        if not isinstance(args, list) or len(args) != 3:
            raise ValueError("args must be [r4, r5, r6] for a blocked receive/send")
        for index, value in enumerate(args):
            integer(value, f"args[{index}]", 0, U32)
        if args[0] != queue or args[2] != 1:
            raise ValueError("args must be [queue, r5, OS_MESG_BLOCK=1] for a blocked call")
    elif queue is not None or args is not None:
        raise ValueError("queue and args must be null unless the thread is parked in recv/send/jam")
    if site is not None:
        integer(site, "site", 1, U32)
        if kind not in PARKED:
            raise ValueError("only a parked thread can carry a stamped site")
    if flag(entry["deep"], "deep") and site is None:
        raise ValueError("deep requires a stamped site")
    if kind in PARKED:
        flag(entry["verified"], "verified")
    elif entry["verified"] is not None:
        raise ValueError("verified must be null unless the thread is parked")
    expected = "running" if kind == "running" else f"{site:08X}" if site is not None else \
        f"?{kind}:{queue:08X}" if kind in QUEUED else f"?{kind}"
    if entry["site_id"] != expected:
        raise ValueError(f"site_id must be {expected!r} for this record")


def check_settle(record, seq, previous):
    exact_keys(record, SETTLE_KEYS, "settle record")
    if type(record["seq"]) is not int or record["seq"] != seq:
        raise ValueError(f"noncontiguous seq (expected {seq})")
    frontier = tuple(integer(record[key], key) for key in ("admitted", "completed", "logical_vis"))
    ticks = integer(record["logical_ticks"], "logical_ticks")
    if frontier[0] != frontier[1]:
        raise ValueError("a paused frontier has admitted == completed")
    if ticks != frontier[2] * TICKS_PER_VI:
        raise ValueError(f"logical_ticks must be logical_vis * {TICKS_PER_VI}")
    if previous is not None:
        if frontier == previous:
            raise ValueError("a repeated frontier must not be written again")
        if any(now < before for now, before in zip(frontier, previous)):
            raise ValueError("admitted, completed and logical_vis never decrease")
    integer(record["main_tick"], "main_tick", 0, U16)
    for key in SANITY:
        flag(record[key], key)
    threads = record["threads"]
    if not isinstance(threads, list) or not threads:
        raise ValueError("threads must be a nonempty list")
    for entry in threads:
        check_thread(entry)
    order = [(entry["id"], entry["os_thread"]) for entry in threads]
    if any(later <= earlier for earlier, later in zip(order, order[1:])):
        raise ValueError("threads must be strictly ordered by (id, os_thread)")
    if sum(entry["kind"] == "running" for entry in threads) != 1:
        raise ValueError("exactly one thread (the idle coordinator) must be running")
    return frontier


def check_marker(marker, header, latest, last_checkpoint):
    """Marker record contract; returns the (completed, logical_vis) frontier it names."""
    if header["version"] != 2:
        raise ValueError("marker records require header version 2")
    exact_keys(marker, MARKER_KEYS, "marker record")
    if not isinstance(marker["event"], str) or marker["event"] not in EVENTS:
        raise ValueError("marker event must be one of " + ", ".join(EVENTS))
    frontier = (integer(marker["completed"], "completed"), integer(marker["logical_vis"], "logical_vis"))
    if marker["event"] == "checkpoint":
        if latest is not None and frontier != latest:
            raise ValueError("a checkpoint marker names the paused frontier the log is at")
    elif last_checkpoint is None:
        raise ValueError("a restore marker needs an earlier checkpoint marker")
    elif frontier != last_checkpoint:
        raise ValueError("a restore marker names the frontier of the most recent checkpoint marker")
    return frontier


def check_footer(footer, records):
    exact_keys(footer, FOOTER_KEYS, "end footer")
    if footer["type"] != "end":
        raise ValueError("expected end footer")
    settles = integer(footer["settles"], "settles")
    if type(footer["records"]) is not int or footer["records"] != records:
        raise ValueError(f"footer records {footer['records']!r} does not match {records} settle records")
    if settles < records or (records == 0) != (settles == 0):
        raise ValueError("settles counts every settle event: at least the written records, and zero only with none")
    if not isinstance(footer["error"], str):
        raise ValueError("error must be a string")


def load(path):
    """Validated (header, settle records, footer, marker records); Invalid on the first violation."""
    with path.open(encoding="utf-8", newline="") as stream:
        header = read_line(stream, 1)
        try:
            check_header(header)
        except ValueError as error:
            raise Invalid(f"line 1: {error}") from error
        settles, markers, footer, previous, number = [], [], None, None, 1
        latest = last_checkpoint = floor = None  # newest frontier, last checkpoint's frontier, post-restore floor
        while footer is None:
            number += 1
            record = read_line(stream, number)
            try:
                if record.get("type") == "end":
                    check_footer(record, len(settles))
                    if header["version"] == 2 and not markers:
                        raise ValueError("a version 2 log contains at least one marker")
                    footer = record
                    break
                if record.get("type") == "marker":
                    frontier = check_marker(record, header, latest, last_checkpoint)
                    markers.append(record)
                    if record["event"] == "checkpoint":
                        last_checkpoint = frontier
                    else:  # the run returns to the checkpoint frontier: the monotone baseline restarts there
                        previous, latest, floor = None, frontier, frontier
                    continue
                if record.get("type") != "settle":
                    raise ValueError("expected settle record, marker record or end footer")
                previous = check_settle(record, len(settles), previous)
                if floor is not None and (record["completed"] < floor[0] or record["logical_vis"] < floor[1]):
                    raise ValueError("the first frontier after a restore marker precedes the restored frontier")
                floor, latest = None, (record["completed"], record["logical_vis"])
            except ValueError as error:
                raise Invalid(f"line {number}: {error}") from error
            settles.append(record)
        if stream.readline():
            raise Invalid(f"line {number + 1}: extra data after end footer")
    return header, settles, footer, markers


def vram_of(site_id):
    """The call-site vram of a stamped site id, else None (running, or an unstamped '?...' id)."""
    try:
        return int(site_id, 16) if len(site_id) == 8 else None
    except ValueError:
        return None


def describe(vram):
    known = SITES.get(vram)
    return f"{known[0]} [{known[1]}]" if known else "[no table entry]"


def summarize(header, settles, footer, limit, markers=()):
    histogram = collections.defaultdict(collections.Counter)
    addresses = collections.defaultdict(set)
    kinds = {}
    unknown, deep, unstamped, off_rest, anomalies, sanity = [], [], [], [], [], []
    sizes, id_sets = collections.Counter(), collections.Counter()
    for record in settles:
        sizes[len(record["threads"])] += 1
        id_sets[tuple(entry["id"] for entry in record["threads"])] += 1
        for key in SANITY:
            if not record[key]:
                sanity.append(f"seq={record['seq']} {key}=false")
        for entry in record["threads"]:
            thread, site = entry["id"], entry["site_id"]
            histogram[thread][site] += 1
            addresses[thread].add(entry["os_thread"])
            kinds[(thread, site)] = entry["kind"]
            where = f"seq={record['seq']} thread={thread} site={site} kind={entry['kind']}"
            if entry["kind"] == "unknown":
                unknown.append(where)
            if entry["deep"]:
                deep.append(where)
            if entry["kind"] in PARKED and entry["site"] is None:
                unstamped.append(where + (f" queue={entry['queue']:08X}" if entry["queue"] else ""))
            if entry["verified"] is False:
                anomalies.append(where + " verified=false (the RDRAM chain/admission waiter contradicts the record)")
            table = SITES.get(entry["site"])
            if table:
                if table[1] not in (AT_REST, DEEP):
                    off_rest.append(where + f" [{table[1]}]")
                if table[2] is not None and table[2] != thread:
                    anomalies.append(where + f" (the table expects thread {table[2]})")
    for thread, found in addresses.items():
        if len(found) > 1:
            anomalies.append(f"thread={thread} appears at {len(found)} OSThread addresses")
    first, last = settles[0], settles[-1]
    print(f"{FORMAT} {header['policy']}: {len(settles)} paused frontiers, {footer['settles']} settle events "
          f"({footer['settles'] - len(settles)} repeated frontiers not written)")
    print(f"Frontiers: completed {first['completed']}..{last['completed']}, logical_vis "
          f"{first['logical_vis']}..{last['logical_vis']}, main_tick {first['main_tick']}..{last['main_tick']}")
    if markers:
        counts = collections.Counter(marker["event"] for marker in markers)
        print(f"Markers: {len(markers)} (checkpoint {counts['checkpoint']}, restore {counts['restore']}); "
              "frontiers after a restore marker repeat the checkpointed run, so the ranges above are not monotone")
        for marker in markers[:limit]:
            print(f"  MARKER {marker['event']} completed={marker['completed']} logical_vis={marker['logical_vis']}")
        if len(markers) > limit:
            print(f"  ... {len(markers) - limit} further not shown (--limit {limit})")
    print("Distinct thread-set sizes: " + ", ".join(f"{size}" for size in sorted(sizes)))
    for size in sorted(sizes):
        print(f"THREAD-SET-SIZE size={size} frontiers={sizes[size]}")
    for ids, count in sorted(id_sets.items(), key=lambda item: (len(item[0]), item[0])):
        print(f"THREAD-SET frontiers={count} ids={','.join(map(str, ids))}")
    print("Histogram: guest thread id -> site id -> frontiers")
    for thread in sorted(histogram):
        print(f"thread {thread} (OSThread {', '.join(f'0x{a:08X}' for a in sorted(addresses[thread]))}):")
        for site, count in sorted(histogram[thread].items(), key=lambda item: (-item[1], item[0])):
            vram = vram_of(site)
            note = f"  {describe(vram)}" if vram is not None else ""
            print(f"  site {site} x{count} {kinds[(thread, site)]}{note}")

    def section(title, found):
        print(f"{title}: {len(found) if found else 'none'}")
        for line in found[:limit]:
            print(f"  {title.split()[0].upper()} {line}")
        if len(found) > limit:
            print(f"  ... {len(found) - limit} further not shown (--limit {limit})")

    section("Unknown parks (no instrumented blocking call)", unknown)
    section("Deep parks (deep flag set, below the thread entry function)", deep)
    section("Unstamped parks (parked, but at no hooked site)", unstamped)
    section("Off-rest sites (the source analysis called these transient/conditional)", off_rest)
    section("Anomalies", anomalies)
    section("Sanity violations (native facts that must hold at a settle)", sanity)
    print("Diagnostic evidence only: the frontiers this one run paused at, not a checkpoint, a resume proof or "
          "coverage of untested game states.")
    return bool(sanity)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("log", type=Path)
    parser.add_argument("--limit", type=lambda v: integer(int(v, 0), "limit"), default=10, metavar="N",
                        help="maximum occurrences listed per section (default 10); counts are always complete")
    args = parser.parse_args(argv)
    try:
        header, settles, footer, markers = load(args.log)
    except (OSError, UnicodeError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2
    if not settles:
        print(f"{FORMAT}: valid file with no paused frontier ({footer['settles']} settle events).")
        print("INCOMPLETE: no frontier was sampled.")
        return 1
    dirty = summarize(header, settles, footer, args.limit, markers)
    if footer["error"]:
        print(f"INCOMPLETE: the run stopped with a runtime error: {footer['error']}")
        return 1
    if dirty:
        print("INCOMPLETE: a native sanity field was false at a settle.")
        return 1
    print(f"VALID: {len(settles)} paused frontiers, normal quit.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
