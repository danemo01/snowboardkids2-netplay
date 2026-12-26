"""Tests of scripts/summarize-session-log.py on hand-written session logs (the runtime's own writer is covered by the C++ fixtures)."""

import importlib.util
import io
import json
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location(
    "summarize_session_log", Path(__file__).resolve().parents[1] / "scripts" / "summarize-session-log.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

HEADER = {"type": "header", "format": "sk2-session-log", "version": 1, "source": "live", "period_us": 33333, "window": 8,
          "delay": [0, 2, 0, 0], "players": 2, "predict_from": 16}


def tick(t, **fields):
    row = {"t": t, "head": t + 1, "late_ns": 0, "sample_ns": 20_000, "work_ns": 5_000_000, "depth": 0, "resim": 0, "stall": 0, "miss": 0}
    row.update(fields)
    return row


class SummarizeSessionLog(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def write(self, rows, name="log.jsonl"):
        path = self.root / name
        path.write_text("".join(json.dumps(row) + "\n" for row in rows), encoding="utf-8")
        return path

    def run_tool(self, *arguments):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = tool.main([str(item) for item in arguments])
        return code, out.getvalue(), err.getvalue()

    def test_a_good_log_is_summarised_with_the_right_counts(self):
        rows = [HEADER] + [tick(t, late_ns=1_000_000 * (t % 3)) for t in range(10)]
        rows[3] = tick(2, depth=2, resim=2, work_ns=40_000_000, miss=1)  # a rollback tick, over the period and late
        rows[5] = tick(4, stall=1)
        rows.append({"type": "end", "ticks": 10, "rollbacks": 1, "resim_frames": 2, "hidden_frames": 2, "stalled_ticks": 1, "deadline_misses": 1})
        code, out, _ = self.run_tool(self.write(rows))
        self.assertEqual(code, 0, out)
        self.assertIn("ticks logged: 10", out)
        self.assertIn("rollbacks: 1", out)
        self.assertIn("depth histogram {2: 1}", out)
        self.assertIn("stalled ticks: 1", out)
        self.assertIn("ticks whose work exceeded the period: 1", out)
        self.assertIn("deadline misses: 1", out)
        self.assertIn("agrees", out)

    def end_line(self, **fields):
        line = {"type": "end", "ticks": 5, "rollbacks": 0, "resim_frames": 0, "hidden_frames": 0, "stalled_ticks": 0, "deadline_misses": 0}
        line.update(fields)
        return line

    def test_the_tick_in_flight_at_the_end_shows_only_in_the_totals(self):
        # five ticks logged and counted; the sixth was in flight: its rollback (2 frames, 1 of them hidden so far) is in the totals only
        rows = [HEADER] + [tick(t) for t in range(5)] + [self.end_line(rollbacks=1, resim_frames=2, hidden_frames=1)]
        code, out, _ = self.run_tool(self.write(rows))
        self.assertEqual(code, 0, out)
        # a stalled tick in flight, and nothing in flight, also agree
        self.assertEqual(self.run_tool(self.write([HEADER] + [tick(t) for t in range(5)] + [self.end_line(stalled_ticks=1)], "stall.jsonl"))[0], 0)
        self.assertEqual(self.run_tool(self.write([HEADER] + [tick(t) for t in range(5)] + [self.end_line()], "none.jsonl"))[0], 0)
        # totals that fall short of the per-tick sums disagree
        rows = [HEADER, tick(0, depth=2, resim=2)] + [tick(t) for t in range(1, 5)] + [self.end_line()]
        self.assertEqual(self.run_tool(self.write(rows, "short.jsonl"))[0], 1)
        # as do totals that exceed them by more than one tick's work, or by a rollback with no frames (or frames with no rollback), or a miss
        base = [HEADER] + [tick(t) for t in range(5)]
        for name, fields in {"two rollbacks": dict(rollbacks=2, resim_frames=4, hidden_frames=4), "no frames": dict(rollbacks=1),
                             "frames only": dict(resim_frames=2), "two stalls": dict(stalled_ticks=2), "a miss": dict(deadline_misses=1)}.items():
            with self.subTest(name=name):
                self.assertEqual(self.run_tool(self.write(base + [self.end_line(**fields)], name.replace(" ", "-") + ".jsonl"))[0], 1)
        # and a closing line that counts another number of ticks than the log holds
        self.assertEqual(self.run_tool(self.write(base + [self.end_line(ticks=8)], "ticks.jsonl"))[0], 1)

    def test_optional_audio_fields_are_summarised_and_their_absence_is_fine(self):
        rows = [HEADER] + [tick(t, aq=60 + t, abuf=2 * (t + 1), aund=int(t > 3), adrop=int(t > 5)) for t in range(8)]
        code, out, _ = self.run_tool(self.write(rows))
        self.assertEqual(code, 0, out)
        self.assertIn("audio reserve (device queue, ms): min 60, median 64, max 67; buffers 16, underruns 1, drops 1", out)
        code, out, _ = self.run_tool(self.write([HEADER] + [tick(t) for t in range(3)], "plain.jsonl"))
        self.assertEqual(code, 0)
        self.assertNotIn("audio reserve", out)

    def test_optional_stall_split_fields_are_summarised(self):
        rows = [HEADER] + [tick(t, tail_ns=1_000_000 * (t + 1), aqcall_ns=50_000, twr_ns=0) for t in range(4)]
        code, out, _ = self.run_tool(self.write(rows))
        self.assertEqual(code, 0, out)
        self.assertIn("tail after work (makes the next tick late): median 3.000 ms, p95 4.000 ms, max 4.000 ms", out)
        self.assertIn("longest audio-queue call per tick:          median 0.050 ms", out)
        self.assertNotIn("timing-file writes", out)  # all zero: no timing file
        rows = [HEADER] + [tick(t, tail_ns=0, aqcall_ns=0, twr_ns=80_000_000 * (t == 2)) for t in range(4)]
        code, out, _ = self.run_tool(self.write(rows, "twr.jsonl"))
        self.assertEqual(code, 0, out)
        self.assertIn("timing-file writes per tick:                median 0.000 ms, p95 80.000 ms, max 80.000 ms", out)
        code, out, _ = self.run_tool(self.write([HEADER] + [tick(t) for t in range(3)], "plain.jsonl"))
        self.assertNotIn("tail after work", out)

    def test_optional_snapshot_and_wall_clock_fields_are_summarised(self):
        # 2026-01-02 21:11:55.400 UTC; ticks 3..9 found no fresh device snapshot: 3 held the inputs, 4 read neutral.
        base = 1767388315400
        rows = [HEADER] + [tick(t, wall_ms=base + 33 * t, snap=0 if t < 3 or t > 9 else 1 if t < 6 else 2,
                                snap_age_us=500 if t < 3 or t > 9 else 33333 * (t - 2)) for t in range(12)]
        code, out, _ = self.run_tool(self.write(rows))
        self.assertEqual(code, 0, out)
        self.assertIn("wall clock: first tick 2026-01-02 21:11:55.400, last tick 2026-01-02 21:11:55.763 (UTC)", out)
        self.assertIn("device snapshots: 5 fresh, 3 repeated (inputs held), 4 stale (inputs neutral), 0 before the first; "
                      "age of the ones used median 0.500 ms, max 99.999 ms", out)
        self.assertIn("  the device layer was held up: ticks 3..9 at 2026-01-02 21:11:55.499, 3 held, 4 neutral, oldest snapshot 233.3 ms", out)
        code, out, _ = self.run_tool(self.write([HEADER] + [tick(t) for t in range(3)], "plain.jsonl"))
        self.assertNotIn("device snapshots", out)
        self.assertNotIn("wall clock", out)

    def test_malformed_logs_are_exit_two(self):
        cases = {
            "empty": [],
            "no header": [tick(0)],
            "wrong format": [dict(HEADER, format="other")],
            "gap": [HEADER, tick(0), tick(2)],
            "repeat": [HEADER, tick(0), tick(0)],
            "bad field": [HEADER, tick(0, stall=2)],
            "missing field": [HEADER, {k: v for k, v in tick(0).items() if k != "work_ns"}],
            "negative": [HEADER, tick(0, late_ns=-1)],
            "line after the end": [HEADER, tick(0), {"type": "end", "ticks": 1, "rollbacks": 0, "resim_frames": 0, "hidden_frames": 0,
                                                    "stalled_ticks": 0, "deadline_misses": 0}, tick(1)],
            "bad delay": [dict(HEADER, delay=[0, 2, 0])],
        }
        for name, rows in cases.items():
            with self.subTest(name=name):
                self.assertEqual(self.run_tool(self.write(rows, name.replace(" ", "-") + ".jsonl"))[0], 2)
        text = self.root / "text.jsonl"
        text.write_text("not json\n")
        self.assertEqual(self.run_tool(text)[0], 2)
        self.assertEqual(self.run_tool(self.root / "missing.jsonl")[0], 2)

    def test_status_comparison(self):
        rows = [HEADER] + [tick(t) for t in range(4)] + [tick(4, depth=3, resim=3, miss=1)]
        rows.append({"type": "end", "ticks": 5, "rollbacks": 1, "resim_frames": 3, "hidden_frames": 3, "stalled_ticks": 0, "deadline_misses": 1})
        log = self.write(rows)
        session = {"tick": 5, "rollbacks": 1, "resim_frames": 3, "hidden_frames": 3, "stalled_ticks": 0, "deadline_misses": 1}
        status = self.root / "status.json"
        status.write_text(json.dumps({"session": session}))
        code, out, _ = self.run_tool(log, "--status", status)
        self.assertEqual(code, 0, out)
        self.assertIn("and the status", out)
        status.write_text(json.dumps({"session": dict(session, rollbacks=2)}))
        code, out, _ = self.run_tool(log, "--status", status)
        self.assertEqual(code, 1)
        self.assertIn("DISAGREE: status rollbacks 2", out)
        status.write_text(json.dumps({"no": "session"}))
        self.assertEqual(self.run_tool(log, "--status", status)[0], 1)
        status.write_text("{")
        self.assertEqual(self.run_tool(log, "--status", status)[0], 2)

    def test_an_unpaced_log_reports_no_period_statistics(self):
        rows = [dict(HEADER, period_us=0), tick(0), tick(1)]
        code, out, _ = self.run_tool(self.write(rows))
        self.assertEqual(code, 0, out)
        self.assertIn("(unpaced)", out)
        self.assertNotIn("exceeded the period", out)

    NET_HEADER = dict(HEADER, source="tape", delay=[0, 1, 0, 0], feed="net", self=0, endpoints=2, port_owner=[0, 1, -1, -1], input_delay=1,
                      hash_every=30)

    @staticmethod
    def net_tick(t, **fields):
        row = tick(t, hold=0, lead=0.1, stretch_us=0, rlag=1, rtt_us=80_000, nrep=0, hver=-1)
        row.update(fields)
        return row

    def net_rows(self):
        # Tick 2 is held twice (its frame could not run), then finishes with a rollback; ticks 3 and 4 are stretched by time sync.
        return [self.NET_HEADER, self.net_tick(0), self.net_tick(1, rlag=None, head=2),
                self.net_tick(2, hold=1, stall=1, head=0), self.net_tick(2, hold=1, stall=1, head=0),
                self.net_tick(2, head=3, depth=2, resim=2, rlag=3, nrep=1, rtt_us=120_000),
                self.net_tick(3, lead=1.2, stretch_us=900, nrep=1, hver=0), self.net_tick(4, lead=0.9, stretch_us=700, nrep=1, hver=30)]

    def net_end(self, **fields):
        line = {"type": "end", "ticks": 5, "rollbacks": 1, "resim_frames": 2, "hidden_frames": 2, "stalled_ticks": 2, "deadline_misses": 0,
                "held_ticks": 2, "stretched_ticks": 2, "stretch_total_us": 1600, "hashes_submitted": 2, "hashes_skipped": 0}
        line.update(fields)
        return line

    def test_a_net_log_with_held_ticks_is_summarised(self):
        code, out, _ = self.run_tool(self.write(self.net_rows() + [self.net_end()]))
        self.assertEqual(code, 0, out)
        self.assertIn("net feed: endpoint 0 of 2, port owners [0, 1, -1, -1], input delay 1, state hash every 30 frames", out)
        self.assertIn("ticks logged: 7, 2 of them held and repeated\n", out)  # 5 ticks: the closing line agrees and is not mentioned
        self.assertIn("lead (frames ahead of the peers) min 0.10, median 0.10, max 1.20", out)
        self.assertIn("2 ticks stretched by 1.6 ms in total; 2 ticks held", out)
        self.assertIn("remote inputs: arrived in 6 ticks, 6 of them (100.0%) after their frame was simulated; lateness in ticks median 1, p95 3, max 3", out)
        self.assertIn("round trip: median 80.0 ms, max 120.0 ms; repair blocks sent: 1; state hash confirmed by every peer through frame: 30", out)
        self.assertIn("agrees", out)
        # The tick that was in flight at the end may have been held or stretched once more; the status holds the tick counter, not the line count.
        status = self.root / "status.json"
        log = self.write(self.net_rows() + [self.net_end(held_ticks=3, stretched_ticks=3, stalled_ticks=3)], "flight.jsonl")
        status.write_text(json.dumps({"session": {"tick": 5, "rollbacks": 1, "resim_frames": 2, "hidden_frames": 2, "stalled_ticks": 3, "deadline_misses": 0}}))
        self.assertEqual(self.run_tool(log, "--status", status)[0], 0)

    def test_a_net_log_without_arrivals_or_hashes_says_so(self):
        rows = [self.NET_HEADER] + [self.net_tick(t, rlag=None, rtt_us=0) for t in range(3)]
        code, out, _ = self.run_tool(self.write(rows))
        self.assertEqual(code, 0, out)
        self.assertIn("remote inputs: none arrived", out)
        self.assertIn("round trip: not measured; repair blocks sent: 0; state hash confirmed by every peer through frame: none", out)

    def test_net_log_disagreements_are_exit_one(self):
        for change, text in (({"ticks": 7}, "the closing line counts 7 ticks, the log has 5"),
                             ({"held_ticks": 4}, "the closing line counts 4 held ticks, the log has 2"),
                             ({"held_ticks": 1}, "the closing line counts 1 held ticks, the log has 2"),
                             ({"stretched_ticks": 5}, "the closing line counts 5 stretched ticks, the log has 2")):
            with self.subTest(change=change):
                code, out, _ = self.run_tool(self.write(self.net_rows() + [self.net_end(**change)]))
                self.assertEqual(code, 1, out)
                self.assertIn("DISAGREE: " + text, out)

    def test_malformed_net_logs_are_exit_two(self):
        rows = self.net_rows()
        cases = {
            "a tick repeated without a hold": rows[:3] + [self.net_tick(1)],
            "a held tick that is not repeated": rows[:4] + [self.net_tick(3)],
            "hold is not 0 or 1": rows[:2] + [self.net_tick(1, hold=2)],
            "lead is not a number": rows[:2] + [self.net_tick(1, lead="0.1")],
            "rlag is not an integer": rows[:2] + [self.net_tick(1, rlag=1.5)],
            "hver below -1": rows[:2] + [self.net_tick(1, hver=-2)],
            "a negative stretch": rows[:2] + [self.net_tick(1, stretch_us=-1)],
            "nrep is not a number": rows[:2] + [self.net_tick(1, nrep="1")],
        }
        for name, lines in cases.items():
            with self.subTest(name=name):
                code, _, err = self.run_tool(self.write(lines))
                self.assertEqual(code, 2, name)
                self.assertIn("invalid:", err)


if __name__ == "__main__":
    unittest.main()
