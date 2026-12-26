#!/usr/bin/env python3
"""Compare the first pass of a checkpointed run with its post-restore passes (Gate G), not proof of determinism.

Input is the SK2_CHECKPOINT_TRACE file: one line per paused frontier plus marker lines,

  {"type":"frontier","completed":n,"logical_vis":v,"rdram_hash":h,"chunks":[128 x h],"domains":{name:h},"park_digest":h}
  {"type":"marker","event":"checkpoint"|"restore","completed":n,"logical_vis":v}
  {"type":"end","frontiers":n,"markers":m}

where every h is exactly 16 lowercase hexadecimal digits. Optionally SK2_SITE_AUDIT_LOG (header, settle and marker
records, footer) and SK2_DETERMINISM_LOG (version 6 only) of the same run can be supplied.

Passes. A checkpoint marker opens a group. Pass A is the frontiers after the group's checkpoint marker, up to its first
restore marker. Every restore marker of the group (several restores from one checkpoint are allowed) starts a pass B1,
B2, ...: the frontiers after that marker up to the next marker. The frontier the restore returns to (completed equal to
the checkpoint marker's) may be the first line of a pass B; it is compared with the last frontier written before the
checkpoint marker, when both exist, and is otherwise ignored. The rest of each pass B is compared to pass A frontier by
frontier: a shorter B must be a full prefix match; frontiers of a longer B beyond A are reported as informational
"unreferenced extra frontiers" and not compared. A checkpoint without restore markers is not compared.

Compared per frontier: completed, logical_vis, rdram_hash (with the first differing 64 KiB chunk), the 128 chunk
hashes, every domain digest and park_digest. With --site-audit, each settle line (counters, main_tick, sanity flags and
the full parked-thread list; not seq) is compared the same way.

--determinism takes ONLY a version 6 log (frontier, checkpoint and restore records); older logs are refused (exit 2)
because they predate those records and must be re-recorded. Passes: pass A = the non-marker records strictly after a
checkpoint record up to the next restore record (or the next checkpoint record, or the end of the file); pass Bk = the
records strictly after the k-th restore record that belongs to that checkpoint (the most recent checkpoint record before
it; its key must equal the restore's) up to the next restore/checkpoint record or the end of the file. The origin
frontier record of a pass (the one right after the restore record; in pass A one with the checkpoint's own key right
after the checkpoint record) is dropped. Each pass is cut at its frontier records: slice i = the records between
consecutive frontier records; a slice is complete when a frontier record ends it. Slice i of A is compared with slice i
of Bk for every i where both passes have a complete slice: the closing frontiers (completed, logical_vis) must be
equal, the record counts equal, and every record pair equal by logical identity: applied input (not physical
provenance), selected race tick state, and delivery records by DELIVERY_SEMANTIC (seq, correlation and drain are never
compared). Records after the last common complete slice (an unterminated tail, or slices only one pass has) are not
compared and are reported as INFO with their counts.

Run-local counters (request, os_call, tick ordinal, race number) are rewound by a restore, so a restored branch must
reproduce the same absolute values. DEFAULT (strict): they are compared BY VALUE like every other field; any difference
is exit 1, reported as a normal first divergence (field request/os_call/tick/race, with a note naming the counter:
request per canonical source (Timer, Ai, Vi) or per producer thread identity (role, thread, generation) across ALL
sources of that thread; os_call per consumer thread; tick per race number). No offsets are printed.

--allow-counter-shift (explicit opt-in, WEAKER CHECK, only for logs recorded by builds that predate counter rewinding):
per pass the offset (B minus A) must be one single value for each REAL counter over the whole pass, else exit 1
("counter offset drift", naming the counter and the first record where it changes). A uniform constant shift of a whole
counter is accepted and the offsets are printed per pass.

A non-empty pass B (at least one non-marker record) that compared zero records or has no complete slice in common with
A is exit 2 ("compared nothing"); an empty pass B is INFO. The checkpoint/restore markers of the determinism log must
equal the trace's marker sequence (event, completed, logical_vis) or the input is invalid. The first difference found is
printed (pass, slice, frontier completed, record index, field, both values) and ends the comparison.

Exit 0: no difference in the selected fields; 1: a difference (printed with pass, frontier, field and values; for
RDRAM the first differing chunk); 2: invalid input (strict validation of every file; marker lists of the files must
agree) or nothing to compare (no restore marker).
"""

import argparse
import importlib.util
import json
from pathlib import Path
import re
import sys

spec = importlib.util.spec_from_file_location("sk2_compare", Path(__file__).with_name("compare-determinism.py"))
determinism = importlib.util.module_from_spec(spec)
spec.loader.exec_module(determinism)

U64 = (1 << 64) - 1
CHUNKS = 128
CHUNK_BYTES = 64 * 1024
RDRAM_BASE = 0x80000000
HEX16 = re.compile(r"[0-9a-f]{16}\Z")
DOMAIN_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_.-]*\Z")
FRONTIER_KEYS = ("type", "completed", "logical_vis", "rdram_hash", "chunks", "domains", "park_digest")
MARKER_KEYS = ("type", "event", "completed", "logical_vis")
TRACE_FOOTER_KEYS = ("type", "frontiers", "markers")
MARKER_EVENTS = ("checkpoint", "restore")
SETTLE_KEYS = ("type", "seq", "admitted", "completed", "logical_vis", "logical_ticks", "main_tick",
               "run_queue_empty", "ingress_empty", "polling_zero", "tasks_pending_zero", "threads")
SETTLE_COMPARED = tuple(key for key in SETTLE_KEYS if key not in ("type", "seq", "threads")) + ("threads",)
THREAD_KEYS = ("id", "os_thread", "kind", "queue", "args", "site", "site_id", "deep", "verified")
SITE_HEADER_KEYS = ("type", "format", "version", "policy", "tick_vram")
SITE_FOOTER_KEYS = ("type", "settles", "records", "error")
INPUT_COMPARED = ("frame", "phase", "fresh", "present_mask", "connected_mask", "pads", "derived")


class Invalid(ValueError):
    pass


def number(value, label, maximum=U64):
    if type(value) is not int or not 0 <= value <= maximum:
        raise ValueError(f"{label} must be an integer in 0..{maximum} (booleans are not integers)")
    return value


def exact(record, keys, label):
    if set(record) != set(keys):
        raise ValueError(f"{label} must contain exactly {', '.join(keys)}")


def hex16(value, label):
    if not isinstance(value, str) or not HEX16.fullmatch(value):
        raise ValueError(f"{label} must be 16 lowercase hexadecimal digits")
    return value


def read_lines(path, what):
    """Records of a strict JSON-lines file: UTF-8, bare LF on every line, unique keys, JSON objects only."""
    try:
        text = Path(path).read_bytes().decode("utf-8")
    except (OSError, UnicodeDecodeError) as error:
        raise Invalid(f"{what} {path}: cannot read as UTF-8: {error}") from error
    if not text:
        raise Invalid(f"{what} {path}: empty file")
    if not text.endswith("\n"):
        raise Invalid(f"{what} {path}: truncated (the last line has no LF)")
    records = []
    for number_, line in enumerate(text.split("\n")[:-1], 1):
        if line.endswith("\r"):
            raise Invalid(f"{what} {path}:{number_}: each record must end in a bare LF")
        try:
            record = json.loads(line, object_pairs_hook=determinism.unique_object,
                                parse_constant=determinism.reject_constant)
        except (ValueError, RecursionError) as error:
            raise Invalid(f"{what} {path}:{number_}: invalid JSON: {error}") from error
        if not isinstance(record, dict):
            raise Invalid(f"{what} {path}:{number_}: record must be a JSON object")
        records.append((number_, record))
    return records


def check_marker(record):
    exact(record, MARKER_KEYS, "marker")
    if record["event"] not in MARKER_EVENTS:
        raise ValueError("marker.event must be checkpoint or restore")
    number(record["completed"], "marker.completed")
    number(record["logical_vis"], "marker.logical_vis")


def check_frontier(record):
    exact(record, FRONTIER_KEYS, "frontier")
    number(record["completed"], "frontier.completed")
    number(record["logical_vis"], "frontier.logical_vis")
    hex16(record["rdram_hash"], "frontier.rdram_hash")
    chunks = record["chunks"]
    if not isinstance(chunks, list) or len(chunks) != CHUNKS:
        raise ValueError(f"frontier.chunks must contain exactly {CHUNKS} hashes")
    for index, chunk in enumerate(chunks):
        hex16(chunk, f"frontier.chunks[{index}]")
    domains = record["domains"]
    if not isinstance(domains, dict):
        raise ValueError("frontier.domains must be an object")
    for name, digest in domains.items():
        if not DOMAIN_NAME.fullmatch(name):
            raise ValueError(f"invalid domain name {name!r}")
        hex16(digest, f"frontier.domains.{name}")
    hex16(record["park_digest"], "frontier.park_digest")


def load_trace(path):
    """Validated list of ('item'|'marker', line, record)."""
    records = read_lines(path, "trace")
    items, frontiers, markers, footer = [], 0, 0, None
    for line, record in records:
        try:
            if footer is not None:
                raise ValueError("data after the end footer")
            kind = record.get("type")
            if kind == "frontier":
                check_frontier(record)
                frontiers += 1
                items.append(("item", line, record))
            elif kind == "marker":
                check_marker(record)
                markers += 1
                items.append(("marker", line, record))
            elif kind == "end":
                exact(record, TRACE_FOOTER_KEYS, "end footer")
                number(record["frontiers"], "end.frontiers")
                number(record["markers"], "end.markers")
                if record["frontiers"] != frontiers or record["markers"] != markers:
                    raise ValueError(f"footer counts {record['frontiers']} frontiers / {record['markers']} markers do "
                                     f"not match the {frontiers} / {markers} records")
                footer = record
            else:
                raise ValueError("expected frontier, marker or end footer")
        except ValueError as error:
            raise Invalid(f"trace {path}:{line}: {error}") from error
    if footer is None:
        raise Invalid(f"trace {path}: missing end footer (truncated, or the game did not quit normally)")
    return items


def load_site_audit(path):
    """Validated list of ('item'|'marker', line, record); settle records are the items."""
    records = read_lines(path, "site audit")
    items, settles, markers, footer, header = [], 0, 0, None, None
    for line, record in records:
        try:
            if footer is not None:
                raise ValueError("data after the end footer")
            kind = record.get("type")
            if header is None:
                exact(record, SITE_HEADER_KEYS, "header")
                if kind != "header" or record["format"] != "sk2-site-audit" or record["policy"] != "idle-frontier-v1":
                    raise ValueError("expected an sk2-site-audit idle-frontier-v1 header")
                if type(record["version"]) is not int or record["version"] not in (1, 2):
                    raise ValueError("unsupported sk2-site-audit version (expected 1 or 2)")
                header = record
            elif kind == "settle":
                exact(record, SETTLE_KEYS, "settle record")
                if number(record["seq"], "settle.seq") != settles:
                    raise ValueError(f"noncontiguous seq (expected {settles})")
                for key in ("admitted", "completed", "logical_vis", "logical_ticks"):
                    number(record[key], key)
                number(record["main_tick"], "main_tick", 65535)
                for key in ("run_queue_empty", "ingress_empty", "polling_zero", "tasks_pending_zero"):
                    if type(record[key]) is not bool:
                        raise ValueError(f"{key} must be a boolean")
                threads = record["threads"]
                if not isinstance(threads, list) or not threads:
                    raise ValueError("threads must be a nonempty list")
                for entry in threads:
                    if not isinstance(entry, dict):
                        raise ValueError("thread entry must be an object")
                    exact(entry, THREAD_KEYS, "thread entry")
                settles += 1
                items.append(("item", line, record))
            elif kind == "marker":
                check_marker(record)
                if header["version"] != 2:
                    raise ValueError("marker records require site-audit version 2")
                markers += 1
                items.append(("marker", line, record))
            elif kind == "end":
                exact(record, SITE_FOOTER_KEYS, "end footer")
                if type(record["records"]) is not int or record["records"] != settles:
                    raise ValueError(f"footer records {record['records']!r} does not match {settles} settle records")
                number(record["settles"], "end.settles")
                if record["settles"] < settles:
                    raise ValueError("footer settles must be at least the written settle records")
                if not isinstance(record["error"], str):
                    raise ValueError("end.error must be a string")
                footer = record
            else:
                raise ValueError("expected settle, marker or end footer")
        except ValueError as error:
            raise Invalid(f"site audit {path}:{line}: {error}") from error
    if footer is None:
        raise Invalid(f"site audit {path}: missing end footer (truncated, or the game did not quit normally)")
    return items


def marker_list(items):
    return [(record["event"], record["completed"], record["logical_vis"]) for kind, _, record in items
            if kind == "marker"]


class Group:
    """One checkpoint: its marker, the frontier before it (or None), pass A and the restore passes."""

    def __init__(self, marker, base):
        self.marker = marker
        self.base = base
        self.first = []
        self.restores = []  # [(marker record, frontiers)]


def build_groups(items, label, path):
    """Split validated items at markers into checkpoint groups; enforce monotone completed within a segment."""
    groups, current, last_item = [], None, None
    segment, restored, previous = None, False, None
    for kind, line, record in items:
        if kind == "marker":
            if record["event"] == "checkpoint":
                base = last_item if last_item is not None and last_item["completed"] == record["completed"] else None
                current = Group(record, base)
                groups.append(current)
                segment, restored = current.first, False
            else:
                if current is None:
                    raise Invalid(f"{label} {path}:{line}: restore marker without a preceding checkpoint marker")
                segment, restored = [], True
                current.restores.append((record, segment))
            previous = None
            continue
        completed = record["completed"]
        if previous is not None and completed <= previous:
            raise Invalid(f"{label} {path}:{line}: completed {completed} does not increase within its segment "
                          f"(previous {previous})")
        if current is not None and previous is None:
            floor = current.marker["completed"]
            if completed < floor or (completed == floor and not restored):
                raise Invalid(f"{label} {path}:{line}: completed {completed} does not follow the checkpoint "
                              f"frontier {floor}")
        previous = completed
        last_item = record
        if segment is not None:
            segment.append(record)
    return groups


def passes(group):
    """(A, [(index, B)]) aligned for comparison: the restored frontier against the checkpoint frontier."""
    result = []
    for index, (_, frontiers) in enumerate(group.restores, 1):
        a = list(group.first)
        b = list(frontiers)
        restored_first = bool(b) and b[0]["completed"] == group.marker["completed"]
        if restored_first and group.base is not None:
            a.insert(0, group.base)
        elif restored_first:
            b.pop(0)
        result.append((index, a, b))
    return result


def chunk_of(left, right):
    for index, (a, b) in enumerate(zip(left["chunks"], right["chunks"])):
        if a != b:
            return index
    return None


def frontier_difference(left, right):
    """(field, left, right, note) for the first differing selected field, else None."""
    for field in ("completed", "logical_vis"):
        if left[field] != right[field]:
            return field, left[field], right[field], ""
    if left["rdram_hash"] != right["rdram_hash"]:
        index = chunk_of(left, right)
        if index is None:
            note = "no differing 64 KiB chunk (the difference is outside the chunked range)"
        else:
            note = (f"first differing 64 KiB chunk: index {index} (guest 0x{RDRAM_BASE + index * CHUNK_BYTES:08X}-"
                    f"0x{RDRAM_BASE + (index + 1) * CHUNK_BYTES - 1:08X}): {left['chunks'][index]} vs "
                    f"{right['chunks'][index]}")
        return "rdram_hash", left["rdram_hash"], right["rdram_hash"], note
    index = chunk_of(left, right)
    if index is not None:
        return f"chunks[{index}]", left["chunks"][index], right["chunks"][index], f"chunk index {index}"
    if set(left["domains"]) != set(right["domains"]):
        return "domains", sorted(left["domains"]), sorted(right["domains"]), "the domain name sets differ"
    for name in sorted(left["domains"]):
        if left["domains"][name] != right["domains"][name]:
            return f"domains.{name}", left["domains"][name], right["domains"][name], ""
    if left["park_digest"] != right["park_digest"]:
        return "park_digest", left["park_digest"], right["park_digest"], ""
    return None


def settle_difference(left, right):
    for key in SETTLE_COMPARED:
        if key != "threads" and left[key] != right[key]:
            return key, left[key], right[key], ""
    a, b = left["threads"], right["threads"]
    if len(a) != len(b):
        return "threads", f"{len(a)} threads", f"{len(b)} threads", "thread counts differ"
    for index, (x, y) in enumerate(zip(a, b)):
        for key in THREAD_KEYS:
            if x[key] != y[key]:
                return f"threads[{index}].{key}", x[key], y[key], f"thread id {x['id']}"
    return None


def describe_difference(source, label, index, left_record, right_record, difference):
    field, a, b, note = difference
    print(f"First observed divergence: source={source} pass={label} frontier={index} "
          f"completed={left_record.get('completed', right_record.get('completed'))} field={field}")
    print(f"  LEFT  (pass A)  {a!r}")
    print(f"  RIGHT (pass {label}) {b!r}")
    if note:
        print(f"  {note}")
    print("  Earliest selected-field evidence, not a proven root cause.")


def compare_frontiers(groups, source, differ, extras):
    """Compare every restore pass of every group; returns (compared, 1 if a difference was printed else 0)."""
    compared = 0
    for group_index, group in enumerate(groups, 1):
        for index, a, b in passes(group):
            label = f"B{index}"
            for position, (left, right) in enumerate(zip(a, b)):
                difference = differ(left, right)
                if difference is not None:
                    print(f"(checkpoint group {group_index} at completed={group.marker['completed']})")
                    describe_difference(source, label, position, left, right, difference)
                    return compared, 1
                compared += 1
            if len(b) > len(a):
                extras.append(f"INFO: {source} pass {label} of the checkpoint at completed="
                              f"{group.marker['completed']} has {len(b) - len(a)} unreferenced extra frontiers "
                              f"beyond pass A's {len(a)}; not compared")
    return compared, 0


CANONICAL_SOURCES = (0, 3, 4)  # EventMessageSource Timer, Ai, Vi: one runtime-wide counter per source


def counter_name(key):
    if key[0] == "request" and key[1] == "source":
        return f"request[source {key[2]}]"
    if key[0] == "request":
        return f"request[producer role {key[2]} thread {key[3]} generation {key[4]}]"
    if key[0] == "os_call":
        return f"os_call[consumer thread {key[1]} generation {key[2]}]"
    if key[0] == "tick":
        return f"tick[race {key[1]}]"
    return "race"


def logical_view(record, shift):
    """Fields of one audit/tick record compared by value. With SHIFT (--allow-counter-shift) the run-local counters are
    left to counters(); otherwise request, os_call, tick and race are compared by value too."""
    kind = record["type"]
    if kind in ("input_before", "input_after"):
        return {key: record[key] for key in INPUT_COMPARED}
    if kind == "tick":
        keys = ("frame", "phase", "global_tick", "hashes", "values") + (() if shift else ("tick", "race"))
        return {key: record[key] for key in keys}
    view = {key: record[key] for key in determinism.DELIVERY_SEMANTIC if key not in ("request", "os_call")}
    view["frame"], view["phase"] = record["frame"], record["phase"]
    if shift:
        view["request_is_zero"], view["os_call_is_zero"] = record["request"] == 0, record["os_call"] == 0
    else:
        view["request"], view["os_call"] = record["request"], record["os_call"]
    return view


def counter_key(record, field):
    """The counter key a compared field of one record belongs to, else None."""
    if record["type"] == "tick":
        return ("race",) if field == "race" else ("tick", record["race"]) if field == "tick" else None
    if record["type"] != "delivery":
        return None
    if field == "request" and record["request"]:
        if record["source"] in CANONICAL_SOURCES:
            return ("request", "source", record["source"])
        return ("request", "thread", record["producer_role"], record["producer_thread"], record["producer_generation"])
    if field == "os_call" and record["os_call"]:
        return ("os_call", record["consumer_thread"], record["consumer_generation"])
    return None


def counters(left, right):
    """[(counter key, right value minus left value)] of the run-local counters of one logically equal record pair."""
    kind = left["type"]
    if kind == "tick":
        return [(("race",), right["race"] - left["race"]), (("tick", left["race"]), right["tick"] - left["tick"])]
    if kind != "delivery":
        return []
    found = []
    if left["request"]:
        if left["source"] in CANONICAL_SOURCES:
            key = ("request", "source", left["source"])
        else:
            key = ("request", "thread", left["producer_role"], left["producer_thread"], left["producer_generation"])
        found.append((key, right["request"] - left["request"]))
    if left["os_call"]:
        found.append((("os_call", left["consumer_thread"], left["consumer_generation"]),
                      right["os_call"] - left["os_call"]))
    return found


def read_log(path):
    """Every audit, tick and marker record of a version 6 determinism log, in file order (events are context only)."""
    records = []
    try:
        with Path(path).open("r", encoding="utf-8", newline="") as stream:
            reader = determinism.TraceReader(stream, path, None, markers=True)
            if reader.audit is None:
                raise ValueError("a determinism log with audits is required")
            while True:
                record = reader.next_record()
                if record is None:
                    return records
                if record["type"] != "event":
                    records.append(record)
    except (OSError, ValueError) as error:
        raise Invalid(f"determinism log {path}: {error}") from error


class Pass:
    """The records of one pass: slices (frontier key, records) closed by a frontier record, and the unterminated tail."""

    def __init__(self, label, checkpoint):
        self.label, self.checkpoint = label, checkpoint
        self.slices, self.tail = [], []
        self.at_origin = True

    def add(self, record):
        marker_kind = record["type"]
        if marker_kind == "frontier":
            key = (record["completed"], record["logical_vis"])
            if self.at_origin and (self.label != "A" or key == self.checkpoint):
                self.at_origin = False  # the origin frontier of the pass: not a slice end
                return
            self.slices.append((key, self.tail))
            self.tail = []
        else:
            self.tail.append(record)
        self.at_origin = False

    def count(self):
        return sum(len(records) for _, records in self.slices) + len(self.tail)


class DeterminismGroup:
    def __init__(self, checkpoint):
        self.checkpoint = checkpoint
        self.a = Pass("A", checkpoint)
        self.restores = []  # Pass B1, B2, ...


def split_passes(records, path):
    """(groups, [(event, completed, logical_vis) of the checkpoint and restore records]) of a version 6 log."""
    groups, markers, group, current = [], [], None, None
    for record in records:
        kind = record["type"]
        if kind in ("checkpoint", "restore"):
            key = (record["completed"], record["logical_vis"])
            markers.append((kind, *key))
            if kind == "checkpoint":
                group = DeterminismGroup(key)
                groups.append(group)
                current = group.a
            else:
                if group is None:
                    raise Invalid(f"determinism log {path}: restore record without a preceding checkpoint record")
                if key != group.checkpoint:
                    raise Invalid(f"determinism log {path}: restore record {key} differs from the most recent "
                                  f"checkpoint record {group.checkpoint}")
                current = Pass(f"B{len(group.restores) + 1}", group.checkpoint)
                group.restores.append(current)
        elif current is not None:  # records before the first checkpoint belong to no pass
            current.add(record)
    return groups, markers


def record_difference(left, right, shift):
    """(field, left, right, note) for the first logical difference of two records, else None."""
    if left["type"] != right["type"]:
        return "type", left["type"], right["type"], "the record kinds differ"
    x, y = logical_view(left, shift), logical_view(right, shift)
    for key in sorted(x):
        if x[key] != y[key]:
            note = ""
            if key in ("request", "os_call", "tick", "race"):
                counter = counter_key(left, key)
                name = counter_name(counter) if counter else key
                note = (f"counter {name} differs by value: a restore is expected to rewind the run-local counters; "
                        "use --allow-counter-shift only for logs recorded by builds that predate counter rewinding")
            return key, x[key], y[key], note
    return None


def describe_record(record):
    return f"{record['type']} frame={record['frame']} phase={record['phase']}"


def compare_pass(a, b, shift):
    """(difference, slices compared, records compared, offsets). difference is None or
    (slice, frontier completed, record, where, field, left, right, note)."""
    offsets, compared = {}, 0
    common = min(len(a.slices), len(b.slices))
    for index in range(common):
        (key_a, left), (key_b, right) = a.slices[index], b.slices[index]
        if key_a != key_b:
            return ((index, key_a[0], 0, "frontier record", "frontier", key_a, key_b,
                     "the passes reached different frontiers at this slice"), index, compared, offsets)
        for position, (x, y) in enumerate(zip(left, right)):
            difference = record_difference(x, y, shift)
            if difference is None:
                for key, offset in (counters(x, y) if shift else ()):
                    first = offsets.setdefault(key, (offset, index, position))
                    if first[0] != offset:
                        name = counter_name(key)
                        return ((index, key_a[0], position, describe_record(x), f"offset[{name}]",
                                 f"{first[0]:+d} (since slice {first[1]} record {first[2]})", f"{offset:+d}",
                                 f"counter offset drift: {name}; B minus A must stay constant over the pass"),
                                index, compared, offsets)
                compared += 1
                continue
            field, value_a, value_b, note = difference
            return ((index, key_a[0], position, describe_record(x), field, value_a, value_b, note),
                    index, compared, offsets)
        if len(left) != len(right):
            longer = left if len(left) > len(right) else right
            position = min(len(left), len(right))
            return ((index, key_a[0], position, describe_record(longer[position]), "record count", len(left), len(right),
                     "the slice between the same two frontiers holds a different number of records"),
                    index, compared, offsets)
    return None, common, compared, offsets


def offset_line(offsets):
    if not offsets:
        return "none"
    return ", ".join(f"{counter_name(key)}={offset:+d}" for key, (offset, _, _) in sorted(offsets.items()))


def compare_determinism(groups, path, shift=False):
    """Compare every restore pass of every checkpoint group with the group's pass A; returns (records compared, 1 if
    a difference was printed else 0). Raises Invalid when a non-empty pass compared nothing."""
    total = 0
    for group_number, group in enumerate(groups, 1):
        for b in group.restores:
            where = f"checkpoint group {group_number} at completed={group.checkpoint[0]}"
            if b.count() == 0:
                print(f"INFO: determinism pass {b.label} of {where}: empty (no records between its restore and the next "
                      "marker); nothing to compare")
                continue
            difference, slices, compared, offsets = compare_pass(group.a, b, shift)
            total += compared
            if difference is not None:
                index, completed, position, what, field, left, right, note = difference
                print(f"({where}; determinism log {path})")
                print(f"First observed divergence: source=determinism pass={b.label} slice={index} "
                      f"frontier_completed={completed} record={position} ({what}) field={field}")
                print(f"  LEFT  (pass A)  {left!r}")
                print(f"  RIGHT (pass {b.label}) {right!r}")
                if note:
                    print(f"  {note}")
                print("  Earliest selected-field evidence, not a proven root cause.")
                return total, 1
            if slices == 0 or compared == 0:
                raise Invalid(f"determinism pass {b.label} of {where} compared nothing: pass {b.label} holds "
                              f"{b.count()} records in {len(b.slices)} complete slices and pass A "
                              f"{group.a.count()} records in {len(group.a.slices)}; {slices} common complete slices, "
                              f"{compared} records compared")
            rest = {}
            for name, pass_ in (("A", group.a), (b.label, b)):
                kept = sum(len(records) for _, records in pass_.slices[:slices])
                rest[name] = (len(pass_.slices) - slices, pass_.count() - kept, len(pass_.tail))
            print(f"INFO: determinism pass {b.label} of {where}: {slices} slices and {compared} records compared; "
                  f"not compared: " + "; ".join(f"pass {name} {extra} extra slices, {records} records in total "
                                                 f"({tail} in the unterminated tail)"
                                                 for name, (extra, records, tail) in rest.items()))
            if shift:
                print(f"INFO: determinism pass {b.label} counter offsets (B minus A): {offset_line(offsets)}")
    return total, 0


def validate_determinism_markers(path, trace_markers):
    """Parse the log once; returns its groups. The checkpoint/restore sequence must equal the trace's."""
    groups, markers = split_passes(read_log(path), path)
    if markers != trace_markers:
        raise Invalid(f"determinism log {path} marker sequence differs from the trace's: {len(markers)} checkpoint/"
                      f"restore records vs {len(trace_markers)} markers (event, completed and logical_vis must agree "
                      "in order)")
    return groups


def run(trace_path, site_path, determinism_path, shift=False):
    items = load_trace(trace_path)
    groups = build_groups(items, "trace", trace_path)
    restores = sum(len(group.restores) for group in groups)
    if restores == 0:
        raise Invalid("trace contains no restore marker: nothing to compare")
    site_groups = None
    if site_path is not None:
        site_items = load_site_audit(site_path)
        if marker_list(site_items) != marker_list(items):
            raise Invalid(f"site audit {site_path} markers differ from the trace's markers "
                          f"({len(marker_list(site_items))} vs {len(marker_list(items))}; event, completed and "
                          "logical_vis must agree)")
        site_groups = build_groups(site_items, "site audit", site_path)
    det_groups = None
    if determinism_path is not None:
        det_groups = validate_determinism_markers(determinism_path, marker_list(items))
    extras = []
    frontiers, failed = compare_frontiers(groups, "trace", frontier_difference, extras)
    settles = records = 0
    if not failed and site_groups is not None:
        settles, failed = compare_frontiers(site_groups, "site-audit", settle_difference, extras)
    if not failed and determinism_path is not None:
        records, failed = compare_determinism(det_groups, determinism_path, shift)
    for line in extras:
        print(line)
    if failed:
        return 1
    if frontiers + settles + records == 0:
        raise Invalid("nothing to compare: every restore pass is empty")
    parts = [f"{frontiers} frontiers (frontier counters, RDRAM hash and {CHUNKS} chunk hashes, domain digests, park digest)"]
    if site_groups is not None:
        parts.append(f"{settles} site-audit settle lines")
    if determinism_path is not None:
        mode = ("request/os_call/tick counter offsets single-valued per counter" if shift
                else "request/os_call/tick/race counters equal by value")
        parts.append(f"{records} determinism records (applied input, selected race state, message audit by logical "
                     f"identity; {mode})")
    weaker = ("WEAKER CHECK: uniform counter shifts accepted (--allow-counter-shift); " if shift and determinism_path
              else "")
    print(f"MATCH: {' and '.join(parts)} across {len(groups)} checkpoint group(s) and {restores} restore pass(es); "
          f"{weaker}selected fields only, not proof of full determinism.")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("trace", metavar="TRACE", help="SK2_CHECKPOINT_TRACE file")
    parser.add_argument("--site-audit", metavar="FILE", help="SK2_SITE_AUDIT_LOG of the same run (version 2, markers)")
    parser.add_argument("--determinism", metavar="FILE",
                        help="SK2_DETERMINISM_LOG of the same run (version 6 only: frontier, checkpoint and restore records)")
    parser.add_argument("--allow-counter-shift", action="store_true",
                        help="WEAKER: accept a uniform constant shift of the request/os_call/tick/race counters per pass "
                             "(only for logs recorded by builds that predate counter rewinding)")
    args = parser.parse_args(argv)
    try:
        return run(args.trace, args.site_audit, args.determinism, args.allow_counter_shift)
    except Invalid as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
