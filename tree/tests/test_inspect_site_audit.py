"""Deterministic tests of the standalone SK2_SITE_AUDIT_LOG inspector.

Fixtures are synthetic: they check what the tool accepts, rejects and counts, not anything about the game.
Outputs are checked through the tool's prefixed record lines and exit status, not its prose.
"""

import copy
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


INSPECTOR = Path(__file__).resolve().parents[1] / "scripts" / "inspect-site-audit.py"
HEADER = {"type": "header", "format": "sk2-site-audit", "version": 1, "policy": "idle-frontier-v1",
          "tick_vram": 0x8009ADE0}

# (guest thread id, OSThread address) as in the source analysis.
IDLE, MAIN, AUDIO_MANAGER, VI, DISPLAY = (1, 0x800A24B0), (2, 0x800A27E0), (3, 0x800A8DA8), (4, 0x800A35D0), \
    (5, 0x800A3C30)
CONTROLLER, PI, AUDIO, SCHED, AUDIO_COMMAND = (6, 0x8009F670), (7, 0x800A1DC0), (9, 0x800A3F60), \
    (10, 0x800A3900), (11, 0x800A2998)


def entry(thread, kind, queue=None, site=None, deep=False, verified=None, r5=0):
    """A thread record with its site_id derived exactly as the runtime writer does."""
    if kind == "running":
        site_id = "running"
    elif site is not None:
        site_id = f"{site:08X}"
    elif queue is not None:
        site_id = f"?{kind}:{queue:08X}"
    else:
        site_id = f"?{kind}"
    if kind in ("recv", "send", "jam") and verified is None:
        verified = True
    if kind == "admission_waiter" and verified is None:
        verified = True
    return {"id": thread[0], "os_thread": thread[1], "kind": kind, "queue": queue,
            "args": [queue, r5, 1] if queue is not None else None, "site": site, "site_id": site_id,
            "deep": deep, "verified": verified}


def recv(thread, queue, site, **fields):
    return entry(thread, "recv", queue, site, **fields)


def idle():
    return entry(IDLE, "running")


def steady(display_site=0x80070A00, display_queue=0x800A4328, main_site=0x8006DB08, main_queue=0x800AB1B0):
    """The ten-thread at-rest set the source analysis predicts, with main at receive site A."""
    return [idle(), recv(MAIN, main_queue, main_site), recv(AUDIO_MANAGER, 0x800AAF58, 0x80071044),
            recv(VI, 0x800A4290, 0x80070474), recv(DISPLAY, display_queue, display_site),
            recv(CONTROLLER, 0x800A1820, 0x800397F4), recv(PI, 0x800A20F0, 0x8003B6E8),
            recv(AUDIO, 0x800A42F0, 0x80070938), recv(SCHED, 0x800A42B8, 0x800706E0),
            recv(AUDIO_COMMAND, 0x800A2CD0, 0x80057648)]


def boot():
    """The first frontier: eight threads, main parked in its admission wait (site B)."""
    threads = [thread for thread in steady() if thread["id"] not in (AUDIO_MANAGER[0], AUDIO_COMMAND[0])]
    threads[1] = entry(MAIN, "admission_waiter", site=0x8006DBB0)
    return threads


def settle(seq, completed, vis, threads, tick=None, **fields):
    record = {"type": "settle", "seq": seq, "admitted": completed, "completed": completed, "logical_vis": vis,
              "logical_ticks": vis * 781250, "main_tick": completed if tick is None else tick,
              "run_queue_empty": True, "ingress_empty": True, "polling_zero": True, "tasks_pending_zero": True,
              "threads": threads}
    record.update(fields)
    return record


def frontiers():
    return [settle(0, 0, 1, boot()),
            settle(1, 1, 3, steady()),
            settle(2, 2, 4, steady(0x80070A40, 0x800A4438)),
            settle(3, 3, 6, steady(0x80070B18, 0x800A4438)),
            settle(4, 4, 7, steady())]


def make(records=None, error="", settles=None):
    body = frontiers() if records is None else records
    return [copy.deepcopy(HEADER), *copy.deepcopy(body),
            {"type": "end", "settles": len(body) + 1 if settles is None and body else (settles or 0),
             "records": len(body), "error": error}]


def dump(lines):
    return "".join(json.dumps(line, separators=(",", ":")) + "\n" for line in lines)


def histogram(stdout):
    """thread id -> site id -> (frontiers, kind), from the tool's thread/site rows."""
    result, thread = {}, None
    for line in stdout.splitlines():
        match = re.match(r"thread (\d+) \(OSThread ", line)
        if match:
            thread = int(match.group(1))
            result[thread] = {}
            continue
        match = re.match(r"  site (\S+) x(\d+) (\w+)", line)
        if match and thread is not None:
            result[thread][match.group(1)] = (int(match.group(2)), match.group(3))
    return result


def occurrences(stdout, prefix):
    """Fields of every `  PREFIX key=value ...` row."""
    rows = []
    for line in stdout.splitlines():
        if line.startswith(f"  {prefix} "):
            rows.append(dict(part.split("=", 1) for part in line.split()[1:] if "=" in part))
    return rows


def section_count(stdout, title):
    match = re.search(rf"^{re.escape(title)}[^:]*: (\w+)$", stdout, re.MULTILINE)
    return match.group(1) if match else None


class InspectorTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / "site-audit.jsonl"

    def run_inspector(self, content, *options):
        if isinstance(content, bytes):
            self.path.write_bytes(content)
        else:
            self.path.write_text(content if isinstance(content, str) else dump(content), encoding="utf-8", newline="")
        result = subprocess.run([sys.executable, str(INSPECTOR), str(self.path), *options],
                                capture_output=True, text=True, timeout=30)
        self.assertNotIn("Traceback", result.stderr)
        return result

    def assert_invalid(self, content, needle=None):
        result = self.run_inspector(content)
        self.assertEqual(result.returncode, 2, (result.stdout, result.stderr))
        self.assertEqual(result.stdout, "")
        self.assertTrue(result.stderr.startswith("ERROR: "), result.stderr)
        if needle is not None:
            self.assertIn(needle, result.stderr)

    def mutate(self, edit, needle=None, records=None):
        lines = make(records)
        edit(lines)
        self.assert_invalid(lines, needle)

    def test_complete_capture_histogram(self):
        result = self.run_inspector(make())
        self.assertEqual(result.returncode, 0, (result.stdout, result.stderr))
        counts = histogram(result.stdout)
        self.assertEqual(sorted(counts), [1, 2, 3, 4, 5, 6, 7, 9, 10, 11])
        self.assertEqual(counts[1], {"running": (5, "running")})
        self.assertEqual(counts[2], {"8006DB08": (4, "recv"), "8006DBB0": (1, "admission_waiter")})
        self.assertEqual(counts[5], {"80070A00": (3, "recv"), "80070A40": (1, "recv"), "80070B18": (1, "recv")})
        self.assertEqual(counts[3], {"80071044": (4, "recv")})  # absent from the eight-thread first frontier
        self.assertEqual(counts[11], {"80057648": (4, "recv")})
        self.assertEqual(counts[4], {"80070474": (5, "recv")})
        self.assertIn("VALID", result.stdout)
        self.assertIn("not a checkpoint", result.stdout)

    def test_thread_set_sizes_and_sets_are_listed(self):
        sizes = {}
        sets = {}
        for line in self.run_inspector(make()).stdout.splitlines():
            if line.startswith("THREAD-SET-SIZE "):
                fields = dict(part.split("=") for part in line.split()[1:])
                sizes[int(fields["size"])] = int(fields["frontiers"])
            elif line.startswith("THREAD-SET "):
                fields = dict(part.split("=") for part in line.split()[1:])
                sets[fields["ids"]] = int(fields["frontiers"])
        self.assertEqual(sizes, {8: 1, 10: 4})
        self.assertEqual(sets, {"1,2,4,5,6,7,9,10": 1, "1,2,3,4,5,6,7,9,10,11": 4})

    def test_clean_run_has_no_findings(self):
        result = self.run_inspector(make())
        for title in ("Unknown parks", "Deep parks", "Unstamped parks", "Off-rest sites", "Anomalies",
                      "Sanity violations"):
            self.assertEqual(section_count(result.stdout, title), "none", title)

    def test_unknown_deep_unstamped_and_off_rest_occurrences_are_reported(self):
        threads = steady()
        threads[5] = entry(CONTROLLER, "send", 0x800A1888, 0x8003B1E0, deep=True, r5=7)  # deep result send
        threads[6] = entry(PI, "unknown")
        threads[7] = recv(AUDIO, 0x800A43E8, None)  # parked, but at no hooked site
        threads[4] = recv(DISPLAY, 0x800A43E8, 0x80070A6C)  # a site the analysis called transient
        records = [settle(0, 0, 1, boot()), settle(1, 1, 3, steady()), settle(2, 2, 4, threads)]
        result = self.run_inspector(make(records))
        self.assertEqual(result.returncode, 0, (result.stdout, result.stderr))
        self.assertEqual(occurrences(result.stdout, "UNKNOWN"), [{"seq": "2", "thread": "7", "site": "?unknown",
                                                                  "kind": "unknown"}])
        self.assertEqual([(row["seq"], row["thread"], row["site"]) for row in occurrences(result.stdout, "DEEP")],
                         [("2", "6", "8003B1E0")])
        self.assertEqual([(row["seq"], row["thread"], row["site"], row["queue"])
                          for row in occurrences(result.stdout, "UNSTAMPED")], [("2", "9", "?recv:800A43E8", "800A43E8")])
        self.assertEqual([(row["seq"], row["thread"], row["site"]) for row in occurrences(result.stdout, "OFF-REST")],
                         [("2", "5", "80070A6C")])
        self.assertEqual(section_count(result.stdout, "Anomalies"), "none")
        counts = histogram(result.stdout)
        self.assertEqual(counts[6]["8003B1E0"], (1, "send"))
        self.assertEqual(counts[9]["?recv:800A43E8"], (1, "recv"))
        self.assertEqual(counts[7]["?unknown"], (1, "unknown"))

    def test_contradicted_record_and_misplaced_site_are_anomalies(self):
        threads = steady()
        threads[4] = recv(DISPLAY, 0x800A4328, 0x80070A00, verified=False)
        threads[3] = recv(VI, 0x800A4290, 0x80070A40)  # a display site stamped on the vi thread
        result = self.run_inspector(make([settle(0, 0, 1, threads)]))
        self.assertEqual(result.returncode, 0, result.stdout)
        found = occurrences(result.stdout, "ANOMALIES")
        self.assertEqual(sorted((row["thread"], row["site"]) for row in found),
                         [("4", "80070A40"), ("5", "80070A00")])

    def test_limit_truncates_listings_but_not_counts(self):
        records = [settle(index, index, index + 1, steady(0x80070A6C, 0x800A43E8)) for index in range(5)]
        result = self.run_inspector(make(records), "--limit", "2")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(len(occurrences(result.stdout, "OFF-REST")), 2)
        self.assertEqual(section_count(result.stdout, "Off-rest sites"), "5")
        self.assertIn("3 further not shown", result.stdout)
        self.assertEqual(histogram(result.stdout)[5]["80070A6C"], (5, "recv"))

    def test_runtime_error_footer_is_valid_but_incomplete(self):
        result = self.run_inspector(make(error="frame-step runtime fault"))
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("frame-step runtime fault", result.stdout)
        self.assertEqual(histogram(result.stdout)[2]["8006DBB0"], (1, "admission_waiter"))

    def test_empty_capture_is_incomplete(self):
        result = self.run_inspector(make([]))
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(histogram(result.stdout), {})

    def test_false_native_sanity_field_is_incomplete_not_invalid(self):
        records = frontiers()
        records[2]["polling_zero"] = False
        result = self.run_inspector(make(records))
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("seq=2 polling_zero=false", result.stdout)

    def test_repeated_events_are_counted_in_the_footer(self):
        result = self.run_inspector(make(settles=9))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("9 settle events (4 repeated frontiers not written)", result.stdout)

    def test_structural_failures(self):
        text = dump(make())
        self.assert_invalid(text.replace("\n", "\r\n"), "line 1")
        self.assert_invalid(text[:-1], "line")
        self.assert_invalid("".join(text.splitlines(True)[:-1]), "missing end footer")
        self.assert_invalid(text + text.splitlines(True)[-1], "extra data")
        self.assert_invalid(text + "\n", "extra data")
        self.assert_invalid("", "line 1")
        self.assert_invalid("\n" + text, "line 1")
        self.assert_invalid(text.replace('"seq":1,', '"seq":1,"seq":1,', 1), "duplicate")
        self.assert_invalid(text.replace('"main_tick":0', '"main_tick":NaN', 1), "non-JSON")
        self.assert_invalid("[]\n", "object")
        self.assert_invalid("\ufeff" + text, "line 1")
        self.assert_invalid(text.encode("utf-8").replace(b"running", b"runn\xffng", 1), "UTF-8")

    def test_header_failures(self):
        for key, value in (("format", "sk2-scheduler"), ("version", 3), ("version", 0), ("version", True), ("policy", "other"),
                           ("tick_vram", -1), ("tick_vram", 1 << 32), ("tick_vram", 1.5), ("type", "settle")):
            with self.subTest(key=key, value=value):
                self.mutate(lambda lines, k=key, v=value: lines[0].__setitem__(k, v), "line 1")
        self.mutate(lambda lines: lines[0].__setitem__("extra", 1), "line 1")
        self.mutate(lambda lines: lines[0].pop("policy"), "line 1")

    def test_settle_record_failures(self):
        edits = {
            "gap": lambda r: r[2].__setitem__("seq", 3),
            "first not zero": lambda r: r[1].__setitem__("seq", 1),
            "bool seq": lambda r: r[1].__setitem__("seq", False),
            "unpaused": lambda r: r[2].__setitem__("admitted", 5),
            "ticks": lambda r: r[2].__setitem__("logical_ticks", 1),
            "float": lambda r: r[2].__setitem__("completed", 2.0),
            "bool": lambda r: r[2].__setitem__("logical_vis", True),
            "negative": lambda r: r[2].__setitem__("logical_vis", -1),
            "tick range": lambda r: r[2].__setitem__("main_tick", 1 << 16),
            "sanity type": lambda r: r[2].__setitem__("ingress_empty", 1),
            "missing key": lambda r: r[2].pop("polling_zero"),
            "extra key": lambda r: r[2].__setitem__("note", "x"),
            "wrong type": lambda r: r[2].__setitem__("type", "frame"),
            "repeated frontier": lambda r: r[3].update(completed=1, admitted=1, logical_vis=3, logical_ticks=3 * 781250),
            "decreasing": lambda r: r[3].update(completed=0, admitted=0),
            "threads not list": lambda r: r[2].__setitem__("threads", {}),
            "no threads": lambda r: r[2].__setitem__("threads", []),
        }
        for name, edit in edits.items():
            with self.subTest(name=name):
                self.mutate(lambda lines, e=edit: e(lines))

    def test_thread_entry_failures(self):
        def thread(lines, index=2):
            return lines[2]["threads"][index]

        edits = {
            "unsorted": lambda r: r[2]["threads"].reverse(),
            "duplicate": lambda r: r[2]["threads"].insert(2, copy.deepcopy(r[2]["threads"][2])),
            "no running": lambda r: r[2]["threads"].pop(0),
            "two running": lambda r: r[2]["threads"].insert(1, entry((1, 0x800A24B1), "running")),
            "kind": lambda r: thread(r).__setitem__("kind", "blocked"),
            "recv without queue": lambda r: thread(r).update(queue=None, args=None, site_id="80070474"),
            "args queue": lambda r: thread(r).__setitem__("args", [1, 0, 1]),
            "args flag": lambda r: thread(r).__setitem__("args", [thread(r)["queue"], 0, 0]),
            "args length": lambda r: thread(r).__setitem__("args", [thread(r)["queue"], 0]),
            "args on running": lambda r: thread(r, 0).__setitem__("args", [1, 2, 1]),
            "queue on running": lambda r: thread(r, 0).__setitem__("queue", 4),
            "site on running": lambda r: thread(r, 0).update(site=1, site_id="00000001"),
            "site zero": lambda r: thread(r).update(site=0, site_id="00000000"),
            "deep unstamped": lambda r: thread(r).update(site=None, site_id="?recv:800A4290", deep=True),
            "site id": lambda r: thread(r).__setitem__("site_id", "80070475"),
            "unstamped id": lambda r: thread(r).update(site=None),
            "verified missing": lambda r: thread(r).__setitem__("verified", None),
            "verified on running": lambda r: thread(r, 0).__setitem__("verified", True),
            "os_thread zero": lambda r: thread(r).__setitem__("os_thread", 0),
            "os_thread wide": lambda r: thread(r).__setitem__("os_thread", 1 << 32),
            "id type": lambda r: thread(r).__setitem__("id", "4"),
            "missing key": lambda r: thread(r).pop("deep"),
            "extra key": lambda r: thread(r).__setitem__("note", 1),
            "not an object": lambda r: r[2]["threads"].__setitem__(2, [1]),
        }
        for name, edit in edits.items():
            with self.subTest(name=name):
                self.mutate(lambda lines, e=edit: e(lines))

    def test_footer_failures(self):
        edits = {
            "records": lambda r: r[-1].__setitem__("records", 3),
            "settles below records": lambda r: r[-1].__setitem__("settles", 4),
            "zero settles": lambda r: r[-1].__setitem__("settles", 0),
            "error type": lambda r: r[-1].__setitem__("error", None),
            "extra key": lambda r: r[-1].__setitem__("complete", True),
            "missing key": lambda r: r[-1].pop("error"),
            "bool count": lambda r: r[-1].__setitem__("settles", True),
        }
        for name, edit in edits.items():
            with self.subTest(name=name):
                self.mutate(lambda lines, e=edit: e(lines))
        lines = make([])
        lines[-1]["settles"] = 2  # zero records cannot follow settle events
        self.assert_invalid(lines)

    # ---- version 2: checkpoint/restore markers -------------------------------------------------------------------
    @staticmethod
    def marker(event, completed, vis):
        return {"type": "marker", "event": event, "completed": completed, "logical_vis": vis}

    def marked(self):
        """Checkpoint at frontier 2, run on to 4, restore to 2 and repeat frontiers 2 and 3 (seq continues)."""
        records = [
            settle(0, 0, 1, boot()), settle(1, 1, 3, steady()), settle(2, 2, 4, steady(0x80070A40, 0x800A4438)),
            self.marker("checkpoint", 2, 4),
            settle(3, 3, 6, steady(0x80070B18, 0x800A4438)), settle(4, 4, 7, steady()),
            self.marker("restore", 2, 4),
            settle(5, 2, 4, steady(0x80070A40, 0x800A4438)), settle(6, 3, 6, steady(0x80070B18, 0x800A4438)),
        ]
        lines = [copy.deepcopy(HEADER), *copy.deepcopy(records),
                 {"type": "end", "settles": 8, "records": 7, "error": ""}]
        lines[0]["version"] = 2
        return lines

    def test_markers_are_valid_in_version_two_and_reset_the_monotone_baseline(self):
        result = self.run_inspector(self.marked())
        self.assertEqual(result.returncode, 0, (result.stdout, result.stderr))
        self.assertIn("Markers: 2 (checkpoint 1, restore 1)", result.stdout)
        self.assertIn("MARKER checkpoint completed=2 logical_vis=4", result.stdout)
        self.assertIn("MARKER restore completed=2 logical_vis=4", result.stdout)
        self.assertIn("VALID: 7 paused frontiers", result.stdout)
        # Without the restore marker the same backwards frontier is a decrease.
        lines = self.marked()
        del lines[7]
        self.assert_invalid(lines, "never decrease")

    def test_version_one_forbids_markers_and_version_two_requires_one(self):
        lines = self.marked()
        lines[0]["version"] = 1
        self.assert_invalid(lines, "require header version 2")
        self.assert_invalid([{**HEADER, "version": 2}, *make()[1:]], "at least one marker")

    def test_marker_failures(self):
        edits = {
            "extra key": lambda r: r[4].__setitem__("extra", 1),
            "missing key": lambda r: r[4].pop("logical_vis"),
            "bad event": lambda r: r[4].__setitem__("event", "save"),
            "event type": lambda r: r[4].__setitem__("event", 1),
            "bool completed": lambda r: r[4].__setitem__("completed", True),
            "negative vis": lambda r: r[4].__setitem__("logical_vis", -1),
            "float completed": lambda r: r[4].__setitem__("completed", 2.0),
            "checkpoint off the frontier": lambda r: r[4].__setitem__("completed", 1),
            "restore without checkpoint": lambda r: r.__setitem__(4, self.marker("restore", 2, 4)),
            "restore names another frontier": lambda r: r[7].__setitem__("completed", 3),
            "seq consumed by a marker": lambda r: r[5].__setitem__("seq", 4),
            "frontier below the restored one": lambda r: r[8].update(completed=1, admitted=1),
        }
        for name, edit in edits.items():
            with self.subTest(name=name):
                lines = self.marked()
                edit(lines)
                self.assert_invalid(lines)

    def test_missing_file_is_invalid(self):
        result = subprocess.run([sys.executable, str(INSPECTOR), str(self.path.with_name("absent.jsonl"))],
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertTrue(result.stderr.startswith("ERROR: "))


if __name__ == "__main__":
    unittest.main()
