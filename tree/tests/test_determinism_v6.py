"""Version 6 determinism logs (frontier/checkpoint/restore records) in compare-determinism.py and
inspect-determinism-events.py: strict validation, segments, and no effect on the existing comparisons."""

import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import test_compare_restore as restore
import test_inspect_determinism_events as legacy_inspect
from test_compare_determinism import COMPARATOR


def jsonl(records):
    return "".join(json.dumps(record, separators=(",", ":")) + "\n" for record in records)


class Version6Tests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)

    def save(self, name, records):
        path = self.directory / name
        path.write_text(records if isinstance(records, str) else jsonl(records), encoding="utf-8")
        return str(path)

    def compare(self, records, *options, other=None):
        left = self.save("left.ndjson", records)
        right = self.save("right.ndjson", records if other is None else other)
        result = subprocess.run([sys.executable, str(COMPARATOR), left, right, *options],
                                capture_output=True, text=True, timeout=20)
        self.assertNotIn("Traceback", result.stderr)
        return result

    def inspect(self, records, *options):
        path = self.save("inspect.ndjson", records)
        result = subprocess.run([sys.executable, str(legacy_inspect.INSPECTOR), path, *options],
                                capture_output=True, text=True, timeout=20)
        self.assertNotIn("Traceback", result.stderr)
        return result

    def test_version_six_without_a_restore_record_is_one_segment(self):
        records = restore.Log().run(3).checkpoint().run(3).finish()
        for options in ((), ("--segment", "0"), ("--audit", "all"), ("--segment", "0", "--audit", "messages")):
            with self.subTest(options=options):
                result = self.compare(records, *options)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("MATCH: 6 ticks", self.compare(records).stdout)
        self.assertEqual(self.compare(records, "--segment", "1").returncode, 2)
        result = self.inspect(records, "--audits")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Version 6 markers validated: 7 frontier, 1 checkpoint, 0 restore records.", result.stdout)
        self.assertNotIn("Marked recording", result.stdout)

    def test_version_six_with_a_restore_record_needs_a_segment(self):
        records = restore.scenario().finish()
        result = self.compare(records)
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("--segment", result.stderr)
        self.assertEqual(self.compare(records, "--audit", "all").returncode, 2)
        for segment, ticks in (("0", 6), ("1", 3)):
            result = self.compare(records, "--segment", segment)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(f"MATCH: {ticks} ticks", result.stdout)
        result = self.compare(records, "--segment", "1", "--audit", "all")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.compare(records, "--segment", "2").returncode, 2)
        # pass A (segment 0, after its frames) against pass B: the restored ticks match the original frames
        result = self.compare(records, "--segment", "0", "--right-segment", "1")
        self.assertEqual(result.returncode, 1, result.stdout)

    def test_inspector_needs_a_segment_for_a_restored_version_six_log(self):
        records = restore.scenario().finish()
        result = self.inspect(records, "--audits")
        self.assertEqual(result.returncode, 2)
        self.assertIn("--segment", result.stderr)
        result = self.inspect(records, "--audits", "--segment", "1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len([row for row in result.stdout.splitlines() if row.startswith("audit ")]), 18)
        self.assertIn("Marked recording: 1 restore records", result.stdout)
        self.assertIn("Version 6 markers validated: 11 frontier, 1 checkpoint, 1 restore records.", result.stdout)
        self.assertEqual(self.inspect(records, "--audits", "--segment", "2").returncode, 2)

    def test_marker_records_do_not_change_the_comparisons(self):
        # an extra frontier record (monotone) inside a frame changes neither seq, hash nor any comparison
        a = restore.scenario().finish()
        b = restore.scenario().finish(hook=lambda items: items.insert(5, {"type": "frontier", "completed": 0,
                                                                          "logical_vis": 0}))
        result = self.compare(a, "--segment", "1", other=b)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        result = self.compare(a, "--segment", "1", "--audit", "all", other=b)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_malformed_marker_records_are_invalid(self):
        def broken(label, hook, text="", tools=("compare", "inspect")):
            with self.subTest(label):
                records = restore.scenario().finish(hook)
                if "compare" in tools:
                    self.assertEqual(self.compare(records, "--segment", "0").returncode, 2, label)
                if "inspect" in tools:
                    self.assertEqual(self.inspect(records, "--segment", "0").returncode, 2, label)

        def edit_nth(kind, nth, **changes):
            def hook(items):
                seen = [item for item in items if item["type"] == kind]
                seen[nth].update(changes)
            return hook

        def remove_key(kind, nth, key):
            def hook(items):
                [item for item in items if item["type"] == kind][nth].pop(key)
            return hook

        broken("frontier extra key", edit_nth("frontier", 1, extra=1))
        broken("checkpoint extra key", edit_nth("checkpoint", 0, extra=1))
        broken("restore extra key", edit_nth("restore", 0, extra=1))
        broken("frontier missing key", remove_key("frontier", 1, "logical_vis"))
        broken("checkpoint missing key", remove_key("checkpoint", 0, "completed"))
        broken("frontier bool", edit_nth("frontier", 1, completed=True))
        broken("frontier float", edit_nth("frontier", 1, completed=1.0))
        broken("frontier negative", edit_nth("frontier", 1, logical_vis=-1))
        broken("checkpoint string", edit_nth("checkpoint", 0, completed="3"))
        broken("frontier above u64", edit_nth("frontier", 1, logical_vis=1 << 64))
        broken("completed moves backwards", edit_nth("frontier", 2, completed=0))
        broken("logical_vis moves backwards", edit_nth("frontier", 3, logical_vis=0))
        broken("checkpoint moves backwards", edit_nth("checkpoint", 0, completed=1, logical_vis=1))
        broken("restore of an unseen checkpoint", edit_nth("restore", 0, completed=2, logical_vis=2))

        def unequal_frontier(items):
            index = next(i for i, item in enumerate(items) if item["type"] == "restore") + 1
            items[index]["logical_vis"] = 99
        broken("restored frontier differs from its restore record", unequal_frontier)

        def missing_frontier(items):
            items.pop(next(i for i, item in enumerate(items) if item["type"] == "restore") + 1)
        broken("restore not followed by a frontier", missing_frontier)

        def checkpoint_after_restore(items):
            index = next(i for i, item in enumerate(items) if item["type"] == "restore") + 1
            items[index] = {"type": "checkpoint", "completed": 3, "logical_vis": 3}
        broken("a checkpoint where the restored frontier is due", checkpoint_after_restore)

    def test_restore_at_the_end_of_the_file_needs_its_frontier(self):
        log = restore.Log().run(3).checkpoint().run(3)
        log.clock = log.checkpoint_at
        log.mark("restore", log.clock)   # no frontier record follows
        records = log.finish()
        self.assertEqual(self.compare(records, "--segment", "0").returncode, 2)

    def test_marker_records_need_version_six(self):
        for version in (4, 5):
            with self.subTest(version=version):
                records = restore.scenario().finish(version=version)
                self.assertEqual(self.compare(records, "--segment", "0").returncode, 2)
                self.assertEqual(self.inspect(records, "--segment", "0").returncode, 2)
        records = restore.scenario().finish(version=7)
        self.assertEqual(self.compare(records, "--segment", "0").returncode, 2)
        # a version 6 file without any marker record is still valid (and one segment)
        log = restore.Log().run(2)
        log.items = [item for item in log.items if item["type"] != "frontier"]
        self.assertEqual(self.compare(log.finish()).returncode, 0)

    def test_restore_counter_rewind_is_accepted_and_growing_counters_too(self):
        for rewind in (True, False):
            records = restore.scenario(rewind=rewind).finish()
            ticks = [r["tick"] for r in records if r["type"] == "tick"]
            self.assertEqual(ticks[6] == 3, rewind, ticks)   # first tick after the restore: checkpoint numbering or growing
            for segment in ("0", "1"):
                result = self.compare(records, "--segment", segment)
                self.assertEqual(result.returncode, 0, f"rewind={rewind}: {result.stdout}{result.stderr}")
            self.assertEqual(self.compare(records, "--segment", "1", "--audit", "all").returncode, 0)

    def test_os_call_ordinal_may_not_go_backwards_without_a_restore(self):
        def backwards(items):
            deliveries = [i for i in items if i["type"] == "delivery" and i["consumer_thread"] == 3]
            deliveries[2]["os_call"] = 1   # below the consumer's previous ordinal (2), no restore in between
        records = restore.Log().run(3).finish(backwards)
        result = self.compare(records)
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("OS-call ordinal moved backwards", result.stderr)

    def test_tick_ordinal_after_a_restore_may_not_jump_forward(self):
        def jump(items):
            first = next(i for i, item in enumerate(items) if item["type"] == "restore")
            next(item for item in items[first:] if item["type"] == "tick")["tick"] = 100
        records = restore.scenario(rewind=True).finish(jump)
        result = self.compare(records, "--segment", "0")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("noncontiguous race/tick sequence", result.stderr)

        def next_race(items):  # a restore may not skip to a later race either
            first = next(i for i, item in enumerate(items) if item["type"] == "restore")
            next(item for item in items[first:] if item["type"] == "tick").update(race=2, tick=0)
        self.assertEqual(self.compare(restore.scenario(rewind=True).finish(next_race), "--segment", "0").returncode, 2)

    def test_tick_ordinals_must_be_contiguous_again_after_the_first_tick_of_a_restore(self):
        def gap(items):
            first = next(i for i, item in enumerate(items) if item["type"] == "restore")
            ticks = [item for item in items[first:] if item["type"] == "tick"]
            ticks[1]["tick"] += 4
        result = self.compare(restore.scenario(rewind=True).finish(gap), "--segment", "0")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("noncontiguous race/tick sequence", result.stderr)

    def test_hash_and_footer_do_not_count_markers(self):
        records = restore.scenario().finish()
        self.assertEqual(records[-1]["audits"]["records"], sum(r["type"] in ("input_before", "input_after", "delivery")
                                                               for r in records))
        records[-1]["audits"]["records"] += 1
        self.assertEqual(self.compare(records, "--segment", "0").returncode, 2)


if __name__ == "__main__":
    unittest.main()
