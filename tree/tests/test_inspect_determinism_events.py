"""Event inspection filters never weaken complete-file validation."""

import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from test_compare_determinism import RECORDER, EVENT_NAMES, event_recording, make_event, make_tick, recording


INSPECTOR = Path(__file__).resolve().parents[1] / "scripts" / "inspect-determinism-events.py"


class InspectionTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / "events.ndjson"

    def run_path(self, *options):
        result = subprocess.run([sys.executable, str(INSPECTOR), str(self.path), *options],
                                capture_output=True, text=True, timeout=10)
        self.assertNotIn("Traceback", result.stderr)
        return result

    def inspect(self, records, *options):
        self.path.write_text("".join(json.dumps(row) + "\n" for row in records), encoding="utf-8")
        return self.run_path(*options)

    def test_filters_are_inclusive_base_zero_and_intersect(self):
        records = event_recording()
        records[3].update(asset=0x80500000, task=0x80001000)
        result = self.inspect(records, "--global-tick", "0x64:0x64", "--asset", "0x80500000",
                              "--task", "0x80001000")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("seq=1 kind=cache_miss", result.stdout)
        self.assertIn("asset=0x80500000", result.stdout)
        self.assertIn("old_state=0x00000000", result.stdout)
        self.assertNotIn("seq=0", result.stdout)
        self.assertNotIn("seq=2", result.stdout)
        self.assertIn("3 events, 2 ticks; 1 displayed", result.stdout)
        result = self.inspect(records, "--task", "42")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("0 displayed", result.stdout)

    def test_corruption_outside_filters_is_invalid(self):
        good = event_recording()
        bad_cases = []
        for key, value in (("seq", 7), ("asset", -1), ("task", True), ("kind", "unknown")):
            bad = copy.deepcopy(good)
            bad[5][key] = value
            bad_cases.append(bad)
        bad_cases.extend((good[:-1], good[:-2] + good[-1:]))
        reordered = copy.deepcopy(good)
        reordered[1], reordered[5] = reordered[5], reordered[1]
        bad_cases.append(reordered)
        bad_tick = copy.deepcopy(good)
        bad_tick[4]["values"][0] = 123
        bad_cases.append(bad_tick)
        extra = copy.deepcopy(good) + [make_event(3)]
        bad_cases.append(extra)
        for records in bad_cases:
            with self.subTest(records=records):
                result = self.inspect(records, "--global-tick", "99:99", "--asset", "123")
                self.assertEqual(result.returncode, 2, result.stdout)
                self.assertNotIn("VALID:", result.stdout)

    def test_v1_missing_file_utf8_and_bad_filters(self):
        self.assertEqual(self.run_path().returncode, 2)
        self.assertEqual(self.inspect(recording(make_tick())).returncode, 2)
        self.path.write_bytes(b"\xff\n")
        self.assertEqual(self.run_path().returncode, 2)
        for options in (("--asset", "-1"), ("--task", "4294967296"),
                        ("--global-tick", "3:2"), ("--global-tick", "3")):
            self.assertEqual(self.run_path(*options).returncode, 2)

    @unittest.skipUnless(RECORDER, "set SK2_DETERMINISM_RECORDER_TEST to the compiled native recorder fixture")
    def test_native_fixture(self):
        subprocess.run([RECORDER, "--fixture", str(self.path), "events"], check=True, timeout=10)
        result = self.run_path()
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in EVENT_NAMES:
            self.assertIn(f"kind={name} ", result.stdout)
        self.assertIn("11 events", result.stdout)
        result = self.run_path("--asset", "0x80500000", "--task", "0x80001000")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("11 displayed", result.stdout)
        records = [json.loads(line) for line in self.path.read_text(encoding="utf-8").splitlines()]
        events = [index for index, row in enumerate(records) if row["type"] == "event"]
        del records[events[-1]]
        self.assertEqual(self.inspect(records, "--global-tick", "0:0").returncode, 2)


if __name__ == "__main__":
    unittest.main()
