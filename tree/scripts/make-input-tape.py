#!/usr/bin/env python3
"""Author (or dump) an SK2 input tape: per-frame, per-pad controller input -> the standard tape format.

A tape is what SK2_INPUT_REPLAY replays and what the rollback session (SK2_ROLLBACK_SOURCE=tape:<path>) uses as its scripted
input. The Story route mirrors one input bundle on all four pads; multiplayer needs four distinct players, which this tool
writes by hand from a small JSON or CSV description. The output is byte-for-byte what the game's own recorder writes (same
header, 23-byte records, FNV-1a-64 footer), so any replay/validation in the game accepts it - provided the identity in the
header matches the run (ROM, mods, save, build): take it from a tape recorded in that same setup with --identity-from, or
spell it out.

  make-input-tape.py author --output OUT.tape --frames FRAMES.json|FRAMES.csv --identity-from RECORDED.tape
  make-input-tape.py author --output OUT.tape --frames FRAMES.csv --rom-hash H --mods-hash H --build-hash H \\
        --build-version V --save-hash H --save-size N [--start-tick T] [--length N] [--hold]
  make-input-tape.py dump TAPE [--output FRAMES.json]     # the inverse: a tape as the JSON this tool reads

JSON: {"frames": [FRAME, ...]} or a bare list. FRAME = {"pads": [PAD x4], "fresh": bool, "present": 0..15,
"connected": 0..15, "repeat": N}. PAD = {"buttons": 0..65535, "x": -128..127, "y": -128..127, "error": 0..255}, null or
missing = neutral (all zero). "repeat" holds the frame for N frames (default 1). Defaults: fresh = (frame index != 0) (what a
live run records), present = connected = 15.

CSV: header "frame,pad,buttons,x,y" plus optional columns error, fresh, present, connected (fresh/present/connected are
frame-level: give them on any row of the frame; they must agree). One row per (frame, pad). Frames must be 0..N-1; a pad with
no row in a frame is neutral. With --hold a frame with no rows repeats the previous frame, and a pad with no row repeats its
own previous value (so a file can list only the changes). --length N extends the tape to N frames by holding the last one.

Exit status: 0 success, 2 invalid input or refused output (nothing is written; an existing output is never overwritten).
"""

import argparse
import csv
import json
import secrets
import struct
import sys
from pathlib import Path

HEADER_MAGIC = b"SK2INPUT"
FOOTER_MAGIC = b"SK2INEND"
FORMAT_VERSION = 1
RECORD_SIZE = 3 + 4 * 5
FOOTER_SIZE = 24
MAX_TAPE_BYTES = 64 << 20
FNV_BASIS = 14695981039346656037
FNV_PRIME = 1099511628211
PADS = 4
MASK64 = (1 << 64) - 1


class Invalid(Exception):
    pass


def fnv(data, state=FNV_BASIS):
    for byte in data:
        state = ((state ^ byte) * FNV_PRIME) & MASK64
    return state


def integer(value, low, high, what):
    if type(value) is not int or not low <= value <= high:
        raise Invalid(f"{what} must be an integer in {low}..{high}, got {value!r}")
    return value


def pad_entry(raw, what):
    """(buttons, x, y, error) from a JSON pad object (None = neutral)."""
    if raw is None:
        return (0, 0, 0, 0)
    if not isinstance(raw, dict):
        raise Invalid(f"{what} must be an object or null")
    unknown = set(raw) - {"buttons", "x", "y", "error"}
    if unknown:
        raise Invalid(f"{what} has unknown fields: {', '.join(sorted(unknown))}")
    return (integer(raw.get("buttons", 0), 0, 65535, f"{what}.buttons"),
            integer(raw.get("x", 0), -128, 127, f"{what}.x"),
            integer(raw.get("y", 0), -128, 127, f"{what}.y"),
            integer(raw.get("error", 0), 0, 255, f"{what}.error"))


def neutral_frame(index):
    return {"fresh": index != 0, "present": 15, "connected": 15, "pads": [(0, 0, 0, 0)] * PADS}


def frames_from_json(text):
    try:
        document = json.loads(text)
    except ValueError as error:
        raise Invalid(f"the frames file is not JSON: {error}") from error
    items = document.get("frames") if isinstance(document, dict) else document
    if not isinstance(items, list) or not items:
        raise Invalid('the JSON must be a non-empty list of frames or {"frames": [...]}')
    frames = []
    for number, item in enumerate(items):
        what = f"frame entry {number}"
        if not isinstance(item, dict):
            raise Invalid(f"{what} must be an object")
        unknown = set(item) - {"pads", "fresh", "present", "connected", "repeat"}
        if unknown:
            raise Invalid(f"{what} has unknown fields: {', '.join(sorted(unknown))}")
        pads = item.get("pads", [])
        if not isinstance(pads, list) or len(pads) > PADS:
            raise Invalid(f"{what}.pads must be a list of at most {PADS} pads")
        pads = list(pads) + [None] * (PADS - len(pads))
        repeat = integer(item.get("repeat", 1), 1, MAX_TAPE_BYTES // RECORD_SIZE, f"{what}.repeat")
        if (len(frames) + repeat) * RECORD_SIZE > MAX_TAPE_BYTES:
            raise Invalid("the tape would exceed the 64 MiB limit")
        for _ in range(repeat):
            index = len(frames)
            frame = neutral_frame(index)
            if "fresh" in item:
                if type(item["fresh"]) is not bool:
                    raise Invalid(f"{what}.fresh must be a boolean")
                frame["fresh"] = item["fresh"]
            for name in ("present", "connected"):
                if name in item:
                    frame[name] = integer(item[name], 0, 15, f"{what}.{name}")
            frame["pads"] = [pad_entry(raw, f"{what}.pads[{slot}]") for slot, raw in enumerate(pads)]
            frames.append(frame)
            if len(frames) * RECORD_SIZE > MAX_TAPE_BYTES:
                raise Invalid("the tape would exceed the 64 MiB limit")
    return frames


def parse_bool(text, what):
    if text.strip().lower() in ("1", "true", "yes"):
        return True
    if text.strip().lower() in ("0", "false", "no"):
        return False
    raise Invalid(f"{what} must be true or false, got {text!r}")


def frames_from_csv(text, hold):
    reader = csv.DictReader(text.splitlines())
    columns = set(reader.fieldnames or [])
    missing = {"frame", "pad", "buttons", "x", "y"} - columns
    if missing:
        raise Invalid(f"the CSV needs columns frame,pad,buttons,x,y (missing: {', '.join(sorted(missing))})")
    extra = columns - {"frame", "pad", "buttons", "x", "y", "error", "fresh", "present", "connected"}
    if extra:
        raise Invalid(f"the CSV has unknown columns: {', '.join(sorted(extra))}")
    by_frame = {}
    for line, row in enumerate(reader, start=2):
        what = f"CSV line {line}"
        try:
            number = int(row["frame"], 0)
            pad = int(row["pad"], 0)
            values = (int(row["buttons"], 0), int(row["x"], 0), int(row["y"], 0), int(row.get("error") or "0", 0))
        except (TypeError, ValueError) as error:
            raise Invalid(f"{what}: {error}") from error
        integer(number, 0, MAX_TAPE_BYTES // RECORD_SIZE, f"{what} frame")
        integer(pad, 0, PADS - 1, f"{what} pad")
        entry = (integer(values[0], 0, 65535, f"{what} buttons"), integer(values[1], -128, 127, f"{what} x"),
                 integer(values[2], -128, 127, f"{what} y"), integer(values[3], 0, 255, f"{what} error"))
        record = by_frame.setdefault(number, {"pads": {}, "fresh": None, "present": None, "connected": None})
        if pad in record["pads"]:
            raise Invalid(f"{what}: pad {pad} appears twice in frame {number}")
        record["pads"][pad] = entry
        for name in ("fresh", "present", "connected"):
            text_value = (row.get(name) or "").strip()
            if not text_value:
                continue
            value = parse_bool(text_value, f"{what} {name}") if name == "fresh" else integer(int(text_value, 0), 0, 15, f"{what} {name}")
            if record[name] is not None and record[name] != value:
                raise Invalid(f"{what}: {name} of frame {number} disagrees with an earlier row")
            record[name] = value
    if not by_frame:
        raise Invalid("the CSV has no rows")
    count = max(by_frame) + 1
    frames = []
    for index in range(count):
        frame = neutral_frame(index)
        if hold and frames:  # carry the previous frame's pads and masks; `fresh` keeps its own default
            frame["pads"] = list(frames[-1]["pads"])
            frame["present"], frame["connected"] = frames[-1]["present"], frames[-1]["connected"]
        record = by_frame.get(index)
        if record is None:
            if not hold:
                raise Invalid(f"frame {index} has no rows (use --hold to repeat the previous frame)")
            frames.append(frame)
            continue
        for pad in range(PADS):
            if pad in record["pads"]:
                frame["pads"][pad] = record["pads"][pad]
            elif not hold or not frames:
                frame["pads"][pad] = (0, 0, 0, 0)
        for name in ("fresh", "present", "connected"):
            if record[name] is not None:
                frame[name] = record[name]
        frames.append(frame)
    return frames


def encode_record(frame):
    out = bytearray([1 if frame["fresh"] else 0, frame["present"], frame["connected"]])
    for buttons, x, y, error in frame["pads"]:
        out += struct.pack("<Hbb", buttons, x, y) + bytes([error])
    assert len(out) == RECORD_SIZE
    return bytes(out)


def text_field(value, what):
    data = value.encode("ascii", errors="strict") if value.isascii() else None
    if data is None or len(data) > 255 or any(byte < 0x20 or byte > 0x7E for byte in data):
        raise Invalid(f"{what} must be printable ASCII of at most 255 bytes")
    return bytes([len(data)]) + data


def encode_header(identity, tape_id, start_tick):
    out = bytearray(HEADER_MAGIC)
    out += struct.pack("<IQHI", FORMAT_VERSION, tape_id, start_tick, identity["save_size"])
    for name in ("rom_hash", "mods_hash", "build_hash", "build_version", "save_hash"):
        out += text_field(identity[name], name)
    return bytes(out)


def parse_tape(data):
    """(identity, tape_id, start_tick, frames) of a tape, fully validated; Invalid if it is not a well-formed tape."""
    if len(data) < len(HEADER_MAGIC) + FOOTER_SIZE or data[:8] != HEADER_MAGIC:
        raise Invalid("not an SK2 input tape (bad magic)")
    version, tape_id, start_tick, save_size = struct.unpack_from("<IQHI", data, 8)
    if version != FORMAT_VERSION:
        raise Invalid("unsupported input tape version")
    at = 8 + 4 + 8 + 2 + 4
    identity = {"save_size": save_size}
    for name in ("rom_hash", "mods_hash", "build_hash", "build_version", "save_hash"):
        if at >= len(data):
            raise Invalid("input tape header is truncated")
        size = data[at]
        if at + 1 + size > len(data):
            raise Invalid("input tape header is truncated")
        identity[name] = data[at + 1:at + 1 + size].decode("ascii", errors="replace")
        at += 1 + size
    body = len(data) - at
    if body < FOOTER_SIZE or (body - FOOTER_SIZE) % RECORD_SIZE:
        raise Invalid("input tape size does not match whole records and footer")
    count = (body - FOOTER_SIZE) // RECORD_SIZE
    footer = data[at + count * RECORD_SIZE:]
    if footer[:8] != FOOTER_MAGIC or count == 0:
        raise Invalid("input tape has no complete footer or no ticks")
    footer_count, footer_hash = struct.unpack_from("<QQ", footer, 8)
    if footer_count != count or footer_hash != fnv(data[:at + count * RECORD_SIZE]):
        raise Invalid("input tape footer count or integrity hash mismatch")
    frames = []
    for index in range(count):
        record = data[at + index * RECORD_SIZE:at + (index + 1) * RECORD_SIZE]
        if record[0] > 1 or record[1] > 15 or record[2] > 15:
            raise Invalid("input tape contains a malformed record")
        pads = []
        for pad in range(PADS):
            buttons, x, y = struct.unpack_from("<Hbb", record, 3 + 5 * pad)
            pads.append((buttons, x, y, record[3 + 5 * pad + 4]))
        frames.append({"fresh": bool(record[0]), "present": record[1], "connected": record[2], "pads": pads})
    return identity, tape_id, start_tick, frames


def build_tape(identity, frames, tape_id, start_tick):
    header = encode_header(identity, tape_id, start_tick)
    body = header + b"".join(encode_record(frame) for frame in frames)
    if len(body) + FOOTER_SIZE > MAX_TAPE_BYTES:
        raise Invalid("the tape would exceed the 64 MiB limit")
    return body + FOOTER_MAGIC + struct.pack("<QQ", len(frames), fnv(body))


def write_new(path, data):
    try:
        with open(path, "xb") as out:
            out.write(data)
    except FileExistsError as error:
        raise Invalid(f"{path} already exists; nothing is overwritten") from error
    except OSError as error:
        raise Invalid(f"cannot write {path}: {error}") from error


def read_bytes(path, what):
    try:
        return path.read_bytes()
    except OSError as error:
        raise Invalid(f"cannot read {what} {path}: {error}") from error


def author(args):
    frames_path = args.frames
    text = read_bytes(frames_path, "frames file").decode("utf-8", errors="strict")
    fmt = args.format or ("csv" if frames_path.suffix.lower() == ".csv" else "json")
    frames = frames_from_csv(text, args.hold) if fmt == "csv" else frames_from_json(text)
    if args.length is not None:
        if args.length < len(frames) and not args.truncate:
            raise Invalid(f"--length {args.length} is shorter than the {len(frames)} frames given (use --truncate)")
        frames = frames[:args.length]
        while len(frames) < args.length:
            frames.append(dict(frames[-1], pads=list(frames[-1]["pads"])))
    if args.identity_from:
        identity, _, start_tick, _ = parse_tape(read_bytes(args.identity_from, "identity tape"))
        if args.start_tick is not None:
            start_tick = args.start_tick
    else:
        needed = ("rom_hash", "mods_hash", "build_hash", "build_version", "save_hash", "save_size")
        missing = [name for name in needed if getattr(args, name) is None]
        if missing:
            raise Invalid("give --identity-from TAPE or all of " + " ".join("--" + name.replace("_", "-") for name in needed) +
                          " (missing: " + ", ".join("--" + name.replace("_", "-") for name in missing) + ")")
        identity = {name: getattr(args, name) for name in needed}
        start_tick = args.start_tick or 0
    integer(start_tick, 0, 65535, "--start-tick")
    integer(identity["save_size"], 0, 0xFFFFFFFF, "--save-size")
    tape_id = args.tape_id if args.tape_id is not None else (secrets.randbits(64) or 1)
    integer(tape_id, 1, MASK64, "--tape-id")
    data = build_tape(identity, frames, tape_id, start_tick)
    parse_tape(data)  # never write something the reader would refuse
    write_new(args.output, data)
    print(json.dumps({"output": str(args.output), "frames": len(frames), "tape_id": tape_id, "start_tick": start_tick,
                      "bytes": len(data)}, sort_keys=True))
    return 0


def dump(args):
    identity, tape_id, start_tick, frames = parse_tape(read_bytes(args.tape, "tape"))
    document = {"identity": identity, "tape_id": tape_id, "start_tick": start_tick, "frames": [
        {"fresh": frame["fresh"], "present": frame["present"], "connected": frame["connected"],
         "pads": [{"buttons": b, "x": x, "y": y, "error": e} for b, x, y, e in frame["pads"]]} for frame in frames]}
    text = json.dumps(document, indent=1, sort_keys=True) + "\n"
    if args.output:
        write_new(args.output, text.encode("utf-8"))
    else:
        sys.stdout.write(text)
    return 0


def non_negative(text):
    try:
        value = int(text, 0)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"invalid integer {text!r}") from error
    if value < 0:
        raise argparse.ArgumentTypeError("must not be negative")
    return value


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    make = commands.add_parser("author", help="write a tape from a JSON/CSV frames file")
    make.add_argument("--output", type=Path, required=True, metavar="FILE", help="new tape (must not exist)")
    make.add_argument("--frames", type=Path, required=True, metavar="FILE", help="JSON or CSV frames description")
    make.add_argument("--format", choices=("json", "csv"), help="default: by extension")
    make.add_argument("--identity-from", type=Path, metavar="TAPE", help="copy ROM/mod/save/build identity and start tick")
    make.add_argument("--rom-hash")
    make.add_argument("--mods-hash")
    make.add_argument("--build-hash")
    make.add_argument("--build-version")
    make.add_argument("--save-hash")
    make.add_argument("--save-size", type=non_negative)
    make.add_argument("--start-tick", type=non_negative, help="default: the identity tape's, else 0")
    make.add_argument("--tape-id", type=non_negative, help="default: random")
    make.add_argument("--length", type=non_negative, help="hold the last frame to reach N frames")
    make.add_argument("--truncate", action="store_true", help="allow --length shorter than the frames given")
    make.add_argument("--hold", action="store_true", help="CSV: absent frames/pads repeat the previous value")
    inspect = commands.add_parser("dump", help="print a tape as JSON (identity, frames)")
    inspect.add_argument("tape", type=Path)
    inspect.add_argument("--output", type=Path, metavar="FILE", help="new file instead of stdout")
    args = parser.parse_args(argv)
    try:
        return author(args) if args.command == "author" else dump(args)
    except Invalid as error:
        print(f"invalid: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
