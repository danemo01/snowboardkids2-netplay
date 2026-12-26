"""Deterministic tests of the standalone sk2-scheduler timeline inspector."""

import copy
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


INSPECTOR = Path(__file__).resolve().parents[1] / "scripts" / "inspect-scheduler.py"
HEADER = {
    "type": "header", "format": "sk2-scheduler", "version": 1, "capacity": 65536, "last_frame": 2,
    "determinism_log": "", "clock": "steady_clock nanoseconds since observer installation; "
    "runtime-local, not cross-run identity",
    "scope": "observer installation through inclusive input frame; no reconstructed history",
    "note": "additional explanatory keys are permitted",
}
DEFAULTS = {
    "type": "timeline", "seq": 0, "monotonic_ns": 0, "kind": "drain_begin", "lane": "guest", "frame": 0,
    "phase": "boot", "input_started": False, "baton_epoch": 0, "drain_epoch": 0, "role": 5, "thread": 2,
    "generation": 1, "os_call": 0, "api": "none", "requested_queue": 0, "callsite_pc": 0, "source": 255,
    "producer_role": 0, "producer_thread": 0, "producer_generation": 0, "request": 0, "correlation": 0,
    "attempt": 0, "queue": 0, "enqueued_generation": 0, "queue_generation": 0, "message": 0, "jam": False,
    "requeue": False, "occupancy_before": -1, "occupancy_after": -1, "capacity": -1, "peer_thread": 0,
    "peer_generation": 0, "count": 0, "task_id": 0, "task_address": 0, "task_type": 0, "task_data": 0,
}
FOOTERS = {
    "frame_limit": {"window_closed": True, "complete": True, "overflow": 0, "identity_overflow": False},
    "game_stop": {"window_closed": False, "complete": True, "overflow": 0, "identity_overflow": False},
    "overflow": {"window_closed": False, "complete": False, "overflow": 7, "identity_overflow": False},
    "io_error": {"window_closed": False, "complete": False, "overflow": 0, "identity_overflow": False},
    "identity_overflow": {"window_closed": False, "complete": False, "overflow": 0, "identity_overflow": True},
}
POST = {"frame": 1, "phase": "post_input", "input_started": True}


def rows():
    """A plausible startup: empty boot drain, native SP completion enqueue, guest queue traffic, tasks."""
    gfx = {"lane": "native", "role": 3, "thread": 0, "generation": 1}
    sp = {"source": 1, "producer_role": 3, "producer_thread": 0, "producer_generation": 1, "request": 1,
          "correlation": 5, "queue": 0x800A42B8, "queue_generation": 1, "enqueued_generation": 1,
          "message": 0x8009AFFC}
    task = {"task_id": 1, "task_address": 0x801BF880, "task_type": 2, "task_data": 0x10}
    return [
        dict(kind="drain_begin", drain_epoch=1, os_call=1, api="recv", requested_queue=0x800A43E8,
             callsite_pc=0x80001230, thread=5),
        dict(kind="drain_end", drain_epoch=1, os_call=1, api="recv", thread=5, count=0),
        dict(kind="task_submit", os_call=2, **task),
        dict(kind="task_begin", **gfx, **task),
        dict(kind="enqueue_begin", **gfx, **sp, **task),
        dict(kind="enqueue_end", **gfx, **sp, **task),
        dict(kind="queue_send", thread=5, os_call=3, api="send", occupancy_before=0, occupancy_after=1,
             capacity=8, peer_thread=10, peer_generation=1, **sp),
        dict(kind="block_recv", thread=10, api="recv", queue=0x800A42B8),
        dict(kind="runnable", thread=5, peer_thread=10, peer_generation=1),
        dict(kind="baton", thread=5, peer_thread=10, peer_generation=1, baton_epoch=4),
        dict(kind="queue_receive", thread=10, api="recv", occupancy_before=1, occupancy_after=0, capacity=8, **sp),
        dict(kind="input_prepare", frame=1, phase="pre_input", input_started=True, baton_epoch=4),
        dict(kind="drain_end", drain_epoch=2, count=3, **POST),
        dict(kind="task_end", **gfx, **POST, **task),
        dict(kind="input_end", frame=2, phase="post_input", input_started=True),
        dict(kind="enqueue_begin", **gfx, frame=2, phase="post_input", input_started=True, **sp),
    ]


def make(reason="frame_limit", records=None, header=None):
    body = rows() if records is None else records
    lines = [{**HEADER, **(header or {})}]
    for index, fields in enumerate(body):
        lines.append({**DEFAULTS, "seq": index, "monotonic_ns": 1000 + 17 * index, **fields})
    lines.append({"type": "end", "records": len(body), "reason": reason, **FOOTERS[reason]})
    return lines


def dump(lines):
    return "".join(json.dumps(line, separators=(",", ":")) + "\n" for line in lines)


def parse_rows(stdout):
    """seq -> {field: value} for displayed rows; independent of summary wording."""
    result = {}
    for line in stdout.splitlines():
        if line.startswith("seq="):
            fields = dict(part.split("=", 1) for part in line.split() if "=" in part)
            fields["kind"] = next(part for part in line.split() if part in KIND_NAMES)
            result[int(fields["seq"])] = fields
    return result


KIND_NAMES = {"enqueue_begin", "enqueue_end", "drain_begin", "drain_end", "queue_send", "queue_send_fail",
              "queue_receive", "queue_receive_fail", "block_send", "block_recv", "runnable", "baton",
              "task_submit", "task_begin", "task_end", "input_prepare", "input_end"}


class InspectorTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / "scheduler.jsonl"

    def run_inspector(self, content, *options):
        self.path.write_text(content if isinstance(content, str) else dump(content), encoding="utf-8", newline="")
        result = subprocess.run([sys.executable, str(INSPECTOR), str(self.path), *options],
                                capture_output=True, text=True, timeout=30)
        self.assertNotIn("Traceback", result.stderr)
        return result

    def assert_invalid(self, content, field=None):
        result = self.run_inspector(content)
        self.assertEqual(result.returncode, 2, (result.stdout, result.stderr))
        self.assertEqual(result.stdout, "")
        self.assertTrue(result.stderr.startswith("ERROR: line "), result.stderr)
        if field is not None:
            self.assertIn(field, result.stderr)

    def test_complete_capture_is_displayed(self):
        result = self.run_inspector(make())
        self.assertEqual(result.returncode, 0, result.stderr)
        shown = parse_rows(result.stdout)
        self.assertEqual([row["kind"] for row in shown.values()], [r["kind"] for r in rows()])
        self.assertEqual(shown[6]["queue"], "0x800a42b8")
        self.assertEqual((shown[6]["occupancy_before"], shown[6]["occupancy_after"]), ("0", "1"))
        self.assertEqual(shown[0]["callsite_pc"], "0x80001230")
        self.assertIn("reason=frame_limit", result.stdout)
        self.assertNotIn("MATCH", result.stdout)

    def test_empty_and_nonempty_drain_counts_are_both_shown(self):
        shown = parse_rows(self.run_inspector(make(), "--kind", "drain_end").stdout)
        self.assertEqual({seq: row["count"] for seq, row in shown.items()}, {1: "0", 12: "3"})
        self.assertNotIn("count", parse_rows(self.run_inspector(make(), "--kind", "drain_begin").stdout)[0])

    def test_cut_enqueue_bracket_at_the_window_end_is_displayed_and_valid(self):
        result = self.run_inspector(make(), "--frame", "2:2", "--kind", "enqueue_begin,enqueue_end")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([row["kind"] for row in parse_rows(result.stdout).values()], ["enqueue_begin"])

    def test_early_game_stop_is_complete_with_an_open_window(self):
        result = self.run_inspector(make("game_stop"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("reason=game_stop", result.stdout)
        self.assertIn("window_closed=false", result.stdout)
        self.assertIn("complete=true", result.stdout)

    def test_overflow_and_io_error_are_valid_but_incomplete(self):
        for reason in ("overflow", "io_error", "identity_overflow"):
            with self.subTest(reason=reason):
                result = self.run_inspector(make(reason))
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(f"reason={reason}", result.stdout)
                self.assertIn("complete=false", result.stdout)
                self.assertEqual(len(parse_rows(result.stdout)), 16)

    def test_empty_capture_is_incomplete(self):
        result = self.run_inspector(make(records=[]))
        self.assertEqual(result.returncode, 1)
        self.assertEqual(parse_rows(result.stdout), {})

    def test_filters(self):
        def seqs(*options):
            result = self.run_inspector(make(), *options)
            self.assertEqual(result.returncode, 0, result.stderr)
            return set(parse_rows(result.stdout))
        self.assertEqual(seqs("--frame", "1:1"), {11, 12, 13})
        self.assertEqual(seqs("--frame", "0:0"), set(range(0, 11)))  # frame 0 includes boot
        self.assertEqual(seqs("--kind", "queue_send,queue_receive"), {6, 10})
        self.assertEqual(seqs("--lane", "native"), {3, 4, 5, 13, 15})
        self.assertEqual(seqs("--phase", "boot"), set(range(0, 11)))
        self.assertEqual(seqs("--thread", "10"), {6, 7, 8, 9, 10})  # emitter or meaningful peer
        self.assertEqual(seqs("--frame", "0:0", "--lane", "native", "--kind", "task_begin"), {3})

    def test_thread_zero_matches_real_threads_not_unused_zero_fields(self):
        result = self.run_inspector(make(), "--thread", "0")
        self.assertEqual(result.returncode, 0, result.stderr)
        # Emitter thread 0 (gfx): 3, 4, 5, 13, 15. Records 6 and 10 carry a gfx producer with role and
        # generation. Every other record only has unused zero peer/producer fields and must not match.
        self.assertEqual(set(parse_rows(result.stdout)), {3, 4, 5, 6, 10, 13, 15})

    def test_limit_and_time_order_do_not_change_counts(self):
        records = rows()
        records[0]["monotonic_ns"] = 10**9  # slot order is not chronology
        lines = make(records=records)
        self.assertEqual(set(parse_rows(self.run_inspector(lines, "--limit", "2").stdout)), {0, 1})
        self.assertEqual(list(parse_rows(self.run_inspector(lines, "--limit", "1").stdout)), [0])
        timed = self.run_inspector(lines, "--limit", "1", "--by-time").stdout
        self.assertNotIn(0, parse_rows(timed))
        self.assertEqual(parse_rows(self.run_inspector(lines, "--limit", "0").stdout), {})
        self.assertEqual(len(parse_rows(self.run_inspector(lines, "--limit", "100").stdout)), 16)

    def test_structural_failures(self):
        text = dump(make())
        self.assert_invalid(text.replace("\n", "\r\n"))
        self.assert_invalid(text[:-1])
        self.assert_invalid("".join(text.splitlines(True)[:-1]))
        self.assert_invalid(text + text.splitlines(True)[-1])
        self.assert_invalid(text.replace('"seq":1,', '"seq":1,"seq":1,', 1))
        self.assert_invalid(text.replace('"monotonic_ns":1000', '"monotonic_ns":NaN', 1))
        self.assert_invalid("[]\n")
        self.assert_invalid(dump(make()[1:]))

    def test_header_failures(self):
        for change, field in (({"format": "other"}, "sk2-scheduler"), ({"version": 2}, "version"),
                              ({"capacity": 1024}, "capacity"), ({"last_frame": -1}, "last_frame"),
                              ({"last_frame": 4611686018427387903}, "last_frame"),
                              ({"determinism_log": 0}, "determinism_log"), ({"clock": ""}, "clock")):
            with self.subTest(change=change):
                self.assert_invalid(make(header=change), field)
        self.assertEqual(self.run_inspector(make(header={"last_frame": 4611686018427387902})).returncode, 0)
        header = copy.deepcopy(HEADER)
        del header["scope"]
        self.assert_invalid([header], "scope")

    def test_record_failures(self):
        cases = {
            "seq": ({"seq": 5}, "sequence"),
            "kind": ({"kind": "teleport"}, "kind"),
            "lane": ({"lane": "native"}, "lane"),
            "phase": ({"phase": "late"}, "phase"),
            "api": ({"api": "recv2"}, "api"),
            "frame": ({"frame": 3}, "frame"),
            "boot": ({"frame": 1, "phase": "boot"}, "boot"),
            "started": ({"input_started": 1}, "input_started"),
            "boot started": ({"input_started": True}, "input_started"),
            "pre not started": ({"phase": "pre_input"}, "input_started"),
            "post not started": ({"phase": "post_input", "frame": 1}, "input_started"),
            "bool": ({"jam": 1}, "jam"),
            "thread": ({"thread": 2**31}, "thread"),
            "role": ({"role": 6, "lane": "native"}, "role"),
            "source": ({"source": 7}, "source"),
            "occupancy": ({"occupancy_after": -2}, "occupancy_after"),
            "pc": ({"callsite_pc": 2**32}, "callsite_pc"),
            "count": ({"count": 1}, "count"),
            "type": ({"type": "mystery"}, None),
            "float": ({"generation": 1.5}, "generation"),
        }
        for name, (change, field) in cases.items():
            with self.subTest(name=name):
                body = rows()
                body[0] = {**body[0], **change}
                self.assert_invalid(make(records=body), field)
        body = make()
        del body[3]["task_data"]
        self.assert_invalid(body)
        body = make()
        body[3]["extra"] = 1
        self.assert_invalid(body)

    def test_footer_failures(self):
        for name, change in (("count", {"records": 3}), ("reason", {"reason": "done"}),
                             ("closed", {"window_closed": False}), ("complete", {"complete": False}),
                             ("overflow", {"overflow": 1}), ("missing", {"records": None})):
            with self.subTest(name=name):
                lines = make()
                if change.get("records", 0) is None:
                    del lines[-1]["records"]
                else:
                    lines[-1].update(change)
                self.assert_invalid(lines)
        lines = make("overflow")
        lines[-1]["overflow"] = 0
        self.assert_invalid(lines)
        lines = make("game_stop")
        lines[-1]["window_closed"] = True
        self.assert_invalid(lines)
        lines = make("game_stop")
        lines[-1]["identity_overflow"] = True  # a complete footer cannot have an exhausted identity registry
        self.assert_invalid(lines)
        lines = make("identity_overflow")
        lines[-1]["identity_overflow"] = False
        self.assert_invalid(lines)
        lines = make("frame_limit")
        del lines[-1]["identity_overflow"]
        self.assert_invalid(lines)

    def test_record_count_is_bounded_while_scanning(self):
        template = json.dumps({**DEFAULTS, "seq": "SEQ"}, separators=(",", ":")).replace('"SEQ"', "%d") + "\n"
        text = dump(make(records=[])[:1]) + "".join(template % seq for seq in range(65537))
        result = self.run_inspector(text)  # no footer: only the scan itself can reject record 65537 first
        self.assertEqual(result.returncode, 2)
        self.assertTrue(result.stderr.startswith("ERROR: line 65538:"), result.stderr[:80])
        self.assertIsNotNone(re.search(r"capacity", result.stderr))

    def test_invalid_beats_incomplete_and_filters_do_not_hide_corruption(self):
        lines = make("overflow")
        lines[5]["kind"] = "teleport"
        self.assert_invalid(lines, "kind")
        lines = make()
        lines[-3]["seq"] = 99
        self.assertEqual(self.run_inspector(lines, "--frame", "0:0").returncode, 2)

    def test_option_errors(self):
        for options in (("--frame", "3:1"), ("--kind", "bogus"), ("--limit", "-1")):
            with self.subTest(options=options):
                self.assertEqual(self.run_inspector(make(), *options).returncode, 2)


if __name__ == "__main__":
    unittest.main()
