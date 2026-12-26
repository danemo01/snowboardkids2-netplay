"""Synthetic fixtures for scripts/compare-audio-trace.py (audio stage A3: a session's committed audio against a straight replay).

Every trace is built here; none comes from the game. Outputs are checked by exit status and key fields."""

import importlib.util
import io
import json
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location(
    "compare_audio_trace", Path(__file__).resolve().parents[1] / "scripts" / "compare-audio-trace.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

HEADER = {"format": "sk2-audio-trace", "version": 1}


def digest(frame, index, branch=0):
    """The hash of buffer `index` of `frame` on timeline `branch` (0: the committed one)."""
    return f"{(frame * 1000003 + index * 7919 + branch * 104729 + 1) & 0xFFFFFFFFFFFFFFFF:016x}"


class Trace:
    """Lines of a trace. `frame` appends the buffers of one simulated frame; `restore` starts a new pass."""

    def __init__(self):
        self.lines, self.number, self.start = [dict(HEADER)], 0, 0

    def frame(self, frame, branch=0, muted=False, buffers=2, size=1472, rate=22050):
        for index in range(buffers):
            self.lines.append({"pass": self.number, "from": self.start, "completed": frame, "vis": 2 * frame + index + 1,
                               "rate": rate, "bytes": size, "fnv": digest(frame, index, branch), "muted": muted})
        return self

    def frames(self, first, last, **options):
        for frame in range(first, last + 1):
            self.frame(frame, **options)
        return self

    def restore(self, frontier):
        self.number += 1
        self.start = frontier
        return self

    def text(self):
        return "".join(json.dumps(line, separators=(",", ":")) + "\n" for line in self.lines)


def straight(first=3, last=60):
    return Trace().frames(first, last)


def session():
    """Frames 3..60. Two rollbacks: frames 18..20 were first simulated on a wrong timeline (heard), then corrected; frames
    40..41 were re-simulated with the same result."""
    trace = Trace().frames(3, 17).frames(18, 20, branch=1)
    trace.restore(18).frames(18, 20, muted=True).frames(21, 41)
    trace.restore(40).frames(40, 41, muted=True).frames(42, 60)
    return trace


class CompareAudioTrace(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.count = 0

    def write(self, content):
        self.count += 1
        path = Path(self.directory.name) / f"trace-{self.count}.jsonl"
        path.write_text(content if isinstance(content, str) else content.text(), encoding="utf-8")
        return str(path)

    def run_tool(self, *arguments):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = tool.main([str(argument) for argument in arguments])
        return code, out.getvalue(), err.getvalue()

    def expect_error(self, content, needle, *more):
        code, out, err = self.run_tool(self.write(straight()), self.write(content), *more)
        self.assertEqual(code, 2, out + err)
        self.assertIn(needle, err)

    def test_session_matches_its_straight_replay(self):
        code, out, err = self.run_tool(self.write(straight()), self.write(session()), "--require-restore")
        self.assertEqual(code, 0, out + err)
        self.assertIn("MATCH (committed audio == reference): 58 frames, 116 buffers, 170752 bytes; 2 restores, "
                      "5 re-simulated frames, 3 heard differently", out)
        self.assertIn("INFO: 3 frames were heard differently from what was committed (frames 18, 19, 20)", out)

    def test_committed_hash_difference(self):
        run = session()
        target = [line for line in run.lines if line.get("completed") == 19 and line["muted"]][1]
        target["fnv"] = "00000000000000aa"
        code, out, _ = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 1)
        self.assertIn("DIFFERENCE: frame 19 buffer 1 field=fnv", out)
        self.assertIn("RUN=00000000000000aa", out)
        self.assertIn("(committed by pass 1)", out)

    def test_an_abandoned_pass_is_not_compared(self):
        run = session()
        for line in run.lines:
            if line.get("completed") in (18, 19, 20) and not line["muted"]:
                line["fnv"] = "ffffffffffffffff"
                line["bytes"] = 2944
        code, out, err = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 0, out + err)

    def test_buffer_count_and_size_differences(self):
        run = session()
        run.lines.append({"pass": 2, "from": 40, "completed": 60, "vis": 999, "rate": 22050, "bytes": 1472, "fnv": digest(60, 2), "muted": False})
        code, out, _ = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 1)
        self.assertIn("DIFFERENCE: frame 60 buffers REF=2 RUN=3", out)
        run = session()
        run.lines[-1]["bytes"] = 1408
        code, out, _ = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 1)
        self.assertIn("frame 60 buffer 1 field=bytes REF=1472", out)
        run = session()
        run.lines[-1]["rate"] = 32000
        code, out, _ = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 1)
        self.assertIn("field=rate", out)

    def test_a_resimulation_without_buffers_is_a_difference(self):
        # Frame 19 produced buffers at its first simulation but none when it was re-simulated: the committed frame is silent.
        run = Trace().frames(3, 17).frames(18, 20, branch=1).restore(18)
        run.frame(18, muted=True).frame(20, muted=True).frames(21, 60)
        code, out, _ = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 1)
        self.assertIn("DIFFERENCE: frame 19 buffers REF=2 RUN=0", out)

    def test_depth_one_rollback_of_the_newest_frame(self):
        run = Trace().frames(3, 9).frame(10, branch=1).restore(10).frame(10, muted=True).frames(11, 60)
        code, out, err = self.run_tool(self.write(straight()), self.write(run), "--require-restore")
        self.assertEqual(code, 0, out + err)
        self.assertIn("1 restores, 1 re-simulated frames, 1 heard differently", out)

    def test_restore_to_a_frontier_before_the_audio_starts(self):
        # Frames 0..2 have no audio in any run: they are re-simulated, but they are not compared frames.
        run = Trace().frames(3, 9).restore(0).frames(3, 9, muted=True).frames(10, 60)
        code, out, err = self.run_tool(self.write(straight()), self.write(run), "--require-common", "58")
        self.assertEqual(code, 0, out + err)
        self.assertIn("58 frames, 116 buffers", out)
        # A silent frame in one run only is compared, and differs.
        run = Trace().frames(3, 9).restore(0).frame(2, muted=True).frames(3, 9, muted=True).frames(10, 60)
        code, out, _ = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 1)
        self.assertIn("DIFFERENCE: frame 2 buffers REF=0 RUN=2", out)

    def test_mute_rule(self):
        # A frame simulated for the first time must be heard, also when it is a hidden catch-up frame.
        run = session()
        for line in run.lines:
            if line.get("completed") == 30:
                line["muted"] = True
        code, out, _ = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 1)
        self.assertIn("DIFFERENCE: frame 30 (pass 1, line", out)
        self.assertIn("simulated for the first time but its audio was muted", out)
        code, out, err = self.run_tool(self.write(straight()), self.write(run), "--no-mute-check")
        self.assertEqual(code, 0, out + err)
        # A re-simulated frame must be silent: it was heard already.
        run = session()
        for line in run.lines:
            if line.get("completed") == 41 and line["pass"] == 2:
                line["muted"] = False
        code, out, _ = self.run_tool(self.write(straight()), self.write(run))
        self.assertEqual(code, 1)
        self.assertIn("frame 41 (pass 2, line", out)
        self.assertIn("is a re-simulation but its audio was not muted", out)

    def test_reference_flags_are_ignored(self):
        reference = straight()
        for line in reference.lines[1:40]:
            line["muted"] = True
        code, out, err = self.run_tool(self.write(reference), self.write(session()))
        self.assertEqual(code, 0, out + err)

    def test_coverage(self):
        # RUN is longer than REF: the common part is compared, the rest reported.
        code, out, err = self.run_tool(self.write(straight(3, 30)), self.write(session()))
        self.assertEqual(code, 0, out + err)
        self.assertIn("INFO: 30 frames only in RUN (REF ends at frame 30)", out)
        self.assertIn("28 frames, 56 buffers", out)
        code, out, err = self.run_tool(self.write(straight(3, 30)), self.write(session()), "--require-common", "29")
        self.assertEqual(code, 2)
        self.assertIn("only 28 frames to compare (required: 29)", err)
        # REF is longer than RUN.
        code, out, err = self.run_tool(self.write(straight(3, 90)), self.write(session()))
        self.assertEqual(code, 0, out + err)
        self.assertIn("INFO: 30 frames only in REF", out)
        # --frames limits the comparison; a difference outside is not seen.
        run = session()
        run.lines[-1]["fnv"] = "0000000000000001"
        self.assertEqual(self.run_tool(self.write(straight()), self.write(run))[0], 1)
        code, out, err = self.run_tool(self.write(straight()), self.write(run), "--frames", "3:59")
        self.assertEqual(code, 0, out + err)
        self.assertIn("57 frames", out)
        self.assertEqual(self.run_tool(self.write(straight()), self.write(run), "--frames", "9:3")[0], 2)
        # No restore in RUN: fine by default, refused on request.
        self.assertEqual(self.run_tool(self.write(straight()), self.write(straight()))[0], 0)
        code, _, err = self.run_tool(self.write(straight()), self.write(straight()), "--require-restore")
        self.assertEqual(code, 2)
        self.assertIn("contains no restore", err)

    def test_reference_must_be_straight(self):
        code, _, err = self.run_tool(self.write(session()), self.write(session()))
        self.assertEqual(code, 2)
        self.assertIn("REF contains a restore", err)

    def test_straight_mode(self):
        hidden = straight()
        for line in hidden.lines[10:30]:
            line["muted"] = True
        code, out, err = self.run_tool(self.write(straight()), self.write(hidden), "--straight")
        self.assertEqual(code, 0, out + err)
        self.assertIn("MATCH (straight runs equal): 58 frames, 116 buffers, 170752 bytes", out)
        other = straight()
        other.lines[20]["fnv"] = "1234567890abcdef"
        code, out, _ = self.run_tool(self.write(straight()), self.write(other), "--straight")
        self.assertEqual(code, 1)
        self.assertIn("DIFFERENCE: frame 12 buffer 1 field=fnv", out)
        code, _, err = self.run_tool(self.write(straight()), self.write(session()), "--straight")
        self.assertEqual(code, 2)
        self.assertIn("--straight compares two straight runs", err)
        self.assertEqual(self.run_tool(self.write(straight()), self.write(straight()), "--straight", "--no-mute-check")[0], 2)

    def test_check(self):
        code, out, err = self.run_tool("--check", self.write(session()))
        self.assertEqual(code, 0, out + err)
        self.assertIn("OK: 58 frames, 126 buffers (10 muted), 185472 bytes, 2 restores", out)
        code, _, err = self.run_tool("--check", self.write("not json\n"))
        self.assertEqual(code, 2)
        self.assertEqual(self.run_tool("--check", self.write(session()), self.write(session()))[0], 2)
        self.assertEqual(self.run_tool(self.write(straight()))[0], 2)
        self.assertEqual(self.run_tool()[0], 2)

    def test_malformed_traces(self):
        good = straight().text()
        lines = good.split("\n")
        self.expect_error("", "empty file")
        self.expect_error(good[:-1], "the last line is not terminated")
        self.expect_error("\n".join(lines[1:]), "not an sk2-audio-trace version 1 header")
        self.expect_error(good.replace('"version":1', '"version":2'), "not an sk2-audio-trace version 1 header")
        self.expect_error(good + "[1]\n", "not a JSON object")
        self.expect_error(good + "{\n", "not JSON")
        code, _, err = self.run_tool(self.write(straight()), str(Path(self.directory.name) / "missing.jsonl"))
        self.assertEqual(code, 2)
        self.assertIn("missing.jsonl", err)

        def changed(**fields):
            trace = straight()
            for name, value in fields.items():
                if value is None:
                    del trace.lines[5][name]
                else:
                    trace.lines[5][name] = value
            return trace
        self.expect_error(changed(vis=None), "fields must be exactly")
        self.expect_error(changed(extra=1), "fields must be exactly")
        self.expect_error(changed(muted=0), "muted must be true or false")
        self.expect_error(changed(bytes=True), "bytes must be an integer")
        self.expect_error(changed(bytes=1471), "bytes must be a positive even number")
        self.expect_error(changed(bytes=0), "bytes must be a positive even number")
        self.expect_error(changed(rate=0), "rate must not be 0")
        self.expect_error(changed(completed=-1), "completed must not be negative")
        self.expect_error(changed(fnv="0123456789ABCDEF"), "fnv must be 16 lowercase hex digits")
        self.expect_error(changed(fnv="123"), "fnv must be 16 lowercase hex digits")
        self.expect_error(changed(fnv=5), "fnv must be a string")
        self.expect_error(changed(completed=1), "completed goes backwards without a restore")
        self.expect_error(changed(**{"from": 2}), "pass 0 starts at frontier 0")
        backwards = session()
        backwards.lines[-1]["pass"] = 1
        self.expect_error(backwards, "pass goes backwards")
        beyond = Trace().frames(3, 10).restore(30).frames(30, 31, muted=True)
        self.expect_error(beyond, "a restore to frontier 30, which was never reached")
        before = Trace().frames(3, 10).restore(8)
        before.frame(7, muted=True)
        self.expect_error(before, "completed lies before the frontier the pass was restored to")
        two = Trace().frames(3, 10).restore(8).frame(8, muted=True)
        two.start = 9
        two.frame(9, muted=True)
        self.expect_error(two, "one pass has two restore frontiers")
        self.expect_error(json.dumps(HEADER) + "\n", "only 0 frames to compare")


if __name__ == "__main__":
    unittest.main()
