#!/usr/bin/env python3
"""Control a SnowboardKids2Recompiled run started with deterministic frame stepping.

Launch the game with SK2_FRAME_STEP=1, SK2_FRAME_STEP_CONTROL=<control file> and
SK2_FRAME_STEP_STATUS=<status file>, using a fresh private directory per game
process (the status file and its .tmp must not exist; the control file may be
absent). Only one controller may write the control file.

Each command atomically replaces the control file with the next sequence number,
one above the status file's. A command still unconsumed (control sequence above the
status sequence, or no status yet) is never overwritten: replacing it would silently
lose it, so the next command fails with exit 2. The tool never resends a command:
after a timeout, read `status` before deciding anything. An empty, non-JSON or
sequence-less control file is foreign and is never overwritten either. `status`
only reads. A command is acknowledged when the status file reports its sequence;
that says it was parsed, not that the pause frontier or step has completed. Unless
--wait is given, `pause` waits for mode paused, `continue` for running or stepping,
and `step N` for mode paused with exactly N more completed whole frames and nothing
pending (more than N is an error, exit 2). Only `paused` certifies the frontier.
Once the game reports stopped, nothing counts as success, even an acknowledged
command: a stopped status with a nonempty error is a runtime failure (exit 2) and a
normal stop ends the wait with exit 1 (a command already sent stays unconsumed; it
is not resent). An error in any other mode is just the reply to the status's own
sequence and rejects only our command. `status` is read-only and prints whatever
record is there, including a terminal one, with exit 0.

Checkpoint and restore (in-memory slot, paused frontier only; the game must run with SK2_FRAME_STEP_CONTROL and
status as above): `checkpoint` saves the slot; `restore` rewinds to it; `restore --verify-only` compares and changes
nothing. Each is refused unless the status says paused (exit 1, nothing sent). Goals: `checkpoint` = acknowledged,
mode paused, checkpoint.saves increased and checkpoint.last saved; `restore` = acknowledged, mode paused,
checkpoint.restores increased and completed equal to checkpoint.completed (`--verify-only`: checkpoint.last verified
for this command's sequence). checkpoint.last refused or failed for this command's sequence is exit 2 with the
runtime's error text on stderr (a refusal changed nothing and is not a timeout). A status without the additive
`checkpoint` object (an older runtime) reads as no checkpoint activity, so those commands then just time out.

Speculative input override (Gate H corrected resimulation; the game must run with SK2_CHECKPOINT=1 and SK2_INPUT_REPLAY,
paused frontier only, otherwise exit 1 with nothing sent / exit 2 from the runtime's rejection): `override FIRST COUNT
(--neutral | --pad INDEX BUTTONS X Y ...)` replaces what the guest receives for tape frames FIRST..FIRST+COUNT-1
(buttons u16, stick x/y i8; `--pad` may repeat for pads 0..3, pads not named keep the tape's; `--neutral` zeroes all four);
`override-clear` removes every override. Goal: acknowledged, mode paused and the status's input_override.ranges list the
range (resp. is empty). A restore does not clear overrides: send `override-clear` explicitly. The additive status object
`input_override` is {enabled, ranges:[{first,count,pads:[null|{buttons,x,y}]*4}], applied_frames}.

Hidden frames (SK2_FRAME_STEP=1; simulation unchanged, only output is dropped): `step N --hidden M` runs N whole frames
of which the first M are hidden output (their display lists are not drawn, their screen updates and audio are not
presented/queued; completions, ordering and logical audio are exactly those of a visible frame). M is 0..N; `--hidden N`
hides all of them. The display list a frame builds is drawn in the next frame's window, so a batch from frontier c hides
the lists built by frames c..c+M-1 and the batch's own last list is drawn by the next one. The additive status objects are
`hidden` {frames, display_lists_skipped, display_lists_rendered_anyway, screen_updates_skipped, audio_buffers_muted,
pending} and `renderer` {render_to_ram ("disabled" in step mode), guest_write_calls, guest_write_bytes}. A status without
a `hidden` object (an older runtime) cannot hide frames: `--hidden M` with M > 0 then sends nothing (exit 1).

Rollback session (SK2_ROLLBACK_SESSION=1, multiplayer modes only; see README): the session owns the frame schedule, so only
`pause` (honoured at the next tick boundary) and `continue` work; `step`, `checkpoint`, `restore`, `override` and
`override-clear` are rejected by the runtime ("rollback session active: <command> is not available", exit 2). The additive
status object `session` is validated tolerantly: {enabled, state (off|boot|assigning|connecting|starting|running|paused|done|halted|stopped), source, delay
[4], window, period_us, tick, head, committed_through, committed_records, in_flight_predicted, rollbacks, pad_mispredictions
[4], depth_histogram [...], resim_frames, hidden_frames, visible_frames, checkpoints, checkpoint_refusals, restores,
restore_refusals, deep_rollbacks, stalled_ticks, catchup_steps, deadline_misses, deadline_resets, ring_regrows,
ring_invalidations, ring_gaps, unsafe_steps, uncorrectable, committed_ok, last_refusal, error, work_ms {median, p95, max,
last}}. A halted session publishes mode paused with session.state halted and the reason in session.error. A net session
(SK2_ROLLBACK_FEED=net) adds `feed` ("net") and `net` {transport, self, endpoints, port_owner [4], input_delay, hash_every,
lead, stretched_ticks, stretch_total_us, held_ticks, hashes_taken, hashes_submitted, hashes_skipped, hash_submitted_frame,
malformed, foreign, peers [{endpoint, linked, ready, started, silent, gone, rtt_us, rtt_min_us, local_advantage,
remote_advantage, lag_last, lag_max, datagrams_*, bytes_*, frames_*, repair_*, hashes_compared, hash_verified,
hash_verified_frame}]}; `pause` is not available there (the runtime leaves the reason in session.last_refusal).

`quit` asks the game to exit through its normal shutdown (a session's committed tape is finalised, logs are closed); it is
accepted at a paused frontier, while running and during a session. It waits for the game to report mode stopped: exit 0 on a
clean stop (also when the game had already stopped; nothing is sent then), exit 2 if the stop carries an error, exit 1 on
timeout; `--wait none` returns after sending. Where the status is needed before a command (the next sequence, the mode check)
a file that is missing or half written is retried for 0.5 s before it counts as "no status": on Windows the game's replace
of the status file can leave a gap.

Exit 0: succeeded; 1: valid but the timeout expired, the game stopped normally, or
the state is not usable (for example `step` while not paused); 2: invalid input,
rejected command, runtime failure, refused or failed checkpoint operation, or unreadable/malformed files.
"""

import argparse
import json
import os
from pathlib import Path
import sys
import tempfile
import time

MAX_STEPS = 1_000_000
MAX_SEQUENCE = (1 << 64) - 1
POLL_SECONDS = 0.02
MODES = ("booting", "paused", "stepping", "running", "stopped")
COUNTERS = ("sequence", "admitted", "completed", "pending", "logical_vis", "logical_ticks")
CHECKPOINT_RESULTS = ("none", "saved", "restored", "verified", "refused", "failed")
NO_CHECKPOINT = {"present": False, "completed": 0, "logical_vis": 0, "rdram_hash": "", "saves": 0,
                 "restores": 0, "last": "none", "last_sequence": 0, "error": ""}
SESSION_STATES = ("off", "boot", "assigning", "connecting", "starting", "running", "paused", "done", "halted", "stopped")
SESSION_FEEDS = ("loopback", "net")
NET_TRANSPORT_STATES = ("", "connecting", "ready", "starting", "running", "failed", "closed")
NET_COUNTERS = ("self", "endpoints", "input_delay", "hash_every", "stretched_ticks", "stretch_total_us", "held_ticks", "hashes_taken",
                "hashes_submitted", "hashes_skipped", "hash_submitted_frame", "malformed", "foreign")
NET_PEER_FLAGS = ("linked", "ready", "started", "silent", "gone", "hash_verified")
NET_PEER_COUNTERS = ("endpoint", "rtt_us", "rtt_min_us", "datagrams_sent", "datagrams_received", "bytes_sent", "bytes_received",
                     "send_failures", "frames_new", "frames_duplicate", "frames_out_of_window", "repair_blocks", "repair_frames",
                     "hashes_compared", "hash_verified_frame")
NET_PEER_SIGNED = ("local_advantage", "remote_advantage", "lag_last", "lag_max")
SESSION_COUNTERS = ("window", "period_us", "tick", "head", "committed_through", "committed_records", "in_flight_predicted",
                    "rollbacks", "resim_frames", "hidden_frames", "visible_frames", "checkpoints", "checkpoint_refusals",
                    "restores", "restore_refusals", "deep_rollbacks", "stalled_ticks", "catchup_steps", "deadline_misses",
                    "deadline_resets", "ring_regrows", "ring_invalidations", "ring_gaps", "unsafe_steps", "players", "log_ticks")
PORT_ROLES = ("local", "remote", "cpu")


class Invalid(Exception):
    pass


def u64(value):
    return type(value) is int and 0 <= value <= MAX_SEQUENCE


def read_text(path, what):
    """File text, or None when absent."""
    try:
        return path.read_text(encoding="utf-8")
    except FileNotFoundError:
        return None
    except (OSError, UnicodeDecodeError) as error:
        raise Invalid(f"cannot read {what} {path}: {error}") from error


def check_status(status, path):
    if status.get("format") != "sk2-frame-step" or type(status.get("version")) is not int or \
            status["version"] != 1 or status.get("policy") != "idle-frontier-v1":
        raise Invalid(f"{path} is not an sk2-frame-step version 1 idle-frontier-v1 status file")
    for name in COUNTERS:
        if not u64(status.get(name)):
            raise Invalid(f"{path}: {name} must be an unsigned 64-bit integer")
    if type(status.get("accepted")) is not bool:
        raise Invalid(f"{path}: accepted must be a boolean")
    if type(status.get("mode")) is not str or status["mode"] not in MODES:
        raise Invalid(f"{path}: mode must be one of {', '.join(MODES)}")
    if not isinstance(status.get("error"), str):
        raise Invalid(f"{path}: error must be a string")
    check_checkpoint(status.get("checkpoint", {}), path)
    check_hidden(status.get("hidden", {}), path)
    check_renderer(status.get("renderer", {}), path)
    check_override(status.get("input_override", {}), path)
    if "session" in status:
        check_session(status["session"], path)


HIDDEN_COUNTERS = ("frames", "display_lists_skipped", "display_lists_rendered_anyway", "screen_updates_skipped",
                   "audio_buffers_muted", "pending")
RENDERER_COUNTERS = ("guest_write_calls", "guest_write_bytes")


def check_hidden(value, path):
    """The additive `hidden` object, tolerant of extra fields; every known field must be an unsigned 64-bit integer."""
    if not isinstance(value, dict):
        raise Invalid(f"{path}: hidden must be an object")
    for name in HIDDEN_COUNTERS:
        if name in value and not u64(value[name]):
            raise Invalid(f"{path}: hidden.{name} must be an unsigned 64-bit integer")
    return value


def check_renderer(value, path):
    """The additive `renderer` object, tolerant of extra fields; known fields must be well typed."""
    if not isinstance(value, dict):
        raise Invalid(f"{path}: renderer must be an object")
    if "render_to_ram" in value and value["render_to_ram"] not in ("disabled", "default"):
        raise Invalid(f"{path}: renderer.render_to_ram must be 'disabled' or 'default'")
    for name in RENDERER_COUNTERS:
        if name in value and not u64(value[name]):
            raise Invalid(f"{path}: renderer.{name} must be an unsigned 64-bit integer")
    return value


def check_session_net(net, path):
    """The additive `session.net` object (the net feed), tolerant of extra fields; every known field must be well typed."""
    if not isinstance(net, dict):
        raise Invalid(f"{path}: session.net must be an object")
    for name in NET_COUNTERS:
        if name in net and not u64(net[name]):
            raise Invalid(f"{path}: session.net.{name} must be an unsigned 64-bit integer")
    if "transport" in net and net["transport"] not in NET_TRANSPORT_STATES:
        raise Invalid(f"{path}: session.net.transport must be one of {', '.join(NET_TRANSPORT_STATES[1:])}")
    if "lead" in net and (type(net["lead"]) not in (int, float)):
        raise Invalid(f"{path}: session.net.lead must be a number")
    if "port_owner" in net:
        owners = net["port_owner"]
        if not isinstance(owners, list) or len(owners) != 4 or not all(type(owner) is int and -1 <= owner <= 3 for owner in owners):
            raise Invalid(f"{path}: session.net.port_owner must be a list of 4 endpoint indexes (-1: nobody)")
    if "peers" in net:
        peers = net["peers"]
        if not isinstance(peers, list) or len(peers) > 3 or not all(isinstance(peer, dict) for peer in peers):
            raise Invalid(f"{path}: session.net.peers must be a list of at most 3 objects")
        for peer in peers:
            for name in NET_PEER_FLAGS:
                if name in peer and type(peer[name]) is not bool:
                    raise Invalid(f"{path}: session.net.peers.{name} must be a boolean")
            for name in NET_PEER_COUNTERS:
                if name in peer and not u64(peer[name]):
                    raise Invalid(f"{path}: session.net.peers.{name} must be an unsigned 64-bit integer")
            for name in NET_PEER_SIGNED:
                if name in peer and type(peer[name]) is not int:
                    raise Invalid(f"{path}: session.net.peers.{name} must be an integer")


def check_session(value, path):
    """The additive `session` object (rollback session), tolerant of extra fields; every known field must be well typed."""
    if not isinstance(value, dict):
        raise Invalid(f"{path}: session must be an object")
    for name in SESSION_COUNTERS:
        if name in value and not u64(value[name]):
            raise Invalid(f"{path}: session.{name} must be an unsigned 64-bit integer")
    for name in ("enabled", "uncorrectable", "committed_ok"):
        if name in value and type(value[name]) is not bool:
            raise Invalid(f"{path}: session.{name} must be a boolean")
    if "state" in value and (type(value["state"]) is not str or value["state"] not in SESSION_STATES):
        raise Invalid(f"{path}: session.state must be one of {', '.join(SESSION_STATES)}")
    for name in ("source", "last_refusal", "error", "assign", "assign_wait"):
        if name in value and not isinstance(value[name], str):
            raise Invalid(f"{path}: session.{name} must be a string")
    if "ports" in value:
        ports = value["ports"]
        if not isinstance(ports, list) or len(ports) != 4 or not all(isinstance(port, dict) for port in ports):
            raise Invalid(f"{path}: session.ports must be a list of 4 objects")
        for port in ports:
            if port.get("role") not in PORT_ROLES or not u64(port.get("delay")) or port["delay"] > 8 or \
                    type(port.get("attached")) is not bool or not u64(port.get("detached_ticks")) or \
                    not isinstance(port.get("device", ""), str):
                raise Invalid(f"{path}: session.ports entries need role, delay, attached, detached_ticks, device")
    for name, length in (("delay", 4), ("pad_mispredictions", 4)):
        if name in value:
            items = value[name]
            if not isinstance(items, list) or len(items) != length or not all(u64(item) for item in items):
                raise Invalid(f"{path}: session.{name} must be a list of {length} unsigned integers")
    if "delay" in value and any(item > 8 for item in value["delay"]):
        raise Invalid(f"{path}: session.delay entries must be 0..8")
    if "depth_histogram" in value:
        items = value["depth_histogram"]
        if not isinstance(items, list) or not all(u64(item) for item in items):
            raise Invalid(f"{path}: session.depth_histogram must be a list of unsigned integers")
    if "feed" in value and value["feed"] not in SESSION_FEEDS:
        raise Invalid(f"{path}: session.feed must be one of {', '.join(SESSION_FEEDS)}")
    if "net" in value:
        check_session_net(value["net"], path)
    if "work_ms" in value:
        work = value["work_ms"]
        if not isinstance(work, dict) or any(type(item) not in (int, float) or item < 0 for item in work.values()):
            raise Invalid(f"{path}: session.work_ms must be an object of non-negative numbers")
    return value


def check_override(value, path):
    """The additive `input_override` object, tolerant of extra fields; every known field must be well typed."""
    if not isinstance(value, dict):
        raise Invalid(f"{path}: input_override must be an object")
    result = {"enabled": False, "ranges": [], "applied_frames": 0}
    if "enabled" in value:
        if type(value["enabled"]) is not bool:
            raise Invalid(f"{path}: input_override.enabled must be a boolean")
        result["enabled"] = value["enabled"]
    if "applied_frames" in value:
        if not u64(value["applied_frames"]):
            raise Invalid(f"{path}: input_override.applied_frames must be an unsigned 64-bit integer")
        result["applied_frames"] = value["applied_frames"]
    if "ranges" in value:
        if not isinstance(value["ranges"], list):
            raise Invalid(f"{path}: input_override.ranges must be a list")
        for item in value["ranges"]:
            if not isinstance(item, dict) or not u64(item.get("first")) or not u64(item.get("count")) or \
                    not isinstance(item.get("pads"), list) or len(item["pads"]) != 4:
                raise Invalid(f"{path}: input_override.ranges entries need first, count and four pads")
            for pad in item["pads"]:
                if pad is None:
                    continue
                if not isinstance(pad, dict) or type(pad.get("buttons")) is not int or \
                        not 0 <= pad["buttons"] <= 65535 or any(
                            type(pad.get(axis)) is not int or not -128 <= pad[axis] <= 127 for axis in ("x", "y")):
                    raise Invalid(f"{path}: input_override pad must be null or {{buttons, x, y}}")
        result["ranges"] = value["ranges"]
    return result

def check_checkpoint(value, path):
    """The additive `checkpoint` object, tolerant of extra fields; every known field must be well typed."""
    if not isinstance(value, dict):
        raise Invalid(f"{path}: checkpoint must be an object")
    result = dict(NO_CHECKPOINT)
    for name in ("completed", "logical_vis", "saves", "restores", "last_sequence"):
        if name in value:
            if not u64(value[name]):
                raise Invalid(f"{path}: checkpoint.{name} must be an unsigned 64-bit integer")
            result[name] = value[name]
    if "present" in value:
        if type(value["present"]) is not bool:
            raise Invalid(f"{path}: checkpoint.present must be a boolean")
        result["present"] = value["present"]
    for name in ("rdram_hash", "error"):
        if name in value:
            if not isinstance(value[name], str):
                raise Invalid(f"{path}: checkpoint.{name} must be a string")
            result[name] = value[name]
    if "last" in value:
        if type(value["last"]) is not str or value["last"] not in CHECKPOINT_RESULTS:
            raise Invalid(f"{path}: checkpoint.last must be one of {', '.join(CHECKPOINT_RESULTS)}")
        result["last"] = value["last"]
    return result


def read_status(path):
    """Validated status, or None when absent or not yet readable as JSON (atomic
    replacement should prevent the latter; Windows can show a gap)."""
    try:
        text = path.read_text(encoding="utf-8")
    except FileNotFoundError:
        return None
    except PermissionError:  # Windows: the game is replacing the file at this very moment
        return None
    except (OSError, UnicodeDecodeError) as error:
        raise Invalid(f"cannot read status {path}: {error}") from error
    try:
        status = json.loads(text)
    except ValueError:
        return None
    if not isinstance(status, dict):
        raise Invalid(f"{path} is not a JSON object")
    check_status(status, path)
    return status


STATUS_RETRY_SECONDS = 0.5


def read_status_retrying(path):
    """read_status, but a status that is missing or half written right now is retried for STATUS_RETRY_SECONDS before it
    counts as "no status": on Windows the runtime's replace can leave a gap, and reading it as "mode unknown" or "sequence 0"
    would refuse a good command or reuse a sequence number."""
    deadline = time.monotonic() + STATUS_RETRY_SECONDS
    while True:
        status = read_status(path)
        if status is not None or time.monotonic() >= deadline:
            return status
        time.sleep(POLL_SECONDS)


def write_atomic(path, payload):
    text = json.dumps(payload, separators=(",", ":")) + "\n"
    name = None
    try:
        descriptor, name = tempfile.mkstemp(prefix=f"{path.name}.", suffix=".tool", dir=path.parent)
        with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
            stream.write(text)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(name, path)
    except OSError as error:
        raise Invalid(f"cannot write {path}: {error}") from error
    finally:
        if name is not None:
            Path(name).unlink(missing_ok=True)


def next_sequence(control, status_path):
    """Sequence for the next command; Invalid if the control file is foreign or a
    command in it is still unconsumed."""
    text = read_text(control, "control file")
    queued = 0
    if text is not None:
        try:
            queued = json.loads(text)["sequence"]
        except (ValueError, KeyError, TypeError) as error:
            raise Invalid(f"{control} is not a frame-step command file; refusing to overwrite it") from error
        if not u64(queued) or queued < 1:
            raise Invalid(f"{control} has an invalid sequence; refusing to overwrite it")
    status = read_status_retrying(status_path)
    consumed = status["sequence"] if status is not None else 0
    if queued > consumed:
        raise Invalid(f"command {queued} in {control} is not yet consumed (status sequence {consumed}); "
                      "refusing to overwrite it")
    if consumed >= MAX_SEQUENCE:
        raise Invalid("command sequence space is exhausted; restart the game with fresh files")
    return consumed + 1


def reject_failed_stop(status):
    """A stopped status with a nonempty error is a runtime failure, never a success path.
    (A nonempty error in any other mode is an ordinary command rejection, handled by
    sequence in `send`.)"""
    if status["mode"] == "stopped" and status["error"]:
        emit(status)
        raise Invalid(f"runtime stopped with an error: {status['error']}")


def wait_for(status_path, timeout, predicate):
    """Return (status, reached): the first status satisfying predicate, else the last
    seen on timeout or as soon as the game reports stopped. Stopped is checked first, so
    no acknowledgement or goal is ever reported as success once the game has stopped;
    a stopped status with an error raises Invalid."""
    deadline = time.monotonic() + timeout
    last = None
    while True:
        status = read_status(status_path)
        if status is not None:
            last = status
            reject_failed_stop(status)
            if status["mode"] == "stopped":
                return status, False
            if predicate(status):
                return status, True
        if time.monotonic() >= deadline:
            return last, False
        time.sleep(POLL_SECONDS)


def emit(status):
    print(json.dumps(status, sort_keys=True))


def positive_steps(text):
    try:
        count = int(text, 0)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"invalid integer {text!r}") from error
    if not 1 <= count <= MAX_STEPS:
        raise argparse.ArgumentTypeError(f"must be in 1..{MAX_STEPS}")
    return count


def non_negative_seconds(text):
    try:
        seconds = float(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"invalid number {text!r}") from error
    if not 0 <= seconds < 86400:
        raise argparse.ArgumentTypeError("must be in 0..86400")
    return seconds


def checkpoint_of(status):
    """The status's checkpoint object with defaults; an old status without one means no checkpoint activity."""
    return check_checkpoint(status.get("checkpoint", {}), "status")

def non_negative_int(text):
    try:
        value = int(text, 0)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"invalid integer {text!r}") from error
    if value < 0:
        raise argparse.ArgumentTypeError("must not be negative")
    return value

def override_of(status):
    return check_override(status.get("input_override", {}), "status")


def paused_status(args, what):
    """The validated status when the game is paused, else None after explaining (exit 1 for the caller)."""
    status = read_status_retrying(args.status)
    if status is not None:
        reject_failed_stop(status)
    if status is None or status["mode"] != "paused":
        print(f"{what} requires mode paused; current mode is {status['mode'] if status else 'unknown'}", file=sys.stderr)
        return None
    return status


def pad_argument(values):
    """One `--pad INDEX BUTTONS X Y` occurrence as (index, entry)."""
    try:
        index, buttons, x, y = (int(text, 0) for text in values)
    except ValueError as error:
        raise Invalid(f"--pad takes four integers: {error}") from error
    if not 0 <= index <= 3 or not 0 <= buttons <= 65535 or not -128 <= x <= 127 or not -128 <= y <= 127:
        raise Invalid("--pad needs INDEX 0..3, BUTTONS 0..65535, X and Y -128..127")
    return index, {"buttons": buttons, "x": x, "y": y}


def override_command(args):
    if args.count < 1:
        raise Invalid("override COUNT must be at least 1")
    if args.neutral == bool(args.pad):
        raise Invalid("override needs exactly one of --neutral and --pad")
    extra = {"first": args.first, "count": args.count}
    if args.neutral:
        extra["neutral"] = True
    else:
        pads = [None] * 4
        for values in args.pad:
            index, entry = pad_argument(values)
            if pads[index] is not None:
                raise Invalid(f"--pad {index} given twice")
            pads[index] = entry
        extra["pads"] = pads
    if paused_status(args, "override") is None:
        return 1

    def reached(s, _):
        return s["mode"] == "paused" and any(
            r["first"] == args.first and r["count"] == args.count for r in override_of(s)["ranges"])

    return send(args, "input_override", reached, extra)


def checkpoint_command(args):
    """`checkpoint` / `restore [--verify-only]`: only from a paused frontier, like `step`."""
    status = read_status_retrying(args.status)
    if status is not None:
        reject_failed_stop(status)
    if status is None or status["mode"] != "paused":
        print(f"{args.command} requires mode paused; current mode is {status['mode'] if status else 'unknown'}",
              file=sys.stderr)
        return 1
    before = checkpoint_of(status)
    verify = args.command == "restore" and args.verify_only

    def reached(s, sequence):
        now = checkpoint_of(s)
        if now["last"] in ("refused", "failed") and now["last_sequence"] == sequence:
            emit(s)
            raise Invalid(now["error"] or f"{args.command} {now['last']} (no reason given)")
        if s["mode"] != "paused":
            return False
        if args.command == "checkpoint":
            return now["saves"] > before["saves"] and now["last"] == "saved"
        if verify:
            return now["last"] == "verified" and now["last_sequence"] == sequence
        return now["restores"] > before["restores"] and s["completed"] == now["completed"]

    return send(args, args.command, reached, {"verify_only": True} if verify else None)


def send(args, command, goal, extra=None):
    """Send one command and wait as requested. Returns an exit status. goal(status, sequence) is true once reached."""
    status = read_status_retrying(args.status)
    if status is not None:
        reject_failed_stop(status)
        if status["mode"] == "stopped":
            emit(status)
            print("game has stopped; nothing sent", file=sys.stderr)
            return 1
    sequence = next_sequence(args.control, args.status)
    payload = {"sequence": sequence, "command": command}
    if extra:
        payload.update(extra)
    if command == "step":
        payload["count"] = args.count
    write_atomic(args.control, payload)
    if args.wait == "none":
        print(f"sent sequence {sequence}", file=sys.stderr)
        return 0
    status, reached = wait_for(args.status, args.timeout, lambda s: s["sequence"] >= sequence)
    if not reached:
        print(f"command {sequence} not acknowledged (timeout or stopped game); it is not resent", file=sys.stderr)
        if status is not None:
            emit(status)
        return 1
    if status["sequence"] == sequence and not status["accepted"]:
        emit(status)
        print(f"command {sequence} rejected: {status['error'] or 'no reason given'}", file=sys.stderr)
        return 2
    if args.wait == "ack":
        emit(status)
        return 0
    status, reached = wait_for(args.status, args.timeout, lambda s: goal(s, sequence))
    emit(status)
    if not reached:
        print(f"command {sequence} acknowledged but its goal was not reached (timeout or stopped game)",
              file=sys.stderr)
        return 1
    return 0


def quit_command(args):
    """`quit`: ask the game to leave through its normal shutdown (the committed tape of a session is finalised, logs are closed).
    Accepted at a paused frontier, while running and during a session. Success = the game reports mode stopped with no error
    (a stopped status with an error is a runtime failure, exit 2); a game that already stopped gets nothing sent (exit 0)."""
    status = read_status_retrying(args.status)
    if status is not None:
        reject_failed_stop(status)
        if status["mode"] == "stopped":
            emit(status)
            print("game has already stopped; nothing sent", file=sys.stderr)
            return 0
    sequence = next_sequence(args.control, args.status)
    write_atomic(args.control, {"sequence": sequence, "command": "quit"})
    if args.wait == "none":
        print(f"sent sequence {sequence}", file=sys.stderr)
        return 0
    status, _ = wait_for(args.status, args.timeout, lambda s: False)  # returns at once when the game reports stopped
    if status is not None and status["mode"] == "stopped":
        emit(status)
        return 0
    print(f"quit {sequence} sent but the game did not report stopped (timeout); it is not resent", file=sys.stderr)
    if status is not None:
        emit(status)
    return 1


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--control", type=Path, required=True, metavar="FILE",
                        help="command file (SK2_FRAME_STEP_CONTROL)")
    parser.add_argument("--status", type=Path, required=True, metavar="FILE",
                        help="status file (SK2_FRAME_STEP_STATUS)")
    parser.add_argument("--timeout", type=non_negative_seconds, default=60, metavar="SECONDS",
                        help="per wait stage (acknowledgement, then goal); default 60")
    parser.add_argument("--wait", choices=("none", "ack", "done"), default="done",
                        help="return after sending, after acknowledgement, or after the goal (default)")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("status", help="print the current status file (read-only; sends nothing)")
    step = commands.add_parser("step", help="run N whole main updates from the paused frontier")
    step.add_argument("count", type=positive_steps, metavar="N", help=f"1..{MAX_STEPS}")
    step.add_argument("--hidden", type=non_negative_int, default=0, metavar="M",
                      help="hide the output of the first M of the N frames (0..N; default 0)")
    commands.add_parser("pause", help="cancel unadmitted permits and settle the current whole frame")
    override = commands.add_parser("override", help="replace the guest's input for tape frames FIRST..FIRST+COUNT-1")
    override.add_argument("first", type=non_negative_int, metavar="FIRST", help="first tape frame (not before the cursor)")
    override.add_argument("count", type=non_negative_int, metavar="COUNT", help="number of frames (>= 1)")
    override.add_argument("--neutral", action="store_true", help="zero all four pads' buttons and sticks")
    override.add_argument("--pad", nargs=4, action="append", default=[], metavar=("INDEX", "BUTTONS", "X", "Y"),
                          help="INDEX BUTTONS X Y for one pad (repeatable); unnamed pads keep the tape's")
    commands.add_parser("override-clear", help="remove every input override")
    commands.add_parser("continue", help="resume continuous logical admission")
    commands.add_parser("quit", help="ask the game to exit through its normal shutdown (also during a session)")
    commands.add_parser("checkpoint", help="save the in-memory checkpoint slot at the paused frontier")
    restore = commands.add_parser("restore", help="rewind to the checkpoint slot (paused frontier only)")
    restore.add_argument("--verify-only", action="store_true",
                         help="compare the live state with the slot and report; change nothing")
    args = parser.parse_args(argv)
    try:
        if args.status.resolve() == args.control.resolve():
            raise Invalid("--status and --control must be different files")
        if args.command == "status":
            status = read_status_retrying(args.status)
            if status is None:
                print("no status published yet", file=sys.stderr)
                return 1
            emit(status)
            return 0
        if args.command == "override":
            return override_command(args)
        if args.command == "override-clear":
            if paused_status(args, "override-clear") is None:
                return 1
            return send(args, "input_clear", lambda s, _: s["mode"] == "paused" and not override_of(s)["ranges"])
        if args.command == "pause":
            return send(args, "pause", lambda s, _: s["mode"] == "paused")
        if args.command == "continue":
            return send(args, "continue", lambda s, _: s["mode"] in ("running", "stepping"))
        if args.command == "quit":
            return quit_command(args)
        if args.command in ("checkpoint", "restore"):
            return checkpoint_command(args)
        if args.hidden > args.count:
            raise Invalid(f"--hidden {args.hidden} must not exceed the step count {args.count}")
        status = read_status_retrying(args.status)
        if status is not None:
            reject_failed_stop(status)
        if status is None or status["mode"] != "paused":
            print(f"step requires mode paused; current mode is {status['mode'] if status else 'unknown'}",
                  file=sys.stderr)
            return 1
        if args.hidden and "hidden" not in status:
            print("this runtime does not report hidden frames; nothing sent", file=sys.stderr)
            return 1
        target = status["completed"] + args.count

        def reached_exactly(s, _):
            if s["completed"] > target:
                raise Invalid(f"completed {s['completed']} overshot the requested target {target}")
            return s["mode"] == "paused" and s["pending"] == 0 and s["completed"] == target

        return send(args, "step", reached_exactly, {"hidden": args.hidden} if args.hidden else None)
    except Invalid as error:
        print(f"invalid: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
