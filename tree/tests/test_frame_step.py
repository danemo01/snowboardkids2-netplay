"""Deterministic tests of the standalone frame-step controller's file protocol.

A small in-process stand-in publishes status files the way the runtime does. It
checks what this tool reads, writes and refuses; it is not evidence about the game.
Outputs are checked by exit status and file contents, not message wording.
"""

import importlib.util
import io
import json
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
import tempfile
import threading
import time
import unittest


spec = importlib.util.spec_from_file_location(
    "frame_step", Path(__file__).resolve().parents[1] / "scripts" / "frame-step.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

MAX_U64 = (1 << 64) - 1


def status(**fields):
    base = {"format": "sk2-frame-step", "version": 1, "policy": "idle-frontier-v1", "sequence": 0,
            "accepted": True, "mode": "paused", "admitted": 0, "completed": 0, "pending": 0,
            "logical_vis": 0, "logical_ticks": 0, "error": ""}
    base.update(fields)
    return base


class FrameStepTool(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.control = self.root / "control.json"
        self.status = self.root / "status.json"

    def run_tool(self, *arguments):
        prefix = ["--control", str(self.control), "--status", str(self.status)]
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = tool.main(prefix + list(arguments))
        return code, out.getvalue()

    def publish(self, **fields):
        self.status.write_text(json.dumps(status(**fields)) + "\n")

    def command(self):
        return json.loads(self.control.read_text())

    def run_runtime(self, script):
        """Run script() once the tool has replaced the control file's current content."""
        before = self.control.read_bytes() if self.control.exists() else None

        def target():
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                if self.control.exists() and self.control.read_bytes() != before:
                    break
                time.sleep(0.005)
            script()
        thread = threading.Thread(target=target)
        thread.start()
        self.addCleanup(thread.join)

    def test_first_command_creates_control_file_with_sequence_after_status(self):
        self.publish(sequence=0)
        self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 0)
        self.assertEqual(self.command(), {"sequence": 1, "command": "pause"})
        self.publish(sequence=7)
        self.assertEqual(self.run_tool("--wait", "none", "continue")[0], 0)
        self.assertEqual(self.command(), {"sequence": 8, "command": "continue"})

    def test_foreign_or_invalid_control_file_is_untouched(self):
        self.publish()
        for content in ("", "  \n", "not json", "[]", "{}", '{"sequence":0}', '{"sequence":true}',
                        '{"sequence":-1}', '{"sequence":1.0}', '{"sequence":"1"}'):
            with self.subTest(content=content):
                self.control.write_text(content)
                self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 2)
                self.assertEqual(self.control.read_text(), content)
        self.control.write_bytes(b"\xff\xfe\x00")
        self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 2)
        self.assertEqual(self.control.read_bytes(), b"\xff\xfe\x00")
        self.assertEqual([p.name for p in self.root.iterdir() if p.name.endswith(".tool")], [])

    def test_unconsumed_command_is_never_overwritten(self):
        pending = json.dumps({"sequence": 4, "command": "step", "count": 2})
        self.publish(sequence=3)
        self.control.write_text(pending)
        self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 2)
        self.assertEqual(self.control.read_text(), pending)
        self.status.unlink()  # runtime has published nothing yet
        self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 2)
        self.assertEqual(self.control.read_text(), pending)
        self.publish(sequence=4)
        self.assertEqual(self.run_tool("--wait", "none", "continue")[0], 0)
        self.assertEqual(self.command(), {"sequence": 5, "command": "continue"})

    def test_sequence_space_cannot_overflow(self):
        self.publish(sequence=MAX_U64)
        self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 2)
        self.assertFalse(self.control.exists())
        self.publish(sequence=MAX_U64 - 1)
        self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 0)
        self.assertEqual(self.command()["sequence"], MAX_U64)

    def test_malformed_status_is_refused_without_writing(self):
        good = status()
        bad = [{**good, "format": "other"}, {**good, "version": 2}, {**good, "policy": "other"},
               {**good, "mode": "error"}, {**good, "mode": 1}, {**good, "accepted": 1},
               {**good, "error": None}, {**good, "completed": -1}, {**good, "completed": True},
               {**good, "pending": "0"}, {**good, "logical_ticks": MAX_U64 + 1}, [],
               {k: v for k, v in good.items() if k != "completed"}]
        for value in bad:
            with self.subTest(value=value):
                self.status.write_text(json.dumps(value))
                for arguments in (("status",), ("step", "1"), ("--wait", "none", "pause")):
                    self.assertEqual(self.run_tool(*arguments)[0], 2)
                self.assertFalse(self.control.exists())
        self.status.write_bytes(b"\xff\xfe")
        self.assertEqual(self.run_tool("status")[0], 2)

    def test_extra_status_fields_and_nonpaused_counters_are_accepted(self):
        self.publish(extra="allowed", mode="stepping", admitted=1, completed=9, pending=5)
        code, out = self.run_tool("status")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["completed"], 9)

    def test_status_before_publication_is_not_an_error_state(self):
        self.assertEqual(self.run_tool("status")[0], 1)

    def test_step_argument_limits_and_paused_requirement(self):
        for count in ("0", "1000001", "x", "-1"):
            with self.subTest(count=count), redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit):
                    self.run_tool("step", count)
        for mode in ("booting", "running", "stepping", "stopped"):
            self.publish(mode=mode)
            self.assertEqual(self.run_tool("step", "1")[0], 1)
            self.assertFalse(self.control.exists())
        self.publish(sequence=0)
        self.assertEqual(self.run_tool("--wait", "none", "step", "1000000")[0], 0)
        self.assertEqual(self.command(), {"sequence": 1, "command": "step", "count": 1000000})

    def test_unacknowledged_command_times_out_and_is_not_resent(self):
        self.publish(sequence=0)
        self.assertEqual(self.run_tool("--timeout", "0.1", "pause")[0], 1)
        self.assertEqual(self.command(), {"sequence": 1, "command": "pause"})
        # A second command is refused while the first is unconsumed.
        self.assertEqual(self.run_tool("--timeout", "0.1", "continue")[0], 2)
        self.assertEqual(self.command(), {"sequence": 1, "command": "pause"})

    def test_step_succeeds_only_at_the_paused_frontier_with_exact_count(self):
        self.publish(sequence=5, completed=10)

        def runtime():
            # Acknowledge, then show transient states that reach the count but are not paused.
            self.publish(sequence=6, mode="stepping", admitted=13, completed=10, pending=3)
            time.sleep(0.1)
            self.publish(sequence=6, mode="stepping", admitted=13, completed=13, pending=0)
            time.sleep(0.1)
            self.publish(sequence=6, mode="paused", admitted=13, completed=12, pending=1)
            time.sleep(0.1)
            self.publish(sequence=6, mode="paused", admitted=13, completed=13, pending=0)

        self.run_runtime(runtime)
        code, out = self.run_tool("--timeout", "5", "step", "3")
        self.assertEqual(code, 0)
        self.assertEqual(self.command(), {"sequence": 6, "command": "step", "count": 3})
        final = json.loads(out)
        self.assertEqual((final["mode"], final["completed"], final["pending"]), ("paused", 13, 0))

    def test_overshoot_is_an_error_not_success_or_a_long_wait(self):
        for mode, pending in (("paused", 0), ("stepping", 2)):
            with self.subTest(mode=mode):
                self.control.unlink(missing_ok=True)
                self.publish(sequence=0, completed=10)
                self.run_runtime(lambda: self.publish(sequence=1, mode=mode, admitted=14, completed=14,
                                                      pending=pending))
                self.assertEqual(self.run_tool("--timeout", "30", "step", "3")[0], 2)

    def test_control_write_failure_is_an_exit_status_and_leaves_no_temporary(self):
        self.publish(sequence=0)
        self.control = self.root / "missing-directory" / "control.json"
        self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 2)
        self.assertFalse(self.control.parent.exists())
        (self.root / "locked").mkdir()
        self.control = self.root / "locked" / "control.json"
        self.control.mkdir()  # unreadable as a command file
        self.assertEqual(self.run_tool("--wait", "none", "pause")[0], 2)
        self.assertEqual([p.name for p in (self.root / "locked").iterdir()], ["control.json"])

    def test_ack_wait_returns_before_the_frontier(self):
        self.publish(sequence=0, completed=2)
        self.run_runtime(lambda: self.publish(sequence=1, mode="stepping", completed=2, pending=1))
        code, out = self.run_tool("--timeout", "5", "--wait", "ack", "step", "1")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["mode"], "stepping")

    def test_rejected_command_is_reported_by_exit_status(self):
        self.publish(sequence=0)
        self.run_runtime(lambda: self.publish(sequence=1, accepted=False, error="refused"))
        self.assertEqual(self.run_tool("--timeout", "5", "pause")[0], 2)

    def test_acknowledgement_requires_the_commands_own_sequence(self):
        self.publish(sequence=4, accepted=False, error="older rejection")
        self.run_runtime(lambda: self.publish(sequence=5, mode="paused"))
        self.assertEqual(self.run_tool("--timeout", "5", "pause")[0], 0)

    def test_pause_and_continue_goals(self):
        self.publish(sequence=0, mode="running")
        self.run_runtime(lambda: self.publish(sequence=1, mode="running"))
        self.assertEqual(self.run_tool("--timeout", "0.2", "pause")[0], 1)  # acknowledged, never paused
        self.publish(sequence=1, mode="running")
        self.run_runtime(lambda: self.publish(sequence=2, mode="stepping"))
        self.assertEqual(self.run_tool("--timeout", "5", "continue")[0], 0)

    def test_already_stopped_game_gets_no_command(self):
        self.publish(sequence=0, mode="stopped")
        for arguments in (("pause",), ("--wait", "none", "continue"), ("step", "1")):
            self.assertEqual(self.run_tool("--timeout", "30", *arguments)[0], 1)
        self.assertFalse(self.control.exists())

    def test_already_failed_game_is_a_runtime_failure_but_status_still_reads(self):
        self.publish(sequence=0, mode="stopped", error="fatal")
        for arguments in (("pause",), ("--wait", "none", "continue"), ("step", "1")):
            self.assertEqual(self.run_tool(*arguments)[0], 2)
        self.assertFalse(self.control.exists())
        code, out = self.run_tool("status")
        self.assertEqual((code, json.loads(out)["error"]), (0, "fatal"))

    def test_stop_after_acknowledgement_is_never_success(self):
        # The runtime acknowledges our sequence and is stopped in the same published record.
        for wait in ("ack", "done"):
            for error, expected in (("", 1), ("fatal", 2)):
                with self.subTest(wait=wait, error=error):
                    self.control.unlink(missing_ok=True)
                    self.publish(sequence=0, mode="paused")
                    self.run_runtime(lambda: self.publish(sequence=1, mode="stopped", error=error,
                                                          accepted=not error))
                    started = time.monotonic()
                    code = self.run_tool("--timeout", "30", "--wait", wait, "pause")[0]
                    self.assertEqual(code, expected)
                    self.assertLess(time.monotonic() - started, 10)

    def test_stop_after_ack_before_goal_ends_the_goal_wait(self):
        self.publish(sequence=0, mode="running")
        self.run_runtime(lambda: (self.publish(sequence=1, mode="running"),
                                  self.publish(sequence=1, mode="stopped", error="fatal")))
        self.assertEqual(self.run_tool("--timeout", "30", "pause")[0], 2)

    def test_status_and_control_must_differ(self):
        self.status.write_text(json.dumps(status()))
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = tool.main(["--control", str(self.status), "--status", str(self.status), "status"])
        self.assertEqual(code, 2)

    # checkpoint / restore (stand-in status only; nothing here is evidence about the game)

    def publish_checkpoint(self, checkpoint=None, **fields):
        base = {"present": True, "completed": 5, "logical_vis": 5, "rdram_hash": "00ff", "saves": 0,
                "restores": 0, "last": "none", "last_sequence": 0, "error": ""}
        base.update(checkpoint or {})
        self.publish(checkpoint=base, **fields)

    def test_checkpoint_and_restore_commands_are_sent_with_the_next_sequence(self):
        self.publish_checkpoint(sequence=2, completed=5)
        self.assertEqual(self.run_tool("--wait", "none", "checkpoint")[0], 0)
        self.assertEqual(self.command(), {"sequence": 3, "command": "checkpoint"})
        self.publish_checkpoint(sequence=3)
        self.assertEqual(self.run_tool("--wait", "none", "restore")[0], 0)
        self.assertEqual(self.command(), {"sequence": 4, "command": "restore"})
        self.publish_checkpoint(sequence=4)
        self.assertEqual(self.run_tool("--wait", "none", "restore", "--verify-only")[0], 0)
        self.assertEqual(self.command(), {"sequence": 5, "command": "restore", "verify_only": True})

    def test_checkpoint_and_restore_require_a_paused_frontier(self):
        for arguments in (("checkpoint",), ("restore",), ("restore", "--verify-only")):
            for mode in ("booting", "running", "stepping", "stopped"):
                with self.subTest(arguments=arguments, mode=mode):
                    self.publish_checkpoint(mode=mode)
                    self.assertEqual(self.run_tool(*arguments)[0], 1)
                    self.assertFalse(self.control.exists())
        self.assertEqual(self.run_tool("checkpoint")[0], 1)  # no status at all
        self.status.unlink()
        self.assertEqual(self.run_tool("restore")[0], 1)
        self.assertFalse(self.control.exists())

    def test_checkpoint_goal_is_saves_increase_with_last_saved_while_paused(self):
        self.publish_checkpoint(sequence=0, checkpoint={"saves": 2, "last": "saved", "last_sequence": 0})

        def runtime():
            self.publish_checkpoint(sequence=1, mode="stepping", checkpoint={"saves": 2, "last": "saved"})
            time.sleep(0.1)
            self.publish_checkpoint(sequence=1, mode="paused", checkpoint={"saves": 2, "last": "saved"})  # old
            time.sleep(0.1)
            self.publish_checkpoint(sequence=1, mode="paused", checkpoint={"saves": 3, "last": "none"})
            time.sleep(0.1)
            self.publish_checkpoint(sequence=1, mode="paused",
                                    checkpoint={"saves": 3, "last": "saved", "last_sequence": 1})

        self.run_runtime(runtime)
        code, out = self.run_tool("--timeout", "5", "checkpoint")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["checkpoint"]["saves"], 3)
        # Acknowledged but never saved: the goal times out (exit 1), nothing is resent.
        self.control.unlink()
        self.publish_checkpoint(sequence=0)
        self.run_runtime(lambda: self.publish_checkpoint(sequence=1))
        self.assertEqual(self.run_tool("--timeout", "0.3", "checkpoint")[0], 1)
        self.assertEqual(self.command(), {"sequence": 1, "command": "checkpoint"})

    def test_restore_goal_needs_restores_increase_and_completed_equal_to_the_checkpoint(self):
        self.publish_checkpoint(sequence=0, completed=9, checkpoint={"completed": 5, "restores": 1})

        def runtime():
            self.publish_checkpoint(sequence=1, completed=9, checkpoint={"completed": 5, "restores": 1})
            time.sleep(0.1)
            self.publish_checkpoint(sequence=1, completed=9, checkpoint={"completed": 5, "restores": 2})  # not rewound
            time.sleep(0.1)
            self.publish_checkpoint(sequence=1, mode="stepping", completed=5,
                                    checkpoint={"completed": 5, "restores": 2})
            time.sleep(0.1)
            self.publish_checkpoint(sequence=1, completed=5,
                                    checkpoint={"completed": 5, "restores": 2, "last": "restored",
                                                "last_sequence": 1})

        self.run_runtime(runtime)
        code, out = self.run_tool("--timeout", "5", "restore")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["completed"], 5)

    def test_verify_only_goal_requires_this_commands_verified_result(self):
        stale = {"last": "verified", "last_sequence": 3}
        self.publish_checkpoint(sequence=3, checkpoint=stale)
        self.run_runtime(lambda: self.publish_checkpoint(sequence=4, checkpoint=stale))
        self.assertEqual(self.run_tool("--timeout", "0.3", "restore", "--verify-only")[0], 1)
        self.control.unlink()
        self.publish_checkpoint(sequence=3, checkpoint=stale)
        self.run_runtime(lambda: self.publish_checkpoint(
            sequence=4, checkpoint={"last": "verified", "last_sequence": 4}))
        self.assertEqual(self.run_tool("--timeout", "5", "restore", "--verify-only")[0], 0)

    def test_refused_or_failed_is_exit_two_with_the_error_on_stderr(self):
        for result, text in (("refused", "checkpoint refused: thread 3 parked at non-whitelisted site 80070000"),
                             ("failed", "restore failed: thread 4 did not re-park")):
            for arguments in (("checkpoint",), ("restore",), ("restore", "--verify-only")):
                with self.subTest(result=result, arguments=arguments):
                    self.control.unlink(missing_ok=True)
                    self.publish_checkpoint(sequence=0)
                    self.run_runtime(lambda: self.publish_checkpoint(
                        sequence=1, checkpoint={"last": result, "last_sequence": 1, "error": text}))
                    err = io.StringIO()
                    started = time.monotonic()
                    with redirect_stderr(err), redirect_stdout(io.StringIO()):
                        code = tool.main(["--control", str(self.control), "--status", str(self.status),
                                          "--timeout", "30", *arguments])
                    self.assertEqual(code, 2)
                    self.assertIn(text, err.getvalue())
                    self.assertLess(time.monotonic() - started, 10)  # not a timeout

    def test_a_stale_refusal_is_not_this_commands_result(self):
        self.publish_checkpoint(sequence=3, checkpoint={"last": "refused", "last_sequence": 3, "error": "old"})
        self.run_runtime(lambda: self.publish_checkpoint(
            sequence=4, checkpoint={"saves": 1, "last": "saved", "last_sequence": 4}))
        self.assertEqual(self.run_tool("--timeout", "5", "checkpoint")[0], 0)

    def test_ack_wait_does_not_judge_the_result_and_rejection_is_exit_two(self):
        self.publish_checkpoint(sequence=0)
        self.run_runtime(lambda: self.publish_checkpoint(
            sequence=1, checkpoint={"last": "refused", "last_sequence": 1, "error": "refused"}))
        self.assertEqual(self.run_tool("--timeout", "5", "--wait", "ack", "checkpoint")[0], 0)
        self.control.unlink()
        self.publish_checkpoint(sequence=1)
        self.run_runtime(lambda: self.publish_checkpoint(
            sequence=2, accepted=False, error="checkpoint requires paused mode"))
        self.assertEqual(self.run_tool("--timeout", "5", "checkpoint")[0], 2)

    def test_stopped_game_after_a_command_is_never_success(self):
        for error, expected in (("", 1), ("restore failed: boom", 2)):
            with self.subTest(error=error):
                self.control.unlink(missing_ok=True)
                self.publish_checkpoint(sequence=0)
                self.run_runtime(lambda: self.publish_checkpoint(
                    sequence=1, mode="stopped", error=error, accepted=not error,
                    checkpoint={"restores": 1, "completed": 0}))
                self.assertEqual(self.run_tool("--timeout", "30", "restore")[0], expected)

    def test_status_without_a_checkpoint_object_is_an_old_runtime(self):
        self.publish(sequence=0)  # no "checkpoint" key at all
        self.assertEqual(self.run_tool("status")[0], 0)
        code, out = self.run_tool("status")
        self.assertNotIn("checkpoint", json.loads(out))  # printed as published, nothing invented
        self.run_runtime(lambda: self.publish(sequence=1))
        self.assertEqual(self.run_tool("--timeout", "0.3", "checkpoint")[0], 1)  # acknowledged, never saved
        self.assertEqual(self.command(), {"sequence": 1, "command": "checkpoint"})

    def test_extra_checkpoint_fields_are_tolerated_and_malformed_ones_refused(self):
        self.publish_checkpoint(checkpoint={"future": [1, 2]}, future_top=True)
        self.assertEqual(self.run_tool("status")[0], 0)
        good = {"present": True, "completed": 1, "logical_vis": 1, "rdram_hash": "ab", "saves": 0,
                "restores": 0, "last": "none", "last_sequence": 0, "error": ""}
        bad = [None, [], "x", {**good, "saves": -1}, {**good, "restores": True}, {**good, "completed": "1"},
               {**good, "last_sequence": 1 << 64}, {**good, "present": 1}, {**good, "last": "weird"},
               {**good, "last": 1}, {**good, "error": None}, {**good, "rdram_hash": 5}]
        for value in bad:
            with self.subTest(value=value):
                self.publish(checkpoint=value)
                for arguments in (("status",), ("checkpoint",), ("restore",), ("--wait", "none", "pause")):
                    self.assertEqual(self.run_tool(*arguments)[0], 2)
                self.assertFalse(self.control.exists())

    # ---- speculative input override ---------------------------------------------------------------------------
    def neutral_range(self, first, count):
        pad = {"buttons": 0, "x": 0, "y": 0}
        return {"first": first, "count": count, "pads": [pad] * 4}

    def test_override_commands_are_sent_with_exact_payloads(self):
        self.publish(sequence=4)
        self.assertEqual(self.run_tool("--wait", "none", "override", "2462", "10", "--neutral")[0], 0)
        self.assertEqual(self.command(), {"sequence": 5, "command": "input_override", "first": 2462, "count": 10,
                                          "neutral": True})
        self.publish(sequence=5)
        code, _ = self.run_tool("--wait", "none", "override", "7", "3", "--pad", "0", "0x8000", "-82", "5",
                                "--pad", "2", "1", "127", "-128")
        self.assertEqual(code, 0)
        self.assertEqual(self.command(), {"sequence": 6, "command": "input_override", "first": 7, "count": 3, "pads": [
            {"buttons": 32768, "x": -82, "y": 5}, None, {"buttons": 1, "x": 127, "y": -128}, None]})
        self.publish(sequence=6)
        self.assertEqual(self.run_tool("--wait", "none", "override-clear")[0], 0)
        self.assertEqual(self.command(), {"sequence": 7, "command": "input_clear"})

    def test_override_arguments_are_validated_before_anything_is_sent(self):
        self.publish(sequence=0)
        bad = (("override", "5", "0", "--neutral"), ("override", "5", "2"), ("override", "5", "2", "--neutral", "--pad", "0", "0", "0", "0"),
               ("override", "5", "2", "--pad", "4", "0", "0", "0"), ("override", "5", "2", "--pad", "0", "65536", "0", "0"),
               ("override", "5", "2", "--pad", "0", "0", "128", "0"), ("override", "5", "2", "--pad", "0", "0", "0", "-129"),
               ("override", "5", "2", "--pad", "1", "0", "0", "0", "--pad", "1", "1", "1", "1"),
               ("override", "5", "2", "--pad", "0", "x", "0", "0"))
        for arguments in bad:
            with self.subTest(arguments=arguments):
                self.assertEqual(self.run_tool("--wait", "none", *arguments)[0], 2)
                self.assertFalse(self.control.exists())
        with redirect_stderr(io.StringIO()):
            for arguments in (("override", "-1", "2", "--neutral"), ("override", "5", "x", "--neutral")):
                with self.assertRaises(SystemExit):
                    self.run_tool(*arguments)
        self.assertFalse(self.control.exists())

    def test_override_commands_require_a_paused_frontier(self):
        for arguments in (("override", "5", "2", "--neutral"), ("override-clear",)):
            for mode in ("booting", "running", "stepping", "stopped"):
                with self.subTest(arguments=arguments, mode=mode):
                    self.publish(mode=mode)
                    self.assertEqual(self.run_tool(*arguments)[0], 1)
                    self.assertFalse(self.control.exists())

    def test_override_goal_is_the_range_in_the_status_and_clear_goal_is_an_empty_list(self):
        self.publish(sequence=0, input_override={"enabled": True, "ranges": [], "applied_frames": 0})

        def runtime():
            self.publish(sequence=1, input_override={"enabled": True, "ranges": [self.neutral_range(5, 2)],
                                                      "applied_frames": 0})
        self.run_runtime(runtime)
        self.assertEqual(self.run_tool("--timeout", "2", "override", "5", "2", "--neutral")[0], 0)
        # Acknowledged but the range never shows up: the goal is not reached (exit 1, never success).
        self.publish(sequence=1, input_override={"enabled": True, "ranges": [self.neutral_range(5, 2)], "applied_frames": 0})
        self.run_runtime(lambda: self.publish(sequence=2, input_override={"enabled": True, "ranges": [], "applied_frames": 0}))
        self.assertEqual(self.run_tool("--timeout", "0.3", "override", "9", "1", "--neutral")[0], 1)
        self.publish(sequence=2, input_override={"enabled": True, "ranges": [self.neutral_range(5, 2)], "applied_frames": 3})
        self.run_runtime(lambda: self.publish(sequence=3, input_override={"enabled": True, "ranges": [], "applied_frames": 3}))
        self.assertEqual(self.run_tool("--timeout", "2", "override-clear")[0], 0)

    def test_rejected_override_is_exit_two_with_the_runtimes_text(self):
        self.publish(sequence=0)
        self.run_runtime(lambda: self.publish(
            sequence=1, accepted=False, error="input_override frame range lies in applied history (first < cursor)"))
        code, _ = self.run_tool("--timeout", "2", "override", "1", "1", "--neutral")
        self.assertEqual(code, 2)

    def test_status_without_an_override_object_is_an_old_runtime_and_malformed_ones_are_refused(self):
        self.publish(sequence=0)  # no input_override key
        self.assertEqual(self.run_tool("status")[0], 0)
        self.publish(input_override={"future": 1, "enabled": False, "ranges": [], "applied_frames": 0})
        self.assertEqual(self.run_tool("status")[0], 0)
        pad = {"buttons": 1, "x": 2, "y": 3}
        good = {"first": 1, "count": 2, "pads": [None, pad, None, None]}
        bad = [None, [], "x", {"enabled": 1}, {"applied_frames": -1}, {"ranges": {}}, {"ranges": [None]},
               {"ranges": [{**good, "first": -1}]}, {"ranges": [{**good, "pads": [None]}]},
               {"ranges": [{**good, "pads": [pad, pad, pad, {"buttons": 65536, "x": 0, "y": 0}]}]},
               {"ranges": [{**good, "pads": [pad, pad, pad, {"buttons": 0, "x": 128, "y": 0}]}]},
               {"ranges": [{**good, "pads": [pad, pad, pad, {"buttons": 0, "x": 0}]}]}]
        for value in bad:
            with self.subTest(value=value):
                self.publish(input_override=value)
                for arguments in (("status",), ("override-clear",), ("--wait", "none", "pause")):
                    self.assertEqual(self.run_tool(*arguments)[0], 2)
                self.assertFalse(self.control.exists())
        self.publish(input_override={"enabled": True, "ranges": [good], "applied_frames": 9})
        self.assertEqual(self.run_tool("status")[0], 0)

    HIDDEN = {"frames": 0, "display_lists_skipped": 0, "display_lists_rendered_anyway": 0, "screen_updates_skipped": 0,
              "audio_buffers_muted": 0, "pending": 0}

    def test_step_hidden_is_sent_only_when_asked_and_the_goal_is_the_plain_step_goal(self):
        self.publish(sequence=4, completed=10, hidden=self.HIDDEN)
        self.assertEqual(self.run_tool("--wait", "none", "step", "3")[0], 0)
        self.assertEqual(self.command(), {"sequence": 5, "command": "step", "count": 3})  # default payload unchanged
        self.publish(sequence=5, completed=10, hidden=self.HIDDEN)
        self.assertEqual(self.run_tool("--wait", "none", "step", "3", "--hidden", "0")[0], 0)
        self.assertEqual(self.command(), {"sequence": 6, "command": "step", "count": 3})
        self.publish(sequence=6, completed=10, hidden=self.HIDDEN)
        self.assertEqual(self.run_tool("--wait", "none", "step", "3", "--hidden", "2")[0], 0)
        self.assertEqual(self.command(), {"sequence": 7, "command": "step", "count": 3, "hidden": 2})
        self.publish(sequence=7, completed=10, hidden=self.HIDDEN)
        self.assertEqual(self.run_tool("--wait", "none", "step", "3", "--hidden", "3")[0], 0)  # all hidden
        self.assertEqual(self.command(), {"sequence": 8, "command": "step", "count": 3, "hidden": 3})

        def runtime():
            self.publish(sequence=9, mode="paused", completed=13, hidden={**self.HIDDEN, "frames": 2})

        self.publish(sequence=8, completed=10, hidden=self.HIDDEN)
        self.run_runtime(runtime)
        code, out = self.run_tool("--timeout", "5", "step", "3", "--hidden", "2")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["hidden"]["frames"], 2)

    def test_step_hidden_is_validated_before_anything_is_sent(self):
        self.publish(sequence=0, hidden=self.HIDDEN)
        for arguments in (("step", "2", "--hidden", "3"), ("step", "1", "--hidden", "2")):
            with self.subTest(arguments=arguments):
                self.assertEqual(self.run_tool("--wait", "none", *arguments)[0], 2)
                self.assertFalse(self.control.exists())
        with redirect_stderr(io.StringIO()):
            for arguments in (("step", "2", "--hidden", "-1"), ("step", "2", "--hidden", "x")):
                with self.assertRaises(SystemExit):
                    self.run_tool(*arguments)
        self.assertFalse(self.control.exists())
        for mode in ("booting", "running", "stepping", "stopped"):  # like step: only from a paused frontier
            self.publish(mode=mode, hidden=self.HIDDEN)
            self.assertEqual(self.run_tool("step", "2", "--hidden", "1")[0], 1)
            self.assertFalse(self.control.exists())

    def test_a_runtime_without_a_hidden_object_cannot_hide_frames(self):
        self.publish(sequence=0)  # an older runtime: no `hidden` object
        self.assertEqual(self.run_tool("--wait", "none", "step", "2", "--hidden", "1")[0], 1)
        self.assertFalse(self.control.exists())
        self.assertEqual(self.run_tool("--wait", "none", "step", "2")[0], 0)  # a plain step still works
        self.assertEqual(self.command(), {"sequence": 1, "command": "step", "count": 2})

    def test_hidden_and_renderer_status_objects_are_tolerated_and_checked(self):
        renderer = {"render_to_ram": "disabled", "guest_write_calls": 0, "guest_write_bytes": 0}
        self.publish(sequence=0, hidden={**self.HIDDEN, "future": 1}, renderer={**renderer, "future": 1})
        self.assertEqual(self.run_tool("status")[0], 0)
        bad_hidden = [None, [], "x", {"frames": -1}, {"pending": "1"}, {"audio_buffers_muted": 1.5}]
        bad_renderer = [None, [], {"render_to_ram": "yes"}, {"guest_write_calls": -1}, {"guest_write_bytes": None}]
        for key, values in (("hidden", bad_hidden), ("renderer", bad_renderer)):
            for value in values:
                with self.subTest(key=key, value=value):
                    self.publish(**{key: value})
                    self.assertEqual(self.run_tool("status")[0], 2)

    SESSION = {"enabled": True, "state": "running", "source": "tape", "delay": [0, 3, 1, 8], "window": 8, "period_us": 33333,
               "tick": 12, "head": 12, "committed_through": 4, "committed_records": 5, "in_flight_predicted": 7,
               "rollbacks": 3, "pad_mispredictions": [0, 2, 1, 0], "depth_histogram": [0, 1, 1, 0, 1, 0, 0, 0, 0],
               "resim_frames": 7, "hidden_frames": 7, "visible_frames": 12, "checkpoints": 19, "checkpoint_refusals": 0,
               "restores": 3, "restore_refusals": 0, "deep_rollbacks": 0, "stalled_ticks": 0, "catchup_steps": 0,
               "deadline_misses": 0, "deadline_resets": 0, "ring_regrows": 0, "ring_invalidations": 4, "ring_gaps": 0,
               "unsafe_steps": 0, "uncorrectable": False, "committed_ok": True, "last_refusal": "", "error": "",
               "work_ms": {"median": 9.5, "p95": 16.0, "max": 21.25, "last": 9}}

    def test_session_status_object_is_tolerated_and_checked(self):
        self.publish(sequence=0, session={**self.SESSION, "future": [1, 2]})
        code, out = self.run_tool("status")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["session"]["delay"], [0, 3, 1, 8])
        for state in ("off", "boot", "connecting", "starting", "running", "paused", "done", "halted", "stopped"):
            self.publish(session={**self.SESSION, "state": state})
            self.assertEqual(self.run_tool("status")[0], 0)
        self.publish(sequence=0)  # an older runtime, or one with no session: no object at all
        self.assertEqual(self.run_tool("status")[0], 0)
        bad = [None, [], "x", {"state": "dead"}, {"state": 1}, {"tick": -1}, {"rollbacks": "1"}, {"head": 1.5},
               {"enabled": 1}, {"committed_ok": "yes"}, {"uncorrectable": None}, {"error": 1}, {"source": None},
               {"delay": 3}, {"delay": [0, 1, 2]}, {"delay": [0, 1, 2, 9]}, {"delay": [0, 1, 2, -1]},
               {"pad_mispredictions": [0, 1, 2, "x"]}, {"pad_mispredictions": []}, {"depth_histogram": [1, -1]},
               {"depth_histogram": 4}, {"work_ms": []}, {"work_ms": {"median": -1}}, {"work_ms": {"p95": "1"}}]
        for value in bad:
            with self.subTest(value=value):
                self.publish(session=value)
                self.assertEqual(self.run_tool("status")[0], 2)

    LIVE_PORTS = [{"role": "local", "delay": 0, "attached": True, "detached_ticks": 0, "device": "keyboard"},
                  {"role": "remote", "delay": 2, "attached": False, "detached_ticks": 37, "device": "controller Wireless Controller (unplugged)"},
                  {"role": "cpu", "delay": 0, "attached": True, "detached_ticks": 0, "device": ""},
                  {"role": "cpu", "delay": 0, "attached": True, "detached_ticks": 0}]

    def test_live_session_status_fields_are_tolerated_and_checked(self):
        live = {**self.SESSION, "source": "live", "players": 2, "assign": "modal", "assign_wait": "1 of 2 players assigned", "log_ticks": 12,
                "ports": self.LIVE_PORTS}
        self.publish(sequence=0, session={**live, "state": "assigning", "future": 1})
        code, out = self.run_tool("status")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["session"]["ports"][1]["detached_ticks"], 37)
        bad = [{"players": -1}, {"players": "2"}, {"log_ticks": 1.5}, {"assign": 1}, {"assign_wait": None}, {"ports": []}, {"ports": "x"},
               {"ports": self.LIVE_PORTS[:3]}, {"ports": [None] + self.LIVE_PORTS[1:]},
               {"ports": [{**self.LIVE_PORTS[0], "role": "spectator"}] + self.LIVE_PORTS[1:]},
               {"ports": [{**self.LIVE_PORTS[0], "delay": 9}] + self.LIVE_PORTS[1:]},
               {"ports": [{**self.LIVE_PORTS[0], "attached": 1}] + self.LIVE_PORTS[1:]},
               {"ports": [{**self.LIVE_PORTS[0], "detached_ticks": -1}] + self.LIVE_PORTS[1:]},
               {"ports": [{**self.LIVE_PORTS[0], "device": 5}] + self.LIVE_PORTS[1:]},
               {"ports": [{k: v for k, v in self.LIVE_PORTS[0].items() if k != "role"}] + self.LIVE_PORTS[1:]}]
        for change in bad:
            with self.subTest(change=change):
                self.publish(session={**live, **change})
                self.assertEqual(self.run_tool("status")[0], 2)

    NET_PEER = {"endpoint": 1, "linked": True, "ready": True, "started": True, "silent": False, "gone": False, "rtt_us": 81234,
                "rtt_min_us": 80010, "local_advantage": 3, "remote_advantage": -1, "lag_last": 2, "lag_max": 5, "datagrams_sent": 900,
                "datagrams_received": 880, "bytes_sent": 40000, "bytes_received": 39000, "send_failures": 0, "frames_new": 870,
                "frames_duplicate": 1700, "frames_out_of_window": 0, "repair_blocks": 2, "repair_frames": 40, "hashes_compared": 29,
                "hash_verified": True, "hash_verified_frame": 840}
    NET = {"transport": "running", "bind": "192.168.1.20:7777", "self": 0, "endpoints": 2, "port_owner": [0, 1, -1, -1], "input_delay": 1,
           "hash_every": 30, "start_late_us": 0, "lead": -0.25, "stretched_ticks": 4, "stretch_total_us": 4100, "held_ticks": 0,
           "hashes_taken": 31, "hashes_submitted": 29, "hashes_skipped": 0, "hash_submitted_frame": 840,
           "hash_ms": {"n": 31, "total": 80.5, "max": 3.1}, "malformed": 0, "foreign": 0, "peers": [NET_PEER]}

    def test_net_session_status_fields_are_tolerated_and_checked(self):
        net = {**self.SESSION, "feed": "net", "net": self.NET}
        self.publish(sequence=0, session={**net, "state": "connecting", "future": 1})
        code, out = self.run_tool("status")
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["session"]["net"]["peers"][0]["hash_verified_frame"], 840)
        self.publish(session={**self.SESSION, "feed": "loopback"})
        self.assertEqual(self.run_tool("status")[0], 0)
        self.publish(session={**net, "net": {**self.NET, "peers": [], "transport": "", "future": {"x": 1}}})  # before the endpoint exists
        self.assertEqual(self.run_tool("status")[0], 0)
        peer = lambda **change: {"net": {**self.NET, "peers": [{**self.NET_PEER, **change}]}}
        bad = [{"feed": "cable"}, {"feed": 1}, {"net": None}, {"net": []}, {"net": {**self.NET, "transport": "open"}},
               {"net": {**self.NET, "self": -1}}, {"net": {**self.NET, "held_ticks": "0"}}, {"net": {**self.NET, "lead": "0.5"}},
               {"net": {**self.NET, "port_owner": [0, 1, -1]}}, {"net": {**self.NET, "port_owner": [0, 1, -2, -1]}},
               {"net": {**self.NET, "port_owner": [0, 4, -1, -1]}}, {"net": {**self.NET, "peers": {}}},
               {"net": {**self.NET, "peers": [self.NET_PEER] * 4}}, {"net": {**self.NET, "peers": [None]}},
               peer(linked=1), peer(gone="no"), peer(rtt_us=-1), peer(hash_verified_frame=1.5), peer(local_advantage="3"),
               peer(lag_max=0.5), peer(endpoint="1")]
        for change in bad:
            with self.subTest(change=change):
                self.publish(session={**net, **change})
                self.assertEqual(self.run_tool("status")[0], 2)

    def test_pause_and_continue_work_in_a_session_and_the_runtimes_refusals_are_exit_two(self):
        paused = {**self.SESSION, "state": "paused"}
        self.publish(sequence=0, mode="stepping", session=self.SESSION)

        def reply(accepted, error):
            def script():
                self.publish(sequence=self.command()["sequence"], mode="paused", accepted=accepted, error=error, session=paused)
            return script

        # pause is an ordinary command: its goal is the plain mode goal, whatever the session says.
        self.run_runtime(reply(True, ""))
        self.assertEqual(self.run_tool("pause")[0], 0)
        self.assertEqual(self.command()["command"], "pause")
        # step/checkpoint/restore/override while a session runs: the runtime rejects; the tool reports exit 2.
        for arguments, name in ((("step", "1"), "step"), (("checkpoint",), "checkpoint"), (("restore",), "restore"),
                                (("override", "5", "1", "--neutral"), "input_override"), (("override-clear",), "input_clear")):
            with self.subTest(command=name):
                self.run_runtime(reply(False, f"rollback session active: {name} is not available"))
                code, _ = self.run_tool(*arguments)
                self.assertEqual(code, 2)
                self.assertEqual(self.command()["command"], name)


    def test_quit_is_sent_with_the_next_sequence_and_waits_for_a_clean_stop(self):
        for mode in ("paused", "stepping", "running"):
            with self.subTest(mode=mode):
                self.control.unlink(missing_ok=True)
                self.publish(sequence=3, mode=mode)
                self.run_runtime(lambda: self.publish(sequence=4, mode="stopped"))
                started = time.monotonic()
                self.assertEqual(self.run_tool("--timeout", "30", "quit")[0], 0)
                self.assertEqual(self.command(), {"sequence": 4, "command": "quit"})
                self.assertLess(time.monotonic() - started, 10)

    def test_quit_works_during_a_session_and_reports_a_failed_stop_and_a_timeout(self):
        session = dict(self.SESSION, state="running")
        self.publish(sequence=0, mode="stepping", session=session)
        self.run_runtime(lambda: self.publish(sequence=1, mode="stopped", session=dict(session, state="stopped")))
        self.assertEqual(self.run_tool("--timeout", "30", "quit")[0], 0)
        self.assertEqual(self.command()["command"], "quit")
        # a stop that carries an error is a runtime failure
        self.control.unlink()
        self.publish(sequence=0, mode="paused")
        self.run_runtime(lambda: self.publish(sequence=1, mode="stopped", error="fatal", accepted=False))
        self.assertEqual(self.run_tool("--timeout", "30", "quit")[0], 2)
        # the game never stops: exit 1, and the command is not resent
        self.control.unlink()
        self.publish(sequence=0, mode="paused")
        self.assertEqual(self.run_tool("--timeout", "0.3", "quit")[0], 1)
        self.assertEqual(self.command()["sequence"], 1)
        self.assertEqual(self.run_tool("--timeout", "0.3", "--wait", "none", "quit")[0], 2)  # sequence 1 is still unconsumed

    def test_quit_on_a_stopped_game_sends_nothing_and_wait_none_returns_after_sending(self):
        self.publish(sequence=0, mode="stopped")
        self.assertEqual(self.run_tool("quit")[0], 0)
        self.assertFalse(self.control.exists())
        self.publish(sequence=0, mode="stepping")
        self.assertEqual(self.run_tool("--wait", "none", "quit")[0], 0)
        self.assertEqual(self.command(), {"sequence": 1, "command": "quit"})

    def test_a_status_that_is_missing_or_half_written_is_retried_not_read_as_sequence_zero(self):
        # The control file holds command 5 and the game has consumed it. If the status is unreadable at that moment, reading it as
        # "no status" would see consumed 0 < queued 5 and refuse (or, with a fresh control file, reuse sequence 1).
        self.control.write_text(json.dumps({"sequence": 5, "command": "pause"}))
        for name, gap in (("missing", None), ("partial", '{"format": "sk2-frame-step", "vers')):
            with self.subTest(gap=name):
                self.status.unlink(missing_ok=True)
                if gap is not None:
                    self.status.write_text(gap)
                threading.Timer(0.15, lambda: self.publish(sequence=5, mode="paused")).start()
                started = time.monotonic()
                code, _ = self.run_tool("--wait", "none", "continue")
                self.assertEqual(code, 0)
                self.assertEqual(self.command(), {"sequence": 6, "command": "continue"})
                self.assertGreaterEqual(time.monotonic() - started, 0.1)  # it waited for the status
                self.control.write_text(json.dumps({"sequence": 5, "command": "pause"}))

    def test_a_mode_check_retries_a_status_gap_but_a_status_that_never_comes_still_means_unknown(self):
        self.status.write_text('{"format"')
        threading.Timer(0.15, lambda: self.publish(sequence=0, mode="paused")).start()
        self.assertEqual(self.run_tool("--wait", "none", "checkpoint")[0], 0)  # paused was seen after the gap
        self.assertEqual(self.command()["command"], "checkpoint")
        self.control.unlink()
        self.status.unlink()
        saved = tool.STATUS_RETRY_SECONDS
        tool.STATUS_RETRY_SECONDS = 0.2
        self.addCleanup(setattr, tool, "STATUS_RETRY_SECONDS", saved)
        self.assertEqual(self.run_tool("step", "1")[0], 1)  # nothing ever published: mode unknown, nothing sent
        self.assertFalse(self.control.exists())
        self.assertEqual(self.run_tool("status")[0], 1)

if __name__ == "__main__":
    unittest.main()
