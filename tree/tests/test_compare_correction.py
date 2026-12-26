"""Synthetic fixtures for scripts/compare-correction.py (Gate H: corrected re-simulation against a straight run).

Every file is built here from the helper builders of test_compare_restore; none comes from the game. Outputs are checked
by exit status and key fields."""

import copy
import importlib.util
import io
import json
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
import tempfile
import unittest

import test_audit_determinism as audits
import test_compare_restore as base

spec = importlib.util.spec_from_file_location(
    "compare_correction", Path(__file__).resolve().parents[1] / "scripts" / "compare-correction.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)


class Run(base.Log):
    """A Log whose frames can be played with a mispredicted input (WRONG) and that keeps several checkpoints."""

    def __init__(self):
        self.wrong, self.bounds, self.checkpoints = False, [], {}
        super().__init__()

    def mark(self, kind, completed):
        self.bounds.append((kind, completed, self.wrong))
        super().mark(kind, completed)

    def frame(self, frame):
        records = super().frame(frame)
        if self.wrong:
            for record in records:
                if record["type"] in ("input_before", "input_after"):
                    record["pads"] = audits.pads(frame + 500)
        return records

    def play(self, frames, wrong=False):
        self.wrong = wrong
        self.run(frames)
        self.wrong = False
        return self

    def checkpoint(self, frontier_after=False):
        super().checkpoint()
        self.checkpoints[self.clock] = (dict(self.requests), dict(self.os_calls), self.ticks)
        return self

    def restore(self, to=None):
        self.clock = self.checkpoint_at if to is None else to
        self.requests, self.os_calls, self.ticks = (dict(self.checkpoints[self.clock][0]),
                                                    dict(self.checkpoints[self.clock][1]), self.checkpoints[self.clock][2])
        self.mark("restore", self.clock)
        self.frontier()
        self.marks.append(("restore", self.clock))
        return self

    def trace_items(self):
        items = []
        for kind, completed, wrong in self.bounds:
            if kind == "frontier":
                items.append(base.frontier(completed, rdram=completed * 17 + 1 if wrong else None,
                                           chunk=5 if wrong else None))
            else:
                items.append(base.marker(kind, completed))
        return items


def straight(frames, checkpoint_at=None):
    run = Run().run(frames if checkpoint_at is None else checkpoint_at)
    if checkpoint_at is not None:
        run.checkpoint().run(frames - checkpoint_at)
    return run


def simple(before=3, wrong_frames=2, after=4, wrong=True):
    """checkpoint at BEFORE, WRONG_FRAMES frames of the abandoned branch, restore, AFTER frames of the corrected one."""
    run = Run().run(before).checkpoint().play(wrong_frames, wrong).restore()
    return run.run(after)


class Correction(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.count = 0

    def write(self, records):
        self.count += 1
        path = self.root / f"file{self.count}.ndjson"
        path.write_text("".join(json.dumps(record, separators=(",", ":")) + "\n" for record in records),
                        encoding="utf-8")
        return str(path)

    def trace(self, run, hook=None):
        items = run.trace_items()
        if hook:
            hook(items)
        return self.write(base.trace_records(items))

    def det(self, run, hook=None, version=6):
        return self.write(run.finish(hook, version))

    def verdict(self, ref, cor, *, ref_hook=None, cor_hook=None, det=True, det_hook=None, cor_det_hook=None,
                options=(), ref_trace=None):
        args = [ref_trace or self.trace(ref, ref_hook), self.trace(cor, cor_hook)]
        if det:
            args = ["--determinism", self.det(ref), self.det(cor, cor_det_hook or det_hook), *options, *args]
        else:
            args = [*options, *args]
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = tool.main(args)
        return code, out.getvalue(), err.getvalue()

    def expect(self, code, ref, cor, *needles, **options):
        result, out, err = self.verdict(ref, cor, **options)
        self.assertEqual(result, code, out + err)
        for needle in needles:
            self.assertIn(needle, out + err)
        return out

    def test_match_with_a_diverging_abandoned_pass(self):
        out = self.expect(0, straight(7), simple(), "MATCH (committed branch == reference): 8 frontiers, 0 slices, 0 determinism records",
                          "1 abandoned passes, 1 of them diverged from the reference",
                          "selected fields only, not proof of full determinism", det=False)
        self.assertIn("2 compared with REF, 2 differ; first at completed=4 field=rdram_hash", out)
        self.assertIn("first differing 64 KiB chunk: index 5", out)

    def test_match_with_determinism_and_the_mispredicted_input_is_named(self):
        out = self.expect(0, straight(7), simple(), "MATCH (committed branch == reference)",
                          "1 of them diverged", "first applied-input difference: frame 3 input_before field=pads")
        self.assertIn("8 frontiers, 7 slices, 49 determinism records", out)
        self.assertIn("INFO slices: 7 REF, 7 COR committed, 7 compared, 0 only in REF, 0 only in COR", out)

    def test_committed_frontier_differing_after_the_correction_is_reported(self):
        def damage(items):
            items[-1] = base.frontier(7, rdram=1, chunk=5)
        out = self.expect(1, straight(7), simple(), "DIFFERENCE: committed frontier completed=7", "field=rdram_hash",
                          "index 5", det=False, cor_hook=damage)
        self.assertNotIn("MATCH", out)

    def test_committed_determinism_record_differing_is_reported(self):
        def damage(items):
            restored = max(i for i, item in enumerate(items) if item["type"] == "restore")
            for item in items[restored:]:
                if item["type"] == "delivery" and item["frame"] == 4 and item["phase"] == "post_input" and item["source"] == 1:
                    item["message"] += 1
                    break
        out = self.expect(1, straight(7), simple(), "DIFFERENCE: slice 4 -> 5 record 4 delivery frame=4",
                          "field=message", cor_det_hook=damage)
        self.assertNotIn("MATCH", out)

    def test_abandoned_pass_identical_to_the_reference_is_vacuous(self):
        cor = simple(wrong=False)
        out = self.expect(1, straight(7), cor, "VACUOUS TEST", "--allow-identical-abandoned")
        self.assertNotIn("MATCH", out)
        out = self.expect(0, straight(7), cor, "MATCH (committed branch == reference)",
                          "1 abandoned passes, 0 of them diverged", options=("--allow-identical-abandoned",))
        self.assertIn("[identical to REF: control case]", out)

    def test_input_difference_without_state_difference_is_vacuous(self):
        cor = simple(wrong=False)
        for index, item in enumerate(cor.items):  # mispredicted input in the abandoned pass, state frontiers untouched
            if item["type"] == "restore":
                break
            if item["type"] in ("input_before", "input_after") and item["frame"] in (3, 4):
                item["pads"] = audits.pads(item["frame"] + 500)
        out = self.expect(1, straight(7), cor, "VACUOUS TEST", "first applied-input difference: frame 3",
                          "[input differed, state identical: does not count as divergence]")
        self.assertNotIn("MATCH", out)
        out = self.expect(0, straight(7), cor, "1 abandoned passes, 0 of them diverged",
                          "[input differed, state identical", options=("--allow-identical-abandoned",))

    def test_two_restores_from_one_checkpoint(self):
        run = Run().run(3).checkpoint().play(2, True).restore().run(2).restore().run(4)
        out = self.expect(0, straight(7), run, "2 abandoned passes, 1 of them diverged")
        self.assertIn("restore 2 to completed=3: abandoned pass 2 frontier(s); 2 compared with REF, 0 differ", out)

    def test_two_checkpoint_groups(self):
        run = Run().run(2).checkpoint().play(2, True).restore().run(3)
        run.checkpoint().play(2, True).restore().run(3)
        out = self.expect(0, straight(8), run, "2 abandoned passes, 2 of them diverged")
        self.assertIn("restore 2 to completed=5", out)

    def test_nested_checkpoints_restore_inner_then_outer(self):
        run = Run().run(2).checkpoint().run(1).checkpoint().play(2, True).restore(3).run(2).restore(2).run(5)
        out = self.expect(0, straight(7), run, "2 abandoned passes, 1 of them diverged")
        self.assertIn("restore 2 to completed=2: abandoned pass 3 frontier(s)", out)

    def test_restore_of_an_abandoned_checkpoint_is_invalid(self):
        run = Run().run(2).checkpoint().run(1).checkpoint().play(2, True).restore(2).run(3).restore(3).run(4)
        self.expect(2, straight(7), run, "restore (3, 3) does not equal a checkpoint marker seen earlier", det=False)

    def test_reference_with_a_restore_marker_is_invalid(self):
        self.expect(2, simple(), simple(), "reference run must not contain a restore marker", det=False)

    def test_reference_checkpoint_markers_are_ignored(self):
        self.expect(0, straight(7, checkpoint_at=2), simple(), "MATCH")

    def test_restore_without_a_matching_checkpoint_is_invalid(self):
        def damage(items):
            items[items.index(next(item for item in items if item["type"] == "marker" and item["event"] == "restore"))] = \
                base.marker("restore", 2)
        self.expect(2, straight(7), simple(), "does not equal a checkpoint marker seen earlier", det=False, cor_hook=damage)

    def test_cor_without_a_restore_has_nothing_to_prove(self):
        self.expect(2, straight(7), straight(7), "contains no restore marker", det=False)

    def test_no_common_frontier_inside_the_corrected_window(self):
        self.expect(2, straight(3), simple(), "no common frontier inside the corrected window (3, 5] of restore 1",
                    det=False)

    def test_no_common_frontier_after_the_last_restore(self):
        run = Run().run(3).checkpoint().restore().run(4)  # empty abandoned pass: no window
        out = self.expect(2, straight(3), run, "no common frontier after the last restore (completed > 3)", det=False,
                          options=("--allow-identical-abandoned",))
        self.assertNotIn("MATCH", out)

    def test_empty_abandoned_pass_is_info(self):
        run = Run().run(3).checkpoint().restore().run(4)
        self.expect(0, straight(7), run, "empty abandoned pass, no corrected window to check", det=False,
                    options=("--allow-identical-abandoned",))

    def test_forced_restored_frontier_must_equal_the_checkpointed_one(self):
        def damage(items):
            restored = next(i for i, item in enumerate(items) if item.get("event") == "restore") + 1
            items[restored] = base.frontier(3, park=99)
        self.expect(1, straight(7), simple(), "restored frontier differs from its checkpoint", "completed=3",
                    "field=park_digest", det=False, cor_hook=damage)

    def test_different_step_granularity_matches_on_common_frontiers(self):
        def coarse(items):
            items.remove(next(item for item in items if item["type"] == "frontier" and item["completed"] == 6))
        out = self.expect(0, straight(7), simple(), "MATCH", "1 only in REF", det=False, cor_hook=coarse)
        self.assertIn("INFO frontiers: 8 REF, 7 COR committed, 7 common, 1 only in REF, 0 only in COR", out)

    def test_different_determinism_granularity_reports_slices_only_in_one_run(self):
        def coarse(items):
            items.remove(next(item for item in items if item["type"] == "frontier" and item["completed"] == 6))
        out = self.expect(0, straight(7), simple(), "MATCH (committed branch == reference)", det_hook=coarse,
                          cor_hook=lambda items: items.remove(
                              next(item for item in items if item["type"] == "frontier" and item["completed"] == 6)))
        self.assertIn("INFO slices: 7 REF, 6 COR committed, 5 compared, 2 only in REF, 1 only in COR", out)

    def test_counters_are_compared_by_value(self):
        def shift(items):
            restored = max(i for i, item in enumerate(items) if item["type"] == "restore")
            for item in items[restored:]:
                if item["type"] == "delivery" and item["source"] == 5:
                    item["request"] += 5
        out = self.expect(1, straight(7), simple(), "field=request", "request[producer role 5 thread 6 generation 1]",
                          cor_det_hook=shift)
        self.assertNotIn("MATCH", out)

    def test_determinism_log_must_be_version_6_and_agree_with_its_trace(self):
        ref, cor = straight(7), simple()
        args = ["--determinism", self.det(ref), self.det(cor, version=5), self.trace(ref), self.trace(cor)]
        err = io.StringIO()
        with redirect_stdout(io.StringIO()), redirect_stderr(err):
            self.assertEqual(tool.main(args), 2)
        self.assertIn("version 6", err.getvalue())
        out = self.verdict(ref, cor, ref_trace=self.trace(straight(6)))
        self.assertEqual(out[0], 2, out)
        self.assertIn("boundary records differ", out[2])

    def test_truncated_trace_is_invalid(self):
        ref = straight(7)
        path = Path(self.trace(ref))
        path.write_text(path.read_text()[:-20], encoding="utf-8")
        cor = self.trace(simple())
        err = io.StringIO()
        with redirect_stdout(io.StringIO()), redirect_stderr(err):
            self.assertEqual(tool.main([str(path), cor]), 2)

    def test_straight_runs_match(self):
        out = self.expect(0, straight(7), straight(7, checkpoint_at=2), "MATCH (straight runs equal): 8 frontiers, 7 slices, "
                          "49 determinism records", "selected fields only, not proof of full determinism",
                          options=("--straight",))
        self.assertIn("INFO frontiers: 8 REF, 8 COR committed, 8 common, 0 only in REF, 0 only in COR", out)
        self.assertIn("INFO slices: 7 REF, 7 COR committed, 7 compared, 0 only in REF, 0 only in COR", out)

    def test_straight_frontier_difference_names_the_chunk(self):
        def damage(items):
            items[-1] = base.frontier(7, rdram=1, chunk=5)
        out = self.expect(1, straight(7), straight(7), "DIFFERENCE: frontier completed=7", "field=rdram_hash",
                          "index 5", det=False, cor_hook=damage, options=("--straight",))
        self.assertNotIn("MATCH", out)

    def test_straight_determinism_record_difference(self):
        def damage(items):
            for item in items:
                if item["type"] == "delivery" and item["frame"] == 4 and item["phase"] == "post_input" and item["source"] == 1:
                    item["message"] += 1
                    break
        out = self.expect(1, straight(7), straight(7), "DIFFERENCE: slice", "delivery frame=4", "field=message",
                          cor_det_hook=damage, options=("--straight",))
        self.assertNotIn("MATCH", out)

    def test_straight_rejects_a_restore_in_either_file(self):
        for ref, cor in ((simple(), straight(7)), (straight(7), simple())):
            for det in (False, True):
                result, out, err = self.verdict(ref, cor, det=det, options=("--straight",))
                self.assertEqual(result, 2, out + err)
                self.assertNotIn("MATCH", out)
        result, out, err = self.verdict(simple(), straight(7), det=False, options=("--straight",))
        self.assertIn("must not contain a restore marker", err)

    def test_straight_restore_only_in_the_determinism_log_is_invalid(self):
        ref, cor = straight(7), straight(7)
        args = ["--straight", "--determinism", self.det(ref), self.det(simple()), self.trace(ref), self.trace(cor)]
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            self.assertEqual(tool.main(args), 2)

    def test_straight_different_granularity_matches_on_common(self):
        def coarse(items):
            items.remove(next(item for item in items if item["type"] == "frontier" and item["completed"] == 6))
        out = self.expect(0, straight(7), straight(7), "MATCH (straight runs equal): 7 frontiers", "1 only in REF",
                          cor_hook=coarse, det_hook=coarse, options=("--straight",))
        self.assertIn("INFO frontiers: 8 REF, 7 COR committed, 7 common, 1 only in REF, 0 only in COR", out)

    def test_straight_require_common(self):
        self.expect(0, straight(7), straight(7), "8 frontiers", det=False, options=("--straight", "--require-common", "8"))
        self.expect(2, straight(7), straight(3), "--require-common demands 5", det=False,
                    options=("--straight", "--require-common", "5"))
        self.expect(0, straight(7), straight(3), "MATCH (straight runs equal): 4 frontiers", det=False,
                    options=("--straight",))

    def test_straight_conflicts_with_allow_identical_abandoned(self):
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as raised:
                tool.main(["--straight", "--allow-identical-abandoned", self.trace(straight(3)), self.trace(straight(3))])
        self.assertEqual(raised.exception.code, 2)

    def test_default_mode_still_requires_a_restore_marker(self):
        self.expect(2, straight(7), straight(7), "contains no restore marker", det=False)


if __name__ == "__main__":
    unittest.main()
