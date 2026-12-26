#!/usr/bin/env python3
"""Summarise the per-tick log of a rollback session (SK2_ROLLBACK_LOG).

The log is JSON lines: a header {"type":"header","format":"sk2-session-log","version":1,"source","period_us","window","delay"[4],
"players","predict_from"}, then one line per finished tick

    {"t","head","late_ns","sample_ns","work_ns","depth","resim","stall","miss"}

t       the tick number (0, 1, 2, ... without gaps)
head    frames simulated at the end of the tick
late_ns the tick's start minus its deadline (0 unpaced, or on time)
sample_ns  the sample step of the tick: a copy of the newest device snapshot (and, on the net feed, queueing the local frames)
work_ns the whole tick on the idle guest
depth   frames re-simulated by this tick's rollback (0: no rollback)
resim   hidden frames of the tick (the rollback's plus catch-up steps)
stall   1 when the tick could not advance (a refused save, or delay-only)
miss    1 when the tick ended after its deadline

and, when the session ended normally, a closing line {"type":"end","ticks","rollbacks","resim_frames","hidden_frames",
"stalled_ticks","deadline_misses"} holding the session totals, which also cover the tick that was in flight when the run ended
(it has no line of its own). With --status FILE (the frame-step status file) the totals are compared with its `session` object.

A net session (SK2_ROLLBACK_FEED=net; the header then has "feed":"net","self","endpoints","port_owner"[4],"input_delay",
"hash_every") adds to every tick line

hold       1 when the tick is repeated: the simulation could not follow (a peer's inputs were missing), so the next line
           has the same t and nothing new was sampled
lead       frames this machine's tick clock is ahead of the peer it is furthest ahead of (smoothed; negative: behind)
stretch_us how much time sync lengthened this tick
rlag       this tick minus the newest remote frame delivered in it (> 0: the input came after its frame was simulated and
           was predicted meanwhile; null: nothing arrived in this tick)
rtt_us     the largest smoothed round trip to a peer
nrep       repair blocks sent so far (inputs resent because a peer reported a hole)
hver       the newest frontier whose state hash every peer has confirmed (-1: none yet)

and to the closing line "held_ticks","stretched_ticks","stretch_total_us","hashes_submitted","hashes_skipped". All of these are
optional: a log without them (an older runtime, the loopback feed) is summarised as before.

Also optional, on every tick line: "wall_ms" (the wall clock when the line was written, milliseconds since 1970 UTC; the
header has one too), and for a live source "snap" (the device snapshot the tick used: 0 fresh, 1 repeated - the thread that
reads the devices published nothing since the tick before, so the inputs held their value, 2 stale - older than 250 ms, every
local pad read neutral, 3 none published yet) with "snap_age_us" (its age). The summary then names every stretch of ticks
that did not find a fresh snapshot, with the wall clock of its first tick: the device layer was held up there.

Prints the tick count, the distributions (median, p95, max in ms) of lateness, sample time and work time, the number of ticks over
the period, stalls, misses per minute of session time, and the rollback depth histogram; for a net session also the held ticks,
the lead, the stretching, how late remote inputs arrived, the round trip, the repairs and the last verified hash. Exit 0: the log
is well formed and agrees with its closing line (and the status); 1: it disagrees; 2: it is malformed or unreadable.
"""

import argparse
import datetime
import json
from pathlib import Path
import sys

FIELDS = ("t", "head", "late_ns", "sample_ns", "work_ns", "depth", "resim", "stall", "miss")


class Invalid(Exception):
    pass


def u64(value):
    return type(value) is int and 0 <= value < (1 << 64)


def read_log(path):
    """(header, ticks[], end or None); Invalid on anything malformed."""
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError) as error:
        raise Invalid(f"cannot read {path}: {error}") from error
    if not lines:
        raise Invalid(f"{path} is empty")
    try:
        header = json.loads(lines[0])
    except ValueError as error:
        raise Invalid(f"{path}:1: not JSON") from error
    if not isinstance(header, dict) or header.get("type") != "header" or header.get("format") != "sk2-session-log" or header.get("version") != 1:
        raise Invalid(f"{path}:1: not an sk2-session-log version 1 header")
    for name in ("period_us", "window", "players", "predict_from"):
        if not u64(header.get(name)):
            raise Invalid(f"{path}:1: header.{name} must be an unsigned integer")
    delay = header.get("delay")
    if not isinstance(delay, list) or len(delay) != 4 or not all(u64(item) for item in delay):
        raise Invalid(f"{path}:1: header.delay must be 4 unsigned integers")
    ticks, end = [], None
    for number, text in enumerate(lines[1:], 2):
        try:
            row = json.loads(text)
        except ValueError as error:
            raise Invalid(f"{path}:{number}: not JSON") from error
        if not isinstance(row, dict):
            raise Invalid(f"{path}:{number}: not an object")
        if end is not None:
            raise Invalid(f"{path}:{number}: a line after the closing line")
        if row.get("type") == "end":
            for name in ("ticks", "rollbacks", "resim_frames", "hidden_frames", "stalled_ticks", "deadline_misses"):
                if not u64(row.get(name)):
                    raise Invalid(f"{path}:{number}: end.{name} must be an unsigned integer")
            end = row
            continue
        if not all(u64(row.get(name)) for name in FIELDS) or row["stall"] > 1 or row["miss"] > 1:
            raise Invalid(f"{path}:{number}: a tick line needs unsigned integers {', '.join(FIELDS)} (stall and miss 0 or 1)")
        # The net feed's optional fields.
        if ("hold" in row and row["hold"] not in (0, 1)) or any(name in row and not u64(row[name]) for name in ("stretch_us", "rtt_us", "nrep")) or \
                ("lead" in row and type(row["lead"]) not in (int, float)) or ("rlag" in row and row["rlag"] is not None and type(row["rlag"]) is not int) or \
                ("hver" in row and (type(row["hver"]) is not int or row["hver"] < -1)):
            raise Invalid(f"{path}:{number}: malformed net fields (hold 0 or 1; stretch_us, rtt_us, nrep unsigned; lead a number; rlag an integer or null; hver >= -1)")
        # A tick that was held is repeated: the next line has the same number.
        expected = 0 if not ticks else ticks[-1]["t"] + (0 if ticks[-1].get("hold") == 1 else 1)
        if row["t"] != expected:
            raise Invalid(f"{path}:{number}: tick {row['t']} where {expected} was expected (a tick is missing or repeated)")
        ticks.append(row)
    return header, ticks, end


def percentile(values, share):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(len(ordered) * share))]


def wall_text(milliseconds):
    moment = datetime.datetime.fromtimestamp(milliseconds // 1000, datetime.timezone.utc)
    return f"{moment:%Y-%m-%d %H:%M:%S}.{milliseconds % 1000:03d}"


def distribution(values):
    if not values:
        return "none"
    return (f"median {percentile(values, 0.5) / 1e6:.3f} ms, p95 {percentile(values, 0.95) / 1e6:.3f} ms, max {max(values) / 1e6:.3f} ms")


def summarize(header, ticks, end, status, out):
    period_ns = header["period_us"] * 1000
    count = len(ticks)
    held = sum(1 for row in ticks if row.get("hold") == 1)
    finished = count - held  # the tick counter: a held tick is finished only by its last line
    print(f"source {header['source']}, period {header['period_us']} us, window {header['window']}, delay {header['delay']}, "
          f"players {header['players']}, predict_from {header['predict_from']}", file=out)
    if header.get("feed") == "net":
        print(f"net feed: endpoint {header.get('self')} of {header.get('endpoints')}, port owners {header.get('port_owner')}, "
              f"input delay {header.get('input_delay')}, state hash every {header.get('hash_every')} frames", file=out)
    print(f"ticks logged: {count}" + (f", {held} of them held and repeated" if held else "") +
          (f" (the closing line counts {end['ticks']})" if end is not None and end["ticks"] != finished else ""), file=out)
    if not count:
        return True
    print(f"lateness (tick start - deadline): {distribution([row['late_ns'] for row in ticks])}", file=out)
    print(f"sample time:                      {distribution([row['sample_ns'] for row in ticks])}", file=out)
    print(f"tick work:                        {distribution([row['work_ns'] for row in ticks])}", file=out)
    audio = [row for row in ticks if all(u64(row.get(name)) for name in ("aq", "abuf", "aund", "adrop"))]
    if audio and audio[-1]["abuf"]:  # optional fields: the host audio reserve's counters (cumulative) as the device queue stood at each tick
        queued = [row["aq"] for row in audio if row["abuf"]]
        print(f"audio reserve (device queue, ms): min {min(queued)}, median {sorted(queued)[len(queued) // 2]}, max {max(queued)}; "
              f"buffers {audio[-1]['abuf']}, underruns {audio[-1]['aund']}, drops {audio[-1]['adrop']}", file=out)
    split = [row for row in ticks if all(u64(row.get(name)) for name in ("tail_ns", "aqcall_ns", "twr_ns"))]
    if split:  # optional fields: where a stall went (the previous tick's tail after work, the host audio queue, the timing file)
        print(f"tail after work (makes the next tick late): {distribution([row['tail_ns'] for row in split])}", file=out)
        print(f"longest audio-queue call per tick:          {distribution([row['aqcall_ns'] for row in split])}", file=out)
        if any(row["twr_ns"] for row in split):
            print(f"timing-file writes per tick:                {distribution([row['twr_ns'] for row in split])}", file=out)
    drawn = [row for row in ticks if u64(row.get("gfx_ns")) and u64(row.get("present_ns"))]
    if drawn:  # optional fields: the renderer's side (the longest display list and the longest presentation since the previous line)
        print(f"longest display list drawn per tick:        {distribution([row['gfx_ns'] for row in drawn])}", file=out)
        print(f"longest picture presented per tick:         {distribution([row['present_ns'] for row in drawn])}", file=out)
    slow = {}  # optional field: the calls into the host that took 20 ms or more, by name
    for row in ticks:
        for entry in row.get("slow") or []:
            if isinstance(entry, dict) and isinstance(entry.get("ms"), int):
                slow.setdefault(str(entry.get("n")), []).append((entry["ms"], row["t"], str(entry.get("th"))))
    for name in sorted(slow, key=lambda item: -max(slow[item])[0]):
        worst = max(slow[name])
        print(f"slow call {name}: {len(slow[name])} of 20 ms or more, the longest {worst[0]} ms at tick {worst[1]} on thread '{worst[2]}'", file=out)
    walls = [row["wall_ms"] for row in ticks if u64(row.get("wall_ms"))]
    if walls:  # optional field: the wall clock of each line
        print(f"wall clock: first tick {wall_text(walls[0])}, last tick {wall_text(walls[-1])} (UTC)", file=out)
    snaps = [row for row in ticks if u64(row.get("snap")) and u64(row.get("snap_age_us"))]
    if snaps:  # optional fields: how each tick found the device board
        counts = [sum(1 for row in snaps if row["snap"] == kind) for kind in range(4)]
        ages = sorted(row["snap_age_us"] for row in snaps if row["snap"] in (0, 1))
        print(f"device snapshots: {counts[0]} fresh, {counts[1]} repeated (inputs held), {counts[2]} stale (inputs neutral), {counts[3]} before "
              f"the first; age of the ones used" + (f" median {ages[len(ages) // 2] / 1000:.3f} ms, max {ages[-1] / 1000:.3f} ms" if ages else ": none"), file=out)
        run = []
        for row in snaps + [None]:
            if row is not None and row["snap"] in (1, 2) and (not run or row["t"] <= run[-1]["t"] + 1):
                run.append(row)
                continue
            if run:
                stale = sum(1 for item in run if item["snap"] == 2)
                when = f" at {wall_text(run[0]['wall_ms'])}" if u64(run[0].get("wall_ms")) else ""
                print(f"  the device layer was held up: ticks {run[0]['t']}..{run[-1]['t']}{when}, {len(run) - stale} held, {stale} neutral, "
                      f"oldest snapshot {max(item['snap_age_us'] for item in run) / 1000:.1f} ms", file=out)
            run = [row] if row is not None and row["snap"] in (1, 2) else []
    if period_ns:
        over = sum(1 for row in ticks if row["work_ns"] > period_ns)
        minutes = count * period_ns / 6e10
        print(f"ticks whose work exceeded the period: {over} ({100 * over / count:.1f}%)", file=out)
        print(f"deadline misses: {sum(row['miss'] for row in ticks)} ({sum(row['miss'] for row in ticks) / minutes:.1f} per minute of session time)", file=out)
    else:
        print(f"deadline misses: {sum(row['miss'] for row in ticks)} (unpaced)", file=out)
    stalls = sum(row["stall"] for row in ticks)
    rolled = [row for row in ticks if row["depth"] > 0]
    histogram = {}
    for row in rolled:
        histogram[row["depth"]] = histogram.get(row["depth"], 0) + 1
    print(f"stalled ticks: {stalls}; rollbacks: {len(rolled)} ({100 * len(rolled) / count:.1f}% of ticks), depth histogram "
          f"{dict(sorted(histogram.items()))}; hidden frames {sum(row['resim'] for row in ticks)}", file=out)
    if any("lead" in row for row in ticks):  # the net feed
        leads = sorted(row["lead"] for row in ticks if "lead" in row)
        stretched = [row["stretch_us"] for row in ticks if row.get("stretch_us")]
        print(f"time sync: lead (frames ahead of the peers) min {leads[0]:.2f}, median {leads[len(leads) // 2]:.2f}, max {leads[-1]:.2f}; "
              f"{len(stretched)} ticks stretched by {sum(stretched) / 1000:.1f} ms in total; {held} ticks held", file=out)
        lags = sorted(row["rlag"] for row in ticks if row.get("rlag") is not None)
        if lags:
            late = sum(1 for lag in lags if lag > 0)
            print(f"remote inputs: arrived in {len(lags)} ticks, {late} of them ({100 * late / len(lags):.1f}%) after their frame was simulated; "
                  f"lateness in ticks median {lags[len(lags) // 2]}, p95 {percentile(lags, 0.95)}, max {lags[-1]}", file=out)
        else:
            print("remote inputs: none arrived", file=out)
        rtts = sorted(row["rtt_us"] for row in ticks if row.get("rtt_us"))
        last = ticks[-1]
        print("round trip: " + (f"median {rtts[len(rtts) // 2] / 1000:.1f} ms, max {rtts[-1] / 1000:.1f} ms" if rtts else "not measured") +
              f"; repair blocks sent: {last.get('nrep', 0)}; state hash confirmed by every peer through frame: "
              f"{last.get('hver', -1) if last.get('hver', -1) >= 0 else 'none'}", file=out)
    agree = True
    totals = {"rollbacks": len(rolled), "resim_frames": sum(row["depth"] for row in ticks), "hidden_frames": sum(row["resim"] for row in ticks),
              "stalled_ticks": stalls, "deadline_misses": sum(row["miss"] for row in ticks)}
    if end is not None:
        # The totals also cover the tick that was in flight when the run ended: its work is counted but it has no line of its own (and its number is
        # not in `ticks` either). They may exceed the per-tick sums by that one tick's work, never fall short of them.
        if end["ticks"] != finished:
            print(f"DISAGREE: the closing line counts {end['ticks']} ticks, the log has {finished}", file=out)
            agree = False
        # A net session's own totals: the tick in flight may have been held or stretched once more.
        for name, value in (("held_ticks", held), ("stretched_ticks", sum(1 for row in ticks if row.get("stretch_us")))):
            if name in end and (not u64(end[name]) or not 0 <= end[name] - value <= 1):
                print(f"DISAGREE: the closing line counts {end[name]} {name.replace('_', ' ')}, the log has {value}", file=out)
                agree = False
        extra = {name: end[name] - value for name, value in totals.items()}
        # resim_frames is counted when a rollback is planned, hidden_frames as each hidden frame completes, so the tick in flight may have only some of them.
        if (min(extra.values()) < 0 or extra["rollbacks"] > 1 or extra["stalled_ticks"] > 1 or extra["deadline_misses"] != 0 or
                (extra["rollbacks"] == 0) != (extra["resim_frames"] == 0)):
            print(f"DISAGREE: the closing totals differ from the per-tick sums by more than the one tick in flight ({extra})", file=out)
            agree = False
    if status is not None:
        session = status.get("session")
        if not isinstance(session, dict):
            print("DISAGREE: the status has no session object", file=out)
            return False
        for name in ("rollbacks", "resim_frames", "hidden_frames", "stalled_ticks", "deadline_misses"):
            expected = end[name] if end else totals[name]
            if session.get(name) != expected:
                print(f"DISAGREE: status {name} {session.get(name)} against the log's {expected}", file=out)
                agree = False
        if end is not None and session.get("tick") != end["ticks"]:
            print(f"DISAGREE: status tick {session.get('tick')} against the log's {end['ticks']}", file=out)
            agree = False
    print("the log agrees with " + ("its closing line" if end else "itself") + (" and the status" if status is not None else ""), file=out) if agree else None
    return agree


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("log", type=Path, help="the per-tick log (SK2_ROLLBACK_LOG)")
    parser.add_argument("--status", type=Path, metavar="FILE", help="the frame-step status file of the same run: compare its session counters")
    args = parser.parse_args(argv)
    try:
        header, ticks, end = read_log(args.log)
        status = None
        if args.status is not None:
            try:
                status = json.loads(args.status.read_text(encoding="utf-8"))
            except (OSError, ValueError, UnicodeDecodeError) as error:
                raise Invalid(f"cannot read {args.status}: {error}") from error
    except Invalid as error:
        print(f"invalid: {error}", file=sys.stderr)
        return 2
    return 0 if summarize(header, ticks, end, status, sys.stdout) else 1


if __name__ == "__main__":
    sys.exit(main())
