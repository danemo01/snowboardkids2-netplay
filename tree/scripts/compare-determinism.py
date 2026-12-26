#!/usr/bin/env python3
"""Compare complete selected-state recordings, not proof of full determinism.

Marked recordings (format version 5) are written when the runtime restored a checkpoint: they contain one or more
{"type":"restore","completed":n,"logical_vis":v} records and span several branches of the run. They are refused
unless --segment N selects one branch. Segment 0 is everything before the first restore record; segment k (k >= 1)
is everything after the k-th restore record up to the next restore record or the footer. Only the selected segment's
ticks, events and audit records are compared, but the whole file is validated: footer counts and the audit hash are
totals over all segments, and the input clock, race/tick numbering, OS-call ordinals and queue lifetimes restart at
each restore record (a restore rewinds the run-local counters; logs of builds that keep counting across a restore are
also valid). The first tick after a restore must have (race, tick) <= the last seen (race, tick) + 1 in lexicographic
order, or be tick 0 of the next race; after it the numbering is contiguous again. Drain and correlation ordinals are
never rewound and stay monotone across restores. Versions 1-4 contain no restore records and behave as before (only segment 0 exists).

Version 6 (written when checkpointing is enabled, from the first line of the file) adds three marker records, none of
which consumes an audit sequence number, is hashed or is counted in the footer: {"type":"frontier","completed":n,
"logical_vis":v} at every paused frontier, {"type":"checkpoint",...} when a checkpoint is saved and the restore record
of version 5. They are validated exactly (keys, u64 range, completed and logical_vis never decrease, a restore record is
followed at once by the frontier of the checkpoint it returns to, which must equal a checkpoint record seen earlier) and
are otherwise ignored by every comparison here. A version 6 file without a restore record is one segment and needs no
--segment; with a restore record it is refused without --segment exactly like version 5.
"""

import argparse
from types import SimpleNamespace
from contextlib import ExitStack
import json
from pathlib import Path
import re
import sys


GROUPS = ("configuration", "inputs", "rng", "physics", "progression", "items", "projectiles")
COLLECTIONS = ("race", "player", "projectile")
IDENTITY_FIELDS = ("build_hash", "rom_hash", "mods_hash", "build_version")
PLATFORM_FIELDS = ("architecture", "compiler", "rounding_mode")
EVENT_KINDS = dict(enumerate(("cache_hit", "cache_miss", "cache_release", "cache_evict",
                            "dma_unlock", "task_create", "task_state", "task_callback",
                            "task_dispatch", "task_cleanup", "cache_snapshot"), 1))
EVENT_FIELDS = ("global_tick", "frame", "completed_frame", "rng_a", "rng_b", "scheduler",
                "scheduler_state", "task", "callback", "asset", "buffer", "refs", "locked",
                "dma_sequence", "cleanup_frame", "old_state", "new_state",
                "old_callback", "new_callback")
UINT32_MAX = (1 << 32) - 1
FNV_OFFSET = 14695981039346656037
FNV_PRIME = 1099511628211
UINT64_MASK = (1 << 64) - 1
NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\Z")
PHASE_RANK = {"boot": 0, "pre_input": 1, "post_input": 2}
# Terminal correlations below this bound live in a bitmap of at most 128 KiB; any larger valid u64
# correlation is kept in a plain set, so no ID can force a large allocation or be rejected.
CLOSED_BITMAP_CORRELATION_LIMIT = 1 << 20
HASH = re.compile(r"[0-9a-f]{16}\Z")

AUDIT_TYPES = ("input_before", "input_after", "delivery")
AUDIT_PHASES = ("boot", "pre_input", "post_input")
AUDIT_CLOCK = ("absolute input boundary; boot=0; pre_input=n; post_input=n; "
               "selected render guest tick=(n+1) mod 65536")
AUDIT_SCOPE = "first input prepare; earlier guest setup is not captured"
AUDIT_COMMON_FIELDS = ("type", "seq", "frame", "guest_tick", "phase")
# The header lists the payload words after the common record fields.
AUDIT_INPUT_FIELDS = ("fresh", "present_mask", "connected_mask", "pads", "derived", "physical")
AUDIT_DELIVERY_FIELDS = ("source", "producer_role", "producer_thread", "producer_generation", "request",
                         "correlation", "attempt", "queue", "enqueued_generation", "queue_generation", "message",
                         "jam", "requeue", "outcome", "consumer_thread", "consumer_generation",
                         "os_call", "drain", "context")
AUDIT_SOURCES = (0, 1, 2, 3, 4, 5, 6, 255)
AUDIT_OUTCOMES = ("deliver", "requeue", "drop")
AUDIT_CONTEXTS = ("drain", "wait", "timed_wait", "send", "jam", "drain_send", "drain_jam", "drain_recv")
PAD_NAMES = ("buttons", "stick_x", "stick_y", "error")
DERIVED_NAMES = ("stick_x", "stick_y", "held", "previous", "pressed", "repeated", "repeat_count")
# Fields compared between runs. seq, correlation (run-local enqueue number), the drain
# ordinal and physical provenance are intentionally excluded.
DELIVERY_SEMANTIC = ("guest_tick", "source", "producer_role", "producer_thread",
                     "producer_generation", "request", "attempt", "queue", "enqueued_generation",
                     "queue_generation", "message", "jam", "requeue", "outcome", "consumer_thread",
                     "consumer_generation", "os_call", "context")
U64_MAX = (1 << 64) - 1
AUDIT_HASH = re.compile(r"fnv1a64:[0-9a-f]{16}\Z")


class TraceError(ValueError):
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


def require_keys(value, keys, label):
    if not isinstance(value, dict) or set(value) != set(keys):
        raise ValueError(f"{label} must contain exactly {', '.join(keys)}")


def integer(value, label, maximum=None):
    if type(value) is not int or value < 0 or (maximum is not None and value > maximum):
        bound = f"0..{maximum}" if maximum is not None else "a nonnegative integer"
        raise ValueError(f"{label} must be {bound} (booleans are not integers)")
    return value


def fields(schema, racers, projectiles):
    """Yield positions without allocating an expanded per-tick schema."""
    for collection, count in (("race", 1), ("player", racers), ("projectile", projectiles)):
        for index in range(count):
            prefix = "race" if collection == "race" else f"{collection}[{index}]"
            for descriptor in schema[collection]:
                yield descriptor["group"], prefix, descriptor["name"]


def signed(value, label, bits):
    if type(value) is not int or not -(1 << (bits - 1)) <= value < (1 << (bits - 1)):
        raise ValueError(f"{label} must be a signed {bits}-bit integer")
    return value


def flag(value, label):
    if type(value) is not bool:
        raise ValueError(f"{label} must be a boolean")
    return value


PAD_WIDTHS = ((False, 16), (True, 8), (True, 8), (False, 8))
DERIVED_WIDTHS = ((True, 8), (True, 8), (False, 32), (False, 32), (False, 32), (False, 32), (False, 8))


def fixed_rows(value, label, widths, names):
    """Exactly four rows of typed words."""
    if not isinstance(value, list) or len(value) != 4:
        raise ValueError(f"{label} must contain exactly 4 pad rows")
    for index, row in enumerate(value):
        if not isinstance(row, list) or len(row) != len(widths):
            raise ValueError(f"{label}[{index}] must contain exactly {len(widths)} words")
        for word, (is_signed, bits), name in zip(row, widths, names):
            if is_signed:
                signed(word, f"{label}[{index}].{name}", bits)
            else:
                integer(word, f"{label}[{index}].{name}", (1 << bits) - 1)


def fnv_bytes(digest, data):
    for byte in data:
        digest = ((digest ^ byte) * FNV_PRIME) & UINT64_MASK
    return digest


class AuditValidator:
    """Whole-stream validation of version-4 audit records (order, pairing, lifetimes, integrity)."""

    def __init__(self, header):
        require_keys(header, ("version", "clock", "scope", "input_fields", "delivery_fields"), "audits schema")
        if type(header["version"]) is not int or header["version"] != 1:
            raise ValueError("unsupported audits schema version")
        for key, expected in (("clock", AUDIT_CLOCK), ("scope", AUDIT_SCOPE),
                              ("input_fields", list(AUDIT_INPUT_FIELDS)),
                              ("delivery_fields", list(AUDIT_DELIVERY_FIELDS))):
            if header[key] != expected:
                raise ValueError(f"incompatible audits {key}")
        self.header = header
        self.records = self.before = self.after = self.deliveries = 0
        self.hash = FNV_OFFSET
        self.state = "boot"  # boot -> pre (open boundary) -> post -> pre ...
        self.applied = None
        self.open_messages = {}
        self.queue_generations = {}
        self.os_calls = {}
        self.drain = 0
        self.cursor = (0, 0)  # monotonic (frame, phase rank) of the latest audit record
        self.closed = bytearray()  # bitmap of terminal correlations below CLOSED_BITMAP_CORRELATION_LIMIT
        self.closed_large = set()
        self.shift = 0  # the input clock minus the completed boundary count; nonzero only after a restore rewound it
        self.rewinding = False

    @property
    def clock(self):
        """Next absolute input frame (the completed boundary count unless a restore rewound the clock)."""
        return self.after + self.shift

    def validate(self, record, line):
        if not line.endswith("\n"):
            raise ValueError("audit line must end in LF (the integrity hash covers exact bytes)")
        kind = record["type"]
        require_keys(record, AUDIT_COMMON_FIELDS + (AUDIT_DELIVERY_FIELDS if kind == "delivery" else AUDIT_INPUT_FIELDS), kind)
        if integer(record["seq"], f"{kind}.seq", U64_MAX) != self.records:
            raise ValueError("noncontiguous audit sequence")
        frame = integer(record["frame"], f"{kind}.frame", U64_MAX)
        tick = integer(record["guest_tick"], f"{kind}.guest_tick", 65535)
        phase = record["phase"]
        if not isinstance(phase, str) or phase not in AUDIT_PHASES:
            raise ValueError(f"{kind}.phase must be one of {', '.join(AUDIT_PHASES)}")
        if self.rewinding:
            self.resolve_rewind(kind, frame, phase)
        if kind == "delivery":
            self.validate_delivery(record, frame, tick, phase)
        else:
            self.validate_input(record, kind, frame, tick, phase)
        self.hash = fnv_bytes(self.hash, line.encode("utf-8"))
        self.records += 1
        self.cursor = (frame, PHASE_RANK[phase])

    def rewind(self):
        """A restore record: the runtime rewound its input clock to a checkpoint. Running totals (records, hash, counts)
        continue; the clock is re-derived from the first following record, which may not move it forward."""
        if self.state == "pre":
            raise ValueError("restore record inside an open input boundary")
        self.rewinding = True
        self.queue_generations.clear()  # queue lifetimes are restored with the checkpoint
        # OS-call ordinals are run-local counters that a restore rewinds to the checkpoint's values (builds that predate
        # that keep counting; both are valid). Monotonicity restarts here. Drain and correlation are NOT rewound by the
        # runtime and stay monotone/unique across a restore.
        self.os_calls.clear()

    def resolve_rewind(self, kind, frame, phase):
        if phase == "boot":
            raise ValueError("the first audit record after a restore cannot be a boot-phase delivery")
        clock = frame if kind == "input_before" or phase == "pre_input" else frame + 1
        if clock > self.clock:
            raise ValueError("a restore cannot move the input clock forward")
        self.shift = clock - self.after
        self.cursor = (0, 0)
        self.rewinding = False

    def validate_input(self, record, kind, frame, tick, phase):
        is_before = kind == "input_before"
        if is_before:
            if self.state == "pre":
                raise ValueError("input_before while the previous boundary has no input_after")
        elif self.state != "pre":
            raise ValueError("input_after without an open input_before")
        if phase != ("pre_input" if is_before else "post_input") or frame != self.clock:
            raise ValueError(f"{kind} must be {'pre_input' if is_before else 'post_input'} "
                             f"frame {self.clock} (frames are contiguous from 0)")
        if tick != frame & 0xFFFF:
            raise ValueError(f"guest_tick {tick} is not frame {frame} mod 65536")
        flag(record["fresh"], f"{kind}.fresh")
        integer(record["present_mask"], f"{kind}.present_mask", 255)
        integer(record["connected_mask"], f"{kind}.connected_mask", 255)
        fixed_rows(record["pads"], f"{kind}.pads", PAD_WIDTHS, PAD_NAMES)
        fixed_rows(record["derived"], f"{kind}.derived", DERIVED_WIDTHS, DERIVED_NAMES)
        physical = record["physical"]
        require_keys(physical, ("fresh", "pending", "index"), f"{kind}.physical")
        flag(physical["fresh"], f"{kind}.physical.fresh")
        integer(physical["pending"], f"{kind}.physical.pending", 255)
        integer(physical["index"], f"{kind}.physical.index", 65535)
        applied = (record["fresh"], record["present_mask"], record["connected_mask"], record["pads"])
        if is_before:
            self.applied = applied
            self.before += 1
            self.state = "pre"
        else:
            if applied != self.applied:
                raise ValueError(f"input_after applied input differs from input_before for frame {frame}")
            self.applied = None
            self.after += 1
            self.state = "post"

    def is_closed(self, correlation):
        if correlation >= CLOSED_BITMAP_CORRELATION_LIMIT:
            return correlation in self.closed_large
        index = correlation >> 3
        return index < len(self.closed) and bool(self.closed[index] >> (correlation & 7) & 1)

    def close(self, correlation):
        if correlation >= CLOSED_BITMAP_CORRELATION_LIMIT:
            self.closed_large.add(correlation)
            return
        index = correlation >> 3
        if index >= len(self.closed):
            self.closed.extend(bytes(index + 1 - len(self.closed)))
        self.closed[index] |= 1 << (correlation & 7)

    def validate_delivery(self, record, frame, tick, phase):
        # The runtime sets pre_input at prepare, before the receive drain: pre_input deliveries can
        # precede the frame's input_before and fill the gap between pairs. The (frame, phase) cursor
        # must never regress.
        if self.state == "pre":
            ok = phase == "pre_input" and frame == self.clock
        elif phase == "boot":
            ok = self.state == "boot" and frame == 0
        elif phase == "pre_input":
            ok = frame == self.clock
        else:
            ok = self.state == "post" and frame == self.clock - 1
        if not ok or (frame, PHASE_RANK[phase]) < self.cursor:
            raise ValueError(f"delivery phase {phase!r} frame {frame} does not follow the input boundary clock")
        # Main increments its guest tick after the epilogue begins: n or n+1 are both legitimate post_input.
        ticks = (0,) if phase == "boot" else (frame & 0xFFFF,) if phase == "pre_input" else (frame & 0xFFFF, (frame + 1) & 0xFFFF)
        if tick not in ticks:
            raise ValueError(f"delivery guest_tick {tick} is invalid for {phase} frame {frame}")
        source = record["source"]
        if type(source) is not int or source not in AUDIT_SOURCES:
            raise ValueError("delivery.source must be 0..6 or 255")
        role = integer(record["producer_role"], "delivery.producer_role", 5)
        thread = signed(record["producer_thread"], "delivery.producer_thread", 32)
        generation = integer(record["producer_generation"], "delivery.producer_generation", U64_MAX)
        request = integer(record["request"], "delivery.request", U64_MAX)
        correlation = integer(record["correlation"], "delivery.correlation", U64_MAX)
        attempt = integer(record["attempt"], "delivery.attempt", UINT32_MAX)
        queue = integer(record["queue"], "delivery.queue", UINT32_MAX)
        enqueued = integer(record["enqueued_generation"], "delivery.enqueued_generation", U64_MAX)
        lifetime = integer(record["queue_generation"], "delivery.queue_generation", U64_MAX)
        message = integer(record["message"], "delivery.message", UINT32_MAX)
        jam = flag(record["jam"], "delivery.jam")
        requeue = flag(record["requeue"], "delivery.requeue")
        consumer = signed(record["consumer_thread"], "delivery.consumer_thread", 32)
        consumer_generation = integer(record["consumer_generation"], "delivery.consumer_generation", U64_MAX)
        os_call = integer(record["os_call"], "delivery.os_call", U64_MAX)
        drain = integer(record["drain"], "delivery.drain", U64_MAX)
        outcome, context = record["outcome"], record["context"]
        if not isinstance(outcome, str) or outcome not in AUDIT_OUTCOMES:
            raise ValueError("delivery.outcome must be deliver, requeue or drop")
        if not isinstance(context, str) or context not in AUDIT_CONTEXTS:
            raise ValueError("delivery.context is not a known consumer site")
        if role == 0 and (thread or generation or request):
            raise ValueError("unknown producer identity must have zero thread, generation and request")
        if 1 <= role <= 4 and (thread != 0 or generation != 1):
            raise ValueError("native producer roles require thread 0 and generation 1")
        if role == 5 and generation == 0:
            raise ValueError("guest producer requires a nonzero creation generation")
        if lifetime and enqueued > lifetime:
            raise ValueError("enqueued_generation exceeds the queue's current lifetime")
        if context == "jam" and not jam:
            raise ValueError("a jam-context delivery must have jam=true")
        if context == "send" and jam:
            raise ValueError("a send-context delivery must have jam=false")
        if outcome == "requeue" and (not requeue or context in ("send", "jam")):
            raise ValueError("requeue outcome requires the requeue policy at an external consumer site")
        if lifetime:
            if lifetime < self.queue_generations.get(queue, 0):
                raise ValueError(f"queue 0x{queue:08x} lifetime moved backwards")
            self.queue_generations[queue] = lifetime
        if drain < self.drain:
            raise ValueError("delivery drain ordinal moved backwards")
        self.drain = drain
        if os_call:
            key = (consumer, consumer_generation)
            if os_call < self.os_calls.get(key, 0):
                raise ValueError("guest thread OS-call ordinal moved backwards")
            self.os_calls[key] = os_call
        if correlation:
            if self.is_closed(correlation):
                raise ValueError(f"correlation {correlation} reused after its terminal outcome")
            identity = (source, role, thread, generation, request, message, queue, enqueued, jam, requeue)
            previous = self.open_messages.get(correlation)
            if previous is None:
                pass  # first observed record; attempt > 0 means earlier history preceded the capture
            elif attempt == 0:
                raise ValueError(f"correlation {correlation} restarted at attempt 0 while still open")
            elif attempt != previous[1] + 1:
                raise ValueError(f"correlation {correlation} attempt {attempt} does not follow observed attempt {previous[1]}")
            elif previous[0] != identity:
                raise ValueError(f"correlation {correlation} changed its immutable origin identity on retry")
            if outcome == "requeue":
                self.open_messages[correlation] = (identity, attempt)
            else:
                self.open_messages.pop(correlation, None)
                self.close(correlation)
        self.deliveries += 1

    def finish(self, footer):
        require_keys(footer, ("records", "input_before", "input_after", "deliveries", "hash", "overflow", "clock_errors"),
                     "footer audits")
        for key in ("records", "input_before", "input_after", "deliveries", "clock_errors"):
            integer(footer[key], f"audits.{key}", U64_MAX)
        flag(footer["overflow"], "audits.overflow")
        if not isinstance(footer["hash"], str) or not AUDIT_HASH.fullmatch(footer["hash"]):
            raise ValueError("audits.hash must be fnv1a64: plus 16 lowercase hexadecimal digits")
        if footer["overflow"] or footer["clock_errors"]:
            raise ValueError("a complete footer contradicts audit overflow or clock errors")
        for key, observed in (("records", self.records), ("input_before", self.before),
                              ("input_after", self.after), ("deliveries", self.deliveries)):
            if footer[key] != observed:
                raise ValueError(f"footer audits.{key} {footer[key]} does not match {observed} records")
        if footer["hash"] != f"fnv1a64:{self.hash:016x}":
            raise ValueError(f"audit hash mismatch: recorded {footer['hash']}, computed fnv1a64:{self.hash:016x}")
        if self.state == "pre":
            raise ValueError("final input boundary has no input_after")
        if self.after == 0:
            raise ValueError("audit recording contains no paired input boundary")


class TraceReader:
    """Streaming validator. markers=True (version 6 only) also returns frontier/checkpoint/restore records, selects every
    segment and needs no --segment; the caller then splits the stream itself."""

    def __init__(self, stream, path, segment=None, markers=False):
        self.stream = stream
        self.markers = markers
        self.expect_frontier = None  # (completed, logical_vis) of a restore record whose frontier is due
        self.checkpoints = set()
        self.last_mark = None  # (completed, logical_vis) of the latest frontier/checkpoint record
        self.marker_counts = {"frontier": 0, "checkpoint": 0, "restore": 0}
        self.path = path
        self.segment = segment
        self.restores = 0  # restore records read so far = index of the current segment
        self.selected_count = 0
        self.rewound = False
        self.line = 0
        self.count = 0
        self.event_count = 0
        self.previous_race = None
        self.previous_tick = None
        self.last_tick = None  # (race, tick) of the latest tick record over the whole file, kept across restores
        self.finished = False
        self.audit = None
        self.tick_frame = None
        self.last_line = ""
        try:
            self.header = self.read_record()
            self.validate_header()
        except ValueError as error:
            raise self.error(str(error)) from error

    def error(self, message):
        return TraceError(f"{self.path}:{self.line}: {message}")

    def read_record(self):
        try:
            line = self.stream.readline()
        except (OSError, UnicodeError) as error:
            raise ValueError(f"cannot read UTF-8 recording: {error}") from error
        self.line += 1
        self.last_line = line
        if not line:
            raise ValueError("unexpected EOF (missing header or complete end footer)")
        try:
            record = json.loads(line, object_pairs_hook=unique_object, parse_constant=reject_constant)
        except (ValueError, RecursionError) as error:
            raise ValueError(f"invalid JSON: {error}") from error
        if not isinstance(record, dict):
            raise ValueError("record must be a JSON object")
        return record

    def validate_header(self):
        header = self.header
        version = header.get("version")
        if type(version) is not int or version not in (1, 2, 3, 4, 5, 6):
            raise ValueError("unsupported format version (expected integer 1, 2, 3, 4, 5 or 6)")
        self.version = version
        if version == 5 and self.segment is None and not self.markers:
            raise ValueError("recording contains restore records (version 5): select one segment with --segment N "
                             "(0 = before the first restore, k = after the k-th restore)")
        if self.segment and version < 5:
            raise ValueError(f"recording has no restore records: only segment 0 exists, not {self.segment}")
        if self.markers and version != 6:
            raise ValueError(f"version {version} predates the frontier/checkpoint records of version 6; the run must "
                             "be re-recorded")
        keys = ("type", "format", "version", "identity", "platform", "scope", "schema")
        if version == 2:
            keys += ("events",)
        elif version >= 3:
            keys += ("input",) if version == 3 or "input" in header else ()
            keys += ("events",) if "events" in header else ()
            keys += ("audits",) if version >= 4 else ()
        require_keys(header, keys, "header")
        self.input = validate_input_header(header["input"]) if "input" in header else None
        self.input_end = None
        if header["type"] != "header" or header["format"] != "sk2-determinism":
            raise ValueError("expected sk2-determinism header")
        if version >= 4:
            self.audit = AuditValidator(header["audits"])
        if "events" in header:
            events = header["events"]
            require_keys(events, ("version", "kinds", "fields", "scope"), "events schema")
            if type(events["version"]) is not int or events["version"] != 1:
                raise ValueError("unsupported events schema version")
            if events["kinds"] != {str(key): value for key, value in EVENT_KINDS.items()}:
                raise ValueError("incompatible events kinds")
            if events["fields"] != list(EVENT_FIELDS):
                raise ValueError("incompatible events fields")
            if not isinstance(events["scope"], str) or not events["scope"]:
                raise ValueError("events.scope must be a nonempty string")
        require_keys(header["identity"], IDENTITY_FIELDS, "identity")
        for key in IDENTITY_FIELDS:
            if not isinstance(header["identity"][key], str):
                raise ValueError(f"identity.{key} must be a string")
        require_keys(header["platform"], PLATFORM_FIELDS, "platform")
        for key in ("architecture", "compiler"):
            if not isinstance(header["platform"][key], str):
                raise ValueError(f"platform.{key} must be a string")
        if type(header["platform"]["rounding_mode"]) is not int:
            raise ValueError("platform.rounding_mode must be an integer")
        if not isinstance(header["scope"], str) or not header["scope"]:
            raise ValueError("scope must be a nonempty string")
        require_keys(header["schema"], COLLECTIONS, "schema")
        self.groups = set()
        for collection in COLLECTIONS:
            descriptors = header["schema"][collection]
            if not isinstance(descriptors, list) or not descriptors:
                raise ValueError(f"schema.{collection} must be a nonempty descriptor array")
            names = set()
            for descriptor in descriptors:
                require_keys(descriptor, ("group", "name"), f"schema.{collection} descriptor")
                group, name = descriptor["group"], descriptor["name"]
                if not isinstance(group, str) or group not in GROUPS:
                    raise ValueError(f"unknown schema group {group!r}")
                if not isinstance(name, str) or not NAME.fullmatch(name):
                    raise ValueError(f"invalid field name in schema.{collection}")
                if name in names:
                    raise ValueError(f"duplicate field schema.{collection}.{name}")
                names.add(name)
                self.groups.add(group)

    def next_record(self):
        if self.finished:
            return None
        try:
            while True:
                record = self.read_record()
                if record.get("type") == "end":
                    self.validate_end(record)
                    self.finished = True
                    return None
                if record.get("type") in ("frontier", "checkpoint", "restore"):
                    self.validate_marker(record)
                    if self.markers:
                        return record
                    continue
                if self.expect_frontier is not None:
                    raise ValueError("the record after a restore record must be the frontier record of the restored "
                                     "frontier")
                if record.get("type") in AUDIT_TYPES:
                    if self.audit is None:
                        raise ValueError(f"{record['type']} requires a version 4 audits header")
                    self.audit.validate(record, self.last_line)
                elif record.get("type") == "event":
                    self.validate_event(record)
                else:
                    self.validate_tick(record)
                if self.segment is None or self.segment == self.restores:
                    if record["type"] == "tick":
                        self.selected_count += 1
                    return record
        except ValueError as error:
            raise self.error(str(error)) from error

    def validate_marker(self, record):
        """Version 6 frontier/checkpoint records and restore records (version 5 and 6). A restore record starts the next
        segment. The runtime rewound to a checkpoint, so the race/tick numbering, tick-frame order and input clock
        restart; running totals (footer counts, audit hash) continue."""
        kind = record["type"]
        if kind != "restore" and self.version != 6:
            raise ValueError(f"{kind} record requires a version 6 recording")
        if kind == "restore" and self.version not in (5, 6):
            raise ValueError("restore record requires a version 5 or 6 recording")
        require_keys(record, ("type", "completed", "logical_vis"), f"{kind} record")
        key = (integer(record["completed"], f"{kind}.completed", U64_MAX),
               integer(record["logical_vis"], f"{kind}.logical_vis", U64_MAX))
        if self.version == 6:
            if self.expect_frontier is not None:
                if kind != "frontier":
                    raise ValueError("the record after a restore record must be the frontier record of the restored "
                                     "frontier")
                if key != self.expect_frontier:
                    raise ValueError(f"restored frontier {key} differs from the restore record {self.expect_frontier}")
                self.expect_frontier = None
            elif kind == "restore":
                if key not in self.checkpoints:
                    raise ValueError(f"restore record {key} does not equal any earlier checkpoint record")
                if self.segment is None and not self.markers:
                    raise ValueError("recording contains restore records (version 6): select one segment with "
                                     "--segment N (0 = before the first restore, k = after the k-th restore)")
                self.expect_frontier = key
            elif self.last_mark is not None and (key[0] < self.last_mark[0] or key[1] < self.last_mark[1]):
                raise ValueError(f"{kind} record {key} moves completed or logical_vis backwards from {self.last_mark}")
            if kind != "restore":
                self.last_mark = key
            if kind == "checkpoint":
                self.checkpoints.add(key)
            self.marker_counts[kind] += 1
        if kind != "restore":
            return
        self.audit.rewind()
        self.restores += 1
        self.previous_race = self.previous_tick = self.tick_frame = None
        self.rewound = True

    def next_tick(self):
        while True:
            record = self.next_record()
            if record is None or record["type"] == "tick":
                return record

    def validate_event(self, record):
        if "events" not in self.header:
            raise ValueError("event requires an events schema in the header")
        require_keys(record, ("type", "seq", "kind", *EVENT_FIELDS), "event")
        integer(record["seq"], "event.seq")
        if record["seq"] != self.event_count:
            raise ValueError("noncontiguous event sequence")
        if not isinstance(record["kind"], str) or record["kind"] not in EVENT_KINDS.values():
            raise ValueError("unknown event kind")
        for name in EVENT_FIELDS:
            integer(record[name], f"event.{name}", UINT32_MAX)
        self.event_count += 1

    def validate_end(self, record):
        expected = ("type", "ticks", "complete")
        if "events" in self.header:
            expected += ("events",)
        if "input" in self.header and (record.get("complete") is True or "input" in record):
            expected += ("input",)
        if self.audit is not None:
            expected += ("audits",)
        if record.get("complete") is False:
            expected += ("reason",)
        require_keys(record, expected, "end footer")
        integer(record["ticks"], "end.ticks")
        if "events" in self.header:
            integer(record["events"], "end.events")
            if record["events"] != self.event_count:
                raise ValueError(f"footer event count {record['events']} does not match {self.event_count} records")
        if record["complete"] is not True:
            reason = record.get("reason")
            if not isinstance(reason, str) or not reason:
                raise ValueError("incomplete footer requires a nonempty reason")
            raise ValueError(f"incomplete recording: {reason}")
        if record["ticks"] != self.count:
            raise ValueError(f"footer tick count {record['ticks']} does not match {self.count} records")
        if self.expect_frontier is not None:
            raise ValueError("the recording ends right after a restore record, before its frontier record")
        if self.version == 5 and self.restores == 0:
            raise ValueError("a version 5 recording must contain at least one restore record")
        if self.segment is not None and self.segment > self.restores:
            raise ValueError(f"segment {self.segment} does not exist: the recording has {self.restores} restore "
                             f"records (segments 0..{self.restores})")
        if self.count == 0 and self.audit is None:
            raise ValueError("empty recording (zero ticks)")
        if self.audit is not None:
            self.audit.finish(record["audits"])
        if self.input is not None:
            self.input_end = validate_input_end(record["input"], self.input["mode"])
        try:
            extra = self.stream.readline()
        except (OSError, UnicodeError) as error:
            raise ValueError(f"cannot read after footer: {error}") from error
        if extra:
            self.line += 1
            raise ValueError("extra data after end footer")

    def validate_tick(self, record):
        require_keys(record, ("type", "race", "tick", "global_tick", "racers", "projectiles", "hashes", "values")
                     + (("frame", "phase") if self.audit is not None else ()), "tick")
        if record["type"] != "tick":
            raise ValueError("expected tick or end footer")
        race = integer(record["race"], "race")
        tick = integer(record["tick"], "tick")
        integer(record["global_tick"], "global_tick", UINT32_MAX)
        racers = integer(record["racers"], "racers", 16)
        projectiles = integer(record["projectiles"], "projectiles", 64)
        frame = None
        if self.audit is not None:
            frame = integer(record["frame"], "tick.frame", U64_MAX)
            if (self.audit.state != "post" or frame != self.audit.clock - 1
                    or self.audit.cursor != (frame, PHASE_RANK["post_input"])):
                raise ValueError("race tick is not at the current post_input cut of its input boundary")
            if record["phase"] != "post_input":
                raise ValueError("tick.phase must be post_input")
            if self.tick_frame is not None and frame <= self.tick_frame:
                raise ValueError("race tick frames must strictly increase")
            if record["global_tick"] != (frame + 1) & 0xFFFF:
                raise ValueError("tick.global_tick is not (frame + 1) mod 65536")
        if self.previous_race is None:
            if not self.rewound or self.last_tick is None:
                contiguous = race == 0 and tick == 0
            else:
                # First tick after a restore. The runtime rewinds race/tick to the checkpoint's numbering, so it may
                # repeat or go back to an earlier (race, tick): accept anything <= the last seen (race, tick) + 1 in
                # lexicographic order (or the start of the next race, for builds that do not rewind). A restore never
                # moves the numbering further forward than normal contiguity. After it, normal contiguity applies.
                last_race, last_tick = self.last_tick
                contiguous = ((race, tick) <= (last_race, last_tick + 1) or (race, tick) == (last_race + 1, 0))
            self.rewound = False
        else:
            contiguous = ((race == self.previous_race and tick == self.previous_tick + 1)
                          or (race == self.previous_race + 1 and tick == 0))
        if not contiguous:
            raise ValueError("noncontiguous race/tick sequence (must start at race 0, tick 0)")
        values = record["values"]
        schema = self.header["schema"]
        expected = len(schema["race"]) + racers * len(schema["player"]) + projectiles * len(schema["projectile"])
        if not isinstance(values, list) or len(values) != expected:
            raise ValueError(f"values must contain exactly {expected} words")
        hashes = record["hashes"]
        require_keys(hashes, sorted(self.groups), "hashes")
        for group, digest in hashes.items():
            if not isinstance(digest, str) or not HASH.fullmatch(digest):
                raise ValueError(f"hashes.{group} must be 16 lowercase hexadecimal digits")
        computed = dict.fromkeys(self.groups, FNV_OFFSET)
        for value, (group, _, _) in zip(values, fields(schema, racers, projectiles)):
            integer(value, "values word", UINT32_MAX)
            digest = computed[group]
            for shift in (24, 16, 8, 0):
                digest = ((digest ^ ((value >> shift) & 255)) * FNV_PRIME) & UINT64_MASK
            computed[group] = digest
        for group, digest in computed.items():
            if hashes[group] != f"{digest:016x}":
                raise ValueError(f"hash mismatch for {group}: recorded {hashes[group]}, computed {digest:016x}")
        self.count += 1
        self.previous_race, self.previous_tick = race, tick
        self.last_tick = (race, tick)
        if frame is not None:
            self.tick_frame = frame


INPUT_IDENTITY = ("tape_id", "format", "start_tick", "initial_save_hash", "initial_save_size")
INPUT_STRINGS = ("rom_hash", "mods_hash", "initial_save_hash")


def validate_input_header(value):
    """Descriptive extra keys (boot state, executable provenance) are allowed."""
    if not isinstance(value, dict):
        raise ValueError("input must be an object")
    missing = [key for key in ("mode", "format", "tape_id", "start_tick", "initial_save_size") + INPUT_STRINGS
               if key not in value]
    if missing:
        raise ValueError(f"input is missing {', '.join(missing)}")
    if value["mode"] not in ("record", "replay"):
        raise ValueError("input.mode must be record or replay")
    if type(value["format"]) is not int or value["format"] != 1:
        raise ValueError("unsupported input tape format")
    if not isinstance(value["tape_id"], str) or not HASH.fullmatch(value["tape_id"]):
        raise ValueError("input.tape_id must be 16 lowercase hexadecimal digits")
    integer(value["start_tick"], "input.start_tick", 65535)
    integer(value["initial_save_size"], "input.initial_save_size", UINT32_MAX)
    for key in INPUT_STRINGS:
        if not isinstance(value[key], str):
            raise ValueError(f"input.{key} must be a string")
    return value


def validate_input_end(value, mode):
    require_keys(value, ("mode", "tape_hash", "frames", "consumed", "complete", "error"), "footer input")
    if value["mode"] != mode:
        raise ValueError("footer input mode does not match the header")
    if not isinstance(value["tape_hash"], str) or not HASH.fullmatch(value["tape_hash"]):
        raise ValueError("input.tape_hash must be 16 lowercase hexadecimal digits")
    integer(value["frames"], "input.frames")
    integer(value["consumed"], "input.consumed")
    if not isinstance(value["error"], str):
        raise ValueError("input.error must be a string")
    if value["complete"] is not True or value["error"]:
        raise ValueError(f"incomplete input tape ({value['error'] or 'not marked complete'})")
    if value["frames"] == 0 or value["consumed"] != value["frames"]:
        raise ValueError("input tape was not consumed exactly (zero or partial frames)")
    return value


def compare_input(left, right, allow_identity_difference, incompatible):
    a, b = left.input, right.input
    if a is None and b is None:
        return
    if a is None or b is None:
        detail = "only one recording has controller-tape provenance (input)"
        if allow_identity_difference:
            print(f"WARNING: experimental identity override: {detail}", file=sys.stderr)
        else:
            incompatible.append(f"incompatible: {detail}; use --allow-identity-difference only for experiments")
        return
    if a["mode"] != b["mode"]:
        print(f"Input mode difference (allowed): LEFT={a['mode']}, RIGHT={b['mode']}", file=sys.stderr)
    for key in INPUT_IDENTITY:
        if a[key] != b[key]:
            incompatible.append(f"different input tape {key}: LEFT={a[key]!r}, RIGHT={b[key]!r}")
    for key in ("rom_hash", "mods_hash"):
        if a[key] != b[key]:
            detail = f"input.{key}: LEFT={a[key]!r}, RIGHT={b[key]!r}"
            if allow_identity_difference:
                print(f"WARNING: experimental identity override: {detail}", file=sys.stderr)
            else:
                incompatible.append(f"incompatible {detail}; use --allow-identity-difference only for experiments")


def first_difference(left, right, schema):
    for name in ("race", "tick", "racers", "projectiles"):
        if left[name] != right[name]:
            return (left["race"], left["tick"], "structure", name, left[name], right[name])
    candidate = None
    priority = len(GROUPS)
    for a, b, (group, prefix, name) in zip(left["values"], right["values"], fields(schema, left["racers"], left["projectiles"])):
        if a != b:
            rank = GROUPS.index(group)
            if rank < priority:
                candidate = (left["race"], left["tick"], group, f"{prefix}.{name}", a, b)
                priority = rank
    return candidate


def exact_value(value):
    low = value & UINT32_MAX
    signed = low if low < (1 << 31) else low - (1 << 32)
    suffix = "signed32" if value <= UINT32_MAX else "signed32(low32)"
    return f"0x{value:08x} ({suffix}={signed}, unsigned={value})"


AUDIT_MODES = {"inputs": ("inputs",), "messages": ("messages",), "all": ("inputs", "messages")}


def audit_value(value):
    if type(value) is int and value >= 0:
        return f"{value} (0x{value:x})"
    return repr(value)


def input_slots(record):
    """Named semantic input words: physical provenance and the run-local seq are excluded."""
    yield "fresh", record["fresh"]
    yield "present_mask", record["present_mask"]
    yield "connected_mask", record["connected_mask"]
    for index, pad in enumerate(record["pads"]):
        for name, value in zip(PAD_NAMES, pad):
            yield f"pads[{index}].{name}", value
    for index, row in enumerate(record["derived"]):
        for name, value in zip(DERIVED_NAMES, row):
            yield f"derived[{index}].{name}", value


def next_audit(reader, kind):
    """Advance to the next record of one audit KIND; every other record is still fully validated."""
    wanted = ("delivery",) if kind == "messages" else ("input_before", "input_after")
    while True:
        record = reader.next_record()
        if record is None or record["type"] in wanted:
            return record


class AuditComparison:
    """One audit kind of two recordings in lockstep; only the current pair is ever buffered."""

    def __init__(self, kind):
        self.kind = kind
        self.first = None
        self.compared = 0
        self.unknown = 0
        self.physical = None
        self.segment = [None, 0]

    def step(self, a, b):
        if self.first is not None or (a is None and b is None):
            return
        if a is None or b is None:
            record = a if b is None else b
            self.first = {"record": record["type"], "frame": record["frame"], "phase": record["phase"],
                          "field": "audit_length", "left": None, "right": None,
                          "note": f"{'LEFT' if a is None else 'RIGHT'} ended before this record "
                                  "(both recordings are complete; a matching prefix is not equality)"}
            return
        self.first = self.compare_pair(a, b)
        if self.first is None:
            self.compared += 1

    def compare_pair(self, a, b):
        if self.kind == "inputs":
            for name in ("type", "frame", "phase"):
                if a[name] != b[name]:
                    return {"record": a["type"], "frame": a["frame"], "phase": a["phase"], "field": name,
                            "left": a[name], "right": b[name], "note": ""}
            for (name, x), (_, y) in zip(input_slots(a), input_slots(b)):
                if x != y:
                    return {"record": a["type"], "frame": a["frame"], "phase": a["phase"], "field": name,
                            "left": x, "right": y, "note": ""}
            if self.physical is None:
                for name in ("fresh", "pending", "index"):
                    if a["physical"][name] != b["physical"][name]:
                        self.physical = (a["type"], a["frame"], a["phase"], name,
                                         a["physical"][name], b["physical"][name])
                        break
            return None
        key_a, key_b = (a["frame"], PHASE_RANK[a["phase"]]), (b["frame"], PHASE_RANK[b["phase"]])
        if key_a != key_b:
            low = a if key_a < key_b else b
            return {"record": "delivery", "frame": low["frame"], "phase": low["phase"], "field": "delivery_presence",
                    "left": f"delivery at frame {a['frame']} {a['phase']}",
                    "right": f"delivery at frame {b['frame']} {b['phase']}",
                    "note": f"{'LEFT' if key_a < key_b else 'RIGHT'} observed an extra delivery in this frame/phase"}
        if self.segment[0] != key_a:
            self.segment = [key_a, 0]
        index = self.segment[1]
        self.segment[1] += 1
        for name in DELIVERY_SEMANTIC:
            if a[name] != b[name]:
                return {"record": "delivery", "frame": a["frame"], "phase": a["phase"],
                        "field": f"delivery[{index}].{name}", "left": a[name], "right": b[name], "note": ""}
        if a["producer_role"] == 0:
            self.unknown += 1
        return None


def report_audits(results):
    labels = {"inputs": "input", "messages": "message"}
    status = 0
    compared_any = False
    for kind, outcome in results.items():
        comparison = outcome.comparison
        if comparison.physical is not None:
            record, frame, phase, name, a, b = comparison.physical
            print(f"Physical input provenance difference (allowed, not semantic): frame={frame} phase={phase} "
                  f"{record} physical.{name}: LEFT={a!r}, RIGHT={b!r}", file=sys.stderr)
        found = comparison.first
        if found is None:
            if comparison.compared == 0:
                print(f"NOT COMPARED (audit {kind}): both recordings are valid but contain no {labels[kind]} "
                      "audit records to compare.")
            elif kind == "inputs":
                compared_any = True
                print(f"MATCH (audit inputs): {comparison.compared // 2} input boundaries (before/after pairs) compared by "
                      "absolute frame and phase; applied pads and derived words only (physical provenance and "
                      "sequence numbers excluded). Selected race state was not compared; not proof of full determinism.")
            else:
                compared_any = True
                note = ""
                if comparison.unknown:
                    note = (f" {comparison.unknown} compared deliveries have unknown producer identity; for those, "
                            "equality covers only message, queue and consumer-side fields.")
                print(f"MATCH (audit messages): {comparison.compared} delivery observations compared in observed "
                      "order by frame and phase on logical identity, queue lifetime, outcome and consumer site "
                      "(correlation, drain ordinal and sequence excluded). Delivered means inserted into a guest queue, "
                      f"not consumed by its receiver; not proof of full determinism.{note}")
            continue
        status = 1
        print(f"First observed {labels[kind]}-audit divergence: frame={found['frame']} phase={found['phase']} "
              f"record={found['record']} field={found['field']}")
        if found["field"] != "audit_length":
            print(f"  LEFT  {audit_value(found['left'])}")
            print(f"  RIGHT {audit_value(found['right'])}")
        if found["note"]:
            print(f"  {found['note']}")
        print("  Aligned by absolute input frame and phase, not race-local ticks; earliest audit evidence, "
              "not a proven root cause.")
    if status == 0 and not compared_any:
        return 3
    return status


def run_pass(paths, allow_identity_difference, audit, segments=(None, None)):
    """One streaming pass: selected state (audit None) or a single audit kind."""
    errors = []
    readers = [None, None]
    incompatible = []
    first = None
    length_difference = None
    comparison = AuditComparison(audit) if audit is not None else None
    with ExitStack() as stack:
        for index, path in enumerate(paths):
            try:
                stream = stack.enter_context(Path(path).open("r", encoding="utf-8", newline=""))
                readers[index] = TraceReader(stream, path, segments[index])
            except (OSError, ValueError) as error:
                errors.append(str(error))
        left, right = readers
        if left is not None and right is not None:
            if left.header["schema"] != right.header["schema"]:
                incompatible.append("incompatible schemas (the identity override never permits schema differences)")
            for key in IDENTITY_FIELDS:
                a, b = left.header["identity"][key], right.header["identity"][key]
                if a != b:
                    detail = f"identity.{key}: LEFT={a!r}, RIGHT={b!r}"
                    if allow_identity_difference:
                        print(f"WARNING: experimental identity override: {detail}", file=sys.stderr)
                    else:
                        incompatible.append(f"incompatible {detail}; use --allow-identity-difference only for experiments")
            for key in PLATFORM_FIELDS:
                a, b = left.header["platform"][key], right.header["platform"][key]
                if a != b:
                    print(f"Platform difference (allowed): {key}: LEFT={a!r}, RIGHT={b!r}", file=sys.stderr)
            compare_input(left, right, allow_identity_difference, incompatible)
            if audit is not None:
                for name, reader in (("LEFT", left), ("RIGHT", right)):
                    if reader.audit is None:
                        incompatible.append(f"{name} is not a version 4 recording with audits; --audit requires both")
                if left.audit is not None and right.audit is not None and left.audit.header != right.audit.header:
                    incompatible.append("incompatible audits schemas")
            elif (left.audit is None) != (right.audit is None):
                incompatible.append("a version 4 recording (absolute frame alignment) cannot be state-compared with a "
                                    "legacy version 1-3 recording; no frames are invented")
        aligned = (audit is None and left is not None and right is not None
                   and left.audit is not None and right.audit is not None)
        active = [reader is not None for reader in readers]
        while any(active):
            if audit is not None:
                current = [None, None]
                for index, reader in enumerate(readers):
                    if active[index]:
                        try:
                            current[index] = next_audit(reader, audit)
                            if current[index] is None:
                                active[index] = False
                        except TraceError as error:
                            errors.append(str(error))
                            active[index] = False
                if not errors and not incompatible:
                    comparison.step(*current)
                current = None
                continue
            # Release the preceding pair before parsing another record from either file.
            ticks = [None, None]
            for index, reader in enumerate(readers):
                if active[index]:
                    try:
                        ticks[index] = reader.next_tick()
                        if ticks[index] is None:
                            active[index] = False
                    except TraceError as error:
                        errors.append(str(error))
                        active[index] = False
            if not errors and not incompatible:
                a, b = ticks
                if first is not None or length_difference is not None:
                    pass
                elif a is not None and b is not None:
                    if not aligned or a["frame"] == b["frame"]:
                        first = first_difference(a, b, left.header["schema"])
                    elif a["frame"] < b["frame"]:
                        first = (a["race"], a["tick"], "structure", "frame", a["frame"], b["frame"])
                    else:
                        first = (b["race"], b["tick"], "structure", "frame", a["frame"], b["frame"])
                elif (a is None) != (b is None):
                    record = a if a is not None else b
                    side = "RIGHT" if a is not None else "LEFT"
                    length_difference = (record["race"], record["tick"], side)
            # Local aliases must not retain ticks while the next pair is read.
            ticks = None
            a = b = record = None
    if not errors and not incompatible and left.input_end is not None and right.input_end is not None:
        for key in ("tape_hash", "frames", "consumed"):
            a, b = left.input_end[key], right.input_end[key]
            if a != b:
                incompatible.append(f"different input tape result {key}: LEFT={a!r}, RIGHT={b!r}")
    return SimpleNamespace(errors=errors, incompatible=incompatible, first=first, length=length_difference,
                           left=left, right=right, comparison=comparison)


def compare(paths, allow_identity_difference=False, audit=None, segments=(None, None)):
    results = {}
    for kind in (AUDIT_MODES[audit] if audit is not None else (None,)):
        outcome = run_pass(paths, allow_identity_difference, kind, segments)
        if outcome.errors or outcome.incompatible:
            for error in outcome.errors + outcome.incompatible:
                print(f"ERROR: {error}", file=sys.stderr)
            return 2
        results[kind] = outcome
    if audit is not None:
        return report_audits(results)
    outcome = results[None]
    first, length_difference, left, right = outcome.first, outcome.length, outcome.left, outcome.right
    if first is not None:
        race, tick, group, field, a, b = first
        category = {"inputs": "applied-input mismatch", "rng": "RNG-state mismatch", "structure": "structural mismatch"}.get(group, "state mismatch")
        print(f"First observed divergence: race={race} tick={tick} subsystem={group} field={field}")
        print(f"  LEFT  {exact_value(a)}")
        print(f"  RIGHT {exact_value(b)}")
        print(f"  {category}; earliest selected-field evidence, not a proven root cause.")
        return 1
    if length_difference is not None:
        race, tick, side = length_difference
        print(f"First observed divergence: race={race} tick={tick} subsystem=structure field=trace_length")
        print(f"  {side} ended before this tick; LEFT ticks={left.selected_count}, RIGHT ticks={right.selected_count}.")
        print(f"  LEFT  {exact_value(left.selected_count)}")
        print(f"  RIGHT {exact_value(right.selected_count)}")
        print("  Both recordings are complete; a matching prefix is not equality. Not a proven root cause.")
        return 1
    if left.selected_count == 0 and right.selected_count == 0:
        print("NOT COMPARED: both recordings are valid but contain zero selected race ticks, so selected-state "
              "comparison is vacuous. Use --audit inputs (or messages/all) to compare their audit records.")
        return 3
    suffix = ""
    if left.audit is not None or right.audit is not None:
        suffix = " Audit records were validated but not compared (use --audit)."
    print(f"MATCH: {left.selected_count} ticks; selected race state only, not proof of full determinism. "
          f"Events are context only, not equality evidence.{suffix}")
    return 0


def segment_number(text):
    try:
        return integer(int(text, 0), "segment")
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error)) from error


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("left", metavar="LEFT")
    parser.add_argument("right", metavar="RIGHT")
    parser.add_argument("--allow-identity-difference", action="store_true",
                        help="allow build/ROM/mod/version differences with an experimental warning; never schema differences")
    parser.add_argument("--audit", choices=sorted(AUDIT_MODES),
                        help="compare version 4 audit records (applied input by absolute frame/phase, or logical message "
                             "delivery) instead of selected race state; both files are still fully validated")
    parser.add_argument("--segment", type=segment_number, metavar="N",
                        help="required for a marked recording (version 5, written after a checkpoint restore): compare only "
                             "segment N of both files (0 = records before the first restore record, k = records between the "
                             "k-th and (k+1)-th restore records; each file is still validated in full). On an unmarked "
                             "recording only 0 exists")
    parser.add_argument("--right-segment", type=segment_number, metavar="M",
                        help="segment of RIGHT when it differs from --segment (default: the same)")
    args = parser.parse_args(argv)
    if args.segment is None and args.right_segment is not None:
        parser.error("--right-segment requires --segment")
    right = args.segment if args.right_segment is None else args.right_segment
    return compare((args.left, args.right), args.allow_identity_difference, args.audit, (args.segment, right))


if __name__ == "__main__":
    sys.exit(main())
