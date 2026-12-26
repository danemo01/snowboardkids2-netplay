"""Tests of scripts/summarize-checkpoint-timing.py on synthetic timing files (the runtime's real files have the same shape)."""

import copy
import importlib.util
import io
import json
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location(
    "summarize", Path(__file__).resolve().parents[1] / "scripts" / "summarize-checkpoint-timing.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

HEADER = {"type": "header", "format": "sk2-checkpoint-timing", "version": 1, "clock": "steady_clock_ns",
          "lean": False, "trace": True, "verify_extent": False}


def checkpoint(op, total=1_000_000, result="saved", lean=False):
    return {"type": "checkpoint", "op": op, "completed": 10, "result": result, "lean": lean, "total_ns": total,
            "validation_ns": 1000, "domain_save_ns": 2000, "extent_check_ns": 10, "verify_extent_ns": 0,
            "thread_save_ns": 3000, "memcpy_ns": 400_000, "memcpy_bytes": 8_000_000, "hash_ns": 500_000, "log_ns": 20}


def restore(op, total=900_000, lean=False):
    return {"type": "restore", "op": op, "completed": 10, "result": "restored", "lean": lean, "total_ns": total,
            "validation_ns": 1000, "marker_ns": 30, "memcpy_ns": 300_000, "memcpy_bytes": 8_000_000, "zero_ns": 5,
            "zero_bytes": 0, "domain_restore_ns": 4000, "thread_rewind_ns": 50_000,
            "threads": [{"id": 2, "ns": 20_000}, {"id": 5, "ns": 25_000}], "verify_park_ns": 100,
            "verify_domain_ns": 2000, "verify_hash_ns": 400_000, "log_ns": 40}


def frame(completed, ns=16_000_000):
    return {"type": "frame", "completed": completed, "admit_to_complete_ns": ns}


def settle(completed, frames=1):
    return {"type": "settle", "completed": completed, "frames": frames, "admit_to_settle_ns": 20_000_000,
            "complete_to_settle_ns": 1_000_000, "render_ns": 9_000_000, "render_calls": 2, "frontier_hook_ns": 3_000_000,
            "observer_ns": 0}


def good_body():
    return [checkpoint(1), frame(11), settle(11), restore(2), frame(11), settle(11),
            checkpoint(3, total=2_000_000), restore(4, total=1_100_000)]


class Summary(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name) / "timing.jsonl"

    def write(self, body, header=HEADER, footer=True, count=None):
        lines = [header] + body + ([{"type": "end", "lines": len(body) if count is None else count}] if footer else [])
        self.path.write_text("".join(json.dumps(line) + "\n" for line in lines), encoding="utf-8")

    def run_tool(self, *arguments):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = tool.main([str(self.path), *arguments])
        return code, out.getvalue(), err.getvalue()

    def test_valid_file_is_summarised_with_median_p95_max_and_classes(self):
        self.write(good_body())
        code, out, _ = self.run_tool("--json")
        self.assertEqual(code, 0)
        summary = json.loads(out)
        checkpoints = summary["operations"]["checkpoint"]
        self.assertEqual((checkpoints["count"], checkpoints["refused"]), (2, 0))
        self.assertAlmostEqual(checkpoints["total"]["median_ms"], 1.5)  # median of 1.0 and 2.0 ms
        self.assertAlmostEqual(checkpoints["total"]["p95_ms"], 2.0)     # nearest rank
        self.assertAlmostEqual(checkpoints["total"]["max_ms"], 2.0)
        self.assertEqual(checkpoints["phases"]["hash_ns"]["class"], "diagnostic")
        self.assertEqual(checkpoints["phases"]["memcpy_ns"]["class"], "inherent")
        self.assertAlmostEqual(checkpoints["inherent"]["median_ms"], 0.40601)  # 1000+2000+10+3000+400000 ns
        self.assertEqual(checkpoints["memcpy_bytes"]["max"], 8_000_000)
        restores = summary["operations"]["restore"]
        self.assertEqual(restores["phases"]["verify_domain_ns"]["class"], "verification")
        self.assertEqual(sorted(restores["threads"]), ["2", "5"])
        self.assertEqual(summary["frames"]["settle"]["count"], 2)
        self.assertEqual(summary["frames"]["settle"]["multi_frame_settles"], 0)
        self.assertAlmostEqual(summary["frames"]["settle"]["render_ns"]["median_ms"], 9.0)
        code, text, _ = self.run_tool()
        self.assertEqual(code, 0)
        self.assertIn("checkpoint: 2 done", text)
        self.assertIn("[diagnostic]", text)

    def test_refused_operations_are_counted_not_averaged(self):
        refused = {key: (0 if key.endswith("_ns") or key == "memcpy_bytes" else value) for key, value in checkpoint(5).items()}
        body = good_body() + [dict(refused, result="refused", total_ns=50)]
        self.write(body)
        summary = json.loads(self.run_tool("--json")[1])
        self.assertEqual((summary["operations"]["checkpoint"]["count"], summary["operations"]["checkpoint"]["refused"]), (2, 1))

    def test_lean_header_requires_lean_operation_lines(self):
        lean = dict(HEADER, lean=True, trace=False)
        self.write([checkpoint(1, lean=True), restore(2, lean=True)], header=lean)
        self.assertEqual(self.run_tool()[0], 0)
        self.write([checkpoint(1, lean=False)], header=lean)
        self.assertEqual(self.run_tool()[0], 2)

    def test_invalid_files_are_rejected_without_a_summary(self):
        def mutated(change):
            body = copy.deepcopy(good_body())
            change(body)
            return body
        cases = {
            "missing key": mutated(lambda body: body[0].pop("hash_ns")),
            "extra key": mutated(lambda body: body[0].update(extra=1)),
            "negative": mutated(lambda body: body[0].update(hash_ns=-1)),
            "float": mutated(lambda body: body[0].update(hash_ns=1.5)),
            "bool as int": mutated(lambda body: body[0].update(memcpy_bytes=True)),
            "phases exceed total": mutated(lambda body: body[0].update(total_ns=10)),
            "operation gap": mutated(lambda body: body[3].update(op=5)),
            "bad result": mutated(lambda body: body[0].update(result="weird")),
            "threads exceed rewind": mutated(lambda body: body[3].update(thread_rewind_ns=1)),
            "threads shape": mutated(lambda body: body[3].update(threads=[{"id": 1}])),
            "zero-frame settle": mutated(lambda body: body[2].update(frames=0)),
            "settle order": mutated(lambda body: body[2].update(admit_to_settle_ns=1)),
            "unknown type": mutated(lambda body: body.append({"type": "mystery"})),
        }
        for name, body in cases.items():
            with self.subTest(name):
                self.write(body)
                code, out, err = self.run_tool()
                self.assertEqual((code, out), (2, ""))
                self.assertIn("invalid", err)

    def test_framing_is_validated(self):
        self.write(good_body(), footer=False)
        self.assertEqual(self.run_tool()[0], 2)
        self.write(good_body(), count=3)
        self.assertEqual(self.run_tool()[0], 2)
        self.write(good_body(), header=dict(HEADER, version=2))
        self.assertEqual(self.run_tool()[0], 2)
        self.write(good_body(), header={key: value for key, value in HEADER.items() if key != "trace"})
        self.assertEqual(self.run_tool()[0], 2)
        self.write(good_body())
        self.path.write_bytes(self.path.read_bytes().replace(b"\n", b"\r\n"))
        self.assertEqual(self.run_tool()[0], 2)
        self.write(good_body())
        self.path.write_bytes(self.path.read_bytes() + b"\n")
        self.assertEqual(self.run_tool()[0], 2)  # a blank line is not JSON
        self.path.write_bytes(b"\xff\xfe")
        self.assertEqual(self.run_tool()[0], 2)
        self.path.write_text("")
        self.assertEqual(self.run_tool()[0], 2)
        self.assertEqual(tool.main([str(self.path.parent / "absent.jsonl")]), 2)

    def test_multi_frame_settles_are_reported(self):
        self.write([checkpoint(1), frame(1), frame(2), settle(2, frames=2)])
        summary = json.loads(self.run_tool("--json")[1])
        self.assertEqual(summary["frames"]["settle"]["multi_frame_settles"], 1)

    # ---- version 2 (hidden frames) ----------------------------------------------------------------------------------
    @staticmethod
    def frame2(completed, hidden, gap=10_000_000, ns=1_000_000):
        return {"type": "frame", "completed": completed, "hidden": hidden, "gap_before_ns": gap, "admit_to_complete_ns": ns}

    @staticmethod
    def settle2(completed, hidden_frames, visible_frames, request=90_000_000, render=24_000_000, render_hidden=0, skipped=0):
        frames = hidden_frames + visible_frames
        return {"type": "settle", "completed": completed, "frames": frames, "hidden_frames": hidden_frames,
                "visible_frames": visible_frames, "request_to_settle_ns": request, "admit_to_settle_ns": request - 5_000_000,
                "complete_to_settle_ns": 1_000_000, "render_ns": render, "render_calls": 3 * visible_frames,
                "render_hidden_ns": render_hidden, "render_hidden_calls": 0, "skipped_display_lists": skipped,
                "skipped_screen_updates": hidden_frames, "frontier_hook_ns": 0, "observer_ns": 0}

    def write2(self, body, **kwargs):
        self.write(body, header={**HEADER, "version": 2}, **kwargs)

    def test_version_two_attributes_hidden_and_visible_frames(self):
        self.write2([self.frame2(1, True), self.frame2(2, True), self.settle2(2, 2, 0, request=10_000_000, render=0, skipped=2),
                     self.frame2(3, False), self.settle2(3, 0, 1, request=30_000_000),
                     self.frame2(4, True), self.frame2(5, False), self.settle2(5, 1, 1, request=40_000_000, skipped=1)])
        code, out, _ = self.run_tool("--json")
        self.assertEqual(code, 0)
        modes = json.loads(out)["modes"]
        self.assertEqual(modes["frame_hidden"]["count"], 3)
        self.assertEqual(modes["frame_visible"]["count"], 2)
        self.assertEqual(modes["settle_all_hidden"]["frames"], 2)
        self.assertAlmostEqual(modes["settle_all_hidden"]["request_to_settle_per_frame_ns"]["median_ms"], 5.0)
        self.assertAlmostEqual(modes["settle_all_visible"]["request_to_settle_per_frame_ns"]["median_ms"], 30.0)
        self.assertAlmostEqual(modes["settle_mixed"]["request_to_settle_per_frame_ns"]["median_ms"], 20.0)
        self.assertEqual(modes["settle_all_hidden"]["skipped_display_lists"], 2)
        self.assertEqual(modes["settle_mixed"]["skipped_display_lists"], 1)
        text = self.run_tool()[1]
        self.assertIn("settle_all_hidden", text)
        self.assertIn("request_to_settle_per_frame_ns", text)

    def test_version_two_is_validated_strictly(self):
        base = [self.frame2(1, False), self.settle2(1, 0, 1)]
        self.write2(base)
        self.assertEqual(self.run_tool()[0], 0)
        bad = {
            "hidden not a bool": lambda b: b[0].update(hidden=1),
            "version-1 frame shape": lambda b: b.__setitem__(0, frame(1)),
            "frame counts disagree": lambda b: b[1].update(visible_frames=2),
            "missing key": lambda b: b[1].pop("request_to_settle_ns"),
            "extra key": lambda b: b[1].update(extra=1),
            "negative gap": lambda b: b[0].update(gap_before_ns=-1),
        }
        for name, change in bad.items():
            with self.subTest(name):
                body = copy.deepcopy(base)
                change(body)
                self.write2(body)
                self.assertEqual(self.run_tool()[0], 2)
        self.write([self.frame2(1, False), self.settle2(1, 0, 1)])  # version 2 lines under a version 1 header
        self.assertEqual(self.run_tool()[0], 2)
        self.write(base, header={**HEADER, "version": 3})
        self.assertEqual(self.run_tool()[0], 2)

    def test_version_one_files_are_still_read_without_modes(self):
        self.write(good_body())
        summary = json.loads(self.run_tool("--json")[1])
        self.assertNotIn("modes", summary)


if __name__ == "__main__":
    unittest.main()
