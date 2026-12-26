"""Isolated CLI tests; optionally exercise a compiled native recorder fixture."""

import copy
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPARATOR = Path(__file__).resolve().parents[1] / "scripts" / "compare-determinism.py"
RECORDER = os.environ.get("SK2_DETERMINISM_RECORDER_TEST")
BASIS = 14695981039346656037
HEADER = {
    "type": "header", "format": "sk2-determinism", "version": 1,
    "identity": {"build_hash": "build", "rom_hash": "rom", "mods_hash": "mods", "build_version": "test"},
    "platform": {"architecture": "x86_64", "compiler": "test compiler", "rounding_mode": 0},
    "scope": "selected race state; matching is not proof of full determinism",
    "schema": {
        "race": [{"group": "rng", "name": "rand_index_a"},
                 {"group": "configuration", "name": "racer_count"},
                 {"group": "configuration", "name": "projectile_count"},
                 {"group": "progression", "name": "race_phase"}],
        "player": [{"group": "inputs", "name": "buttons"},
                   {"group": "physics", "name": "position_x"},
                   {"group": "items", "name": "item"}],
        "projectile": [{"group": "projectiles", "name": "state"}],
    },
}


def update_hashes(tick, header=HEADER):
    """Independent wire encoder: hash big-endian bytes in instance order."""
    schema = header["schema"]
    words = iter(tick["values"])
    hashes = {field["group"]: BASIS for descriptors in schema.values() for field in descriptors}
    for collection, count in (("race", 1), ("player", tick["racers"]), ("projectile", tick["projectiles"])):
        for _ in range(count):
            for field in schema[collection]:
                group = field["group"]
                for byte in next(words).to_bytes(4, "big"):
                    hashes[group] = ((hashes[group] ^ byte) * 1099511628211) % (1 << 64)
    tick["hashes"] = {group: f"{value:016x}" for group, value in hashes.items()}
    return tick


def make_tick(race=0, tick=0, racers=1, projectiles=0):
    return update_hashes({"type": "tick", "race": race, "tick": tick, "global_tick": 100 + tick,
                          "racers": racers, "projectiles": projectiles,
                          "values": [1, racers, projectiles, 3] + [0, 0x3f800000, 4] * racers + [7] * projectiles})


def recording(*ticks, header=None):
    return [copy.deepcopy(HEADER if header is None else header), *ticks,
            {"type": "end", "ticks": len(ticks), "complete": True}]


EVENT_NAMES = ("cache_hit", "cache_miss", "cache_release", "cache_evict", "dma_unlock",
               "task_create", "task_state", "task_callback", "task_dispatch",
               "task_cleanup", "cache_snapshot")
EVENT_WORDS = ("global_tick", "frame", "completed_frame", "rng_a", "rng_b", "scheduler",
               "scheduler_state", "task", "callback", "asset", "buffer", "refs", "locked",
               "dma_sequence", "cleanup_frame", "old_state", "new_state",
               "old_callback", "new_callback")


def make_event(seq=0, **words):
    return {"type": "event", "seq": seq, "kind": EVENT_NAMES[seq % len(EVENT_NAMES)],
            **dict.fromkeys(EVENT_WORDS, 0), **words}


def event_recording():
    header = copy.deepcopy(HEADER)
    header["version"] = 2
    header["events"] = {"version": 1, "kinds": {str(i): name for i, name in enumerate(EVENT_NAMES, 1)},
                        "fields": list(EVENT_WORDS), "scope": "context only; recyclable guest IDs"}
    return [header, make_event(global_tick=99), make_tick(), make_event(1, global_tick=100),
            make_tick(tick=1), make_event(2, global_tick=102),
            {"type": "end", "ticks": 2, "events": 3, "complete": True}]

class ComparisonTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.left = self.directory / "left.ndjson"
        self.right = self.directory / "right.ndjson"

    def save(self, path, records):
        if isinstance(records, str):
            path.write_text(records, encoding="utf-8")
        else:
            path.write_text("".join(json.dumps(record, separators=(",", ":")) + "\n" for record in records), encoding="utf-8")

    def run_comparison(self, left, right, *options):
        self.save(self.left, left)
        self.save(self.right, right)
        return self.run_paths(*options)

    def run_paths(self, *options):
        result = subprocess.run([sys.executable, str(COMPARATOR), str(self.left), str(self.right), *options],
                                capture_output=True, text=True, timeout=10)
        self.assertNotIn("Traceback", result.stderr)
        return result

    def test_equal_complete_races_and_diagnostic_global_tick(self):
        left = recording(make_tick(), make_tick(tick=1), make_tick(race=1))
        right = copy.deepcopy(left)
        right[1]["global_tick"] = 0xffffffff
        result = self.run_comparison(left, right)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("MATCH: 3 ticks", result.stdout)
        self.assertIn("not proof of full determinism", result.stdout)

    def test_json_representation_is_not_state(self):
        records = recording(make_tick())
        compact = "\n".join(json.dumps(row, separators=(",", ":")) for row in records)
        reordered = "\n".join(json.dumps(dict(reversed(list(row.items())))) for row in records) + "\n"
        self.assertEqual(self.run_comparison(compact, reordered).returncode, 0)

    def test_inputs_precede_rng_and_physics_with_exact_signed_bits(self):
        left = recording(make_tick(), make_tick(tick=1))
        right = copy.deepcopy(left)
        right[2]["values"][0] = 17
        right[2]["values"][4] = 0xffffffff
        right[2]["values"][5] = 0x80000000
        update_hashes(right[2])
        result = self.run_comparison(left, right)
        self.assertEqual(result.returncode, 1, result.stderr)
        for expected in ("race=0 tick=1", "subsystem=inputs", "field=player[0].buttons",
                         "0xffffffff (signed32=-1", "applied-input mismatch", "not a proven root cause"):
            self.assertIn(expected, result.stdout)

    def test_rng_is_distinguished(self):
        right = recording(make_tick())
        right[1]["values"][0] = 0x80000000
        update_hashes(right[1])
        result = self.run_comparison(recording(make_tick()), right)
        self.assertEqual(result.returncode, 1)
        self.assertIn("subsystem=rng field=race.rand_index_a", result.stdout)
        self.assertIn("RNG-state mismatch", result.stdout)
        self.assertIn("signed32=-2147483648", result.stdout)

    def test_projectile_and_player_instance_names(self):
        for offset, field in ((7, "player[1].buttons"), (10, "projectile[0].state")):
            with self.subTest(field=field):
                left = recording(make_tick(racers=2, projectiles=1))
                right = copy.deepcopy(left)
                right[1]["values"][offset] += 1
                update_hashes(right[1])
                result = self.run_comparison(left, right)
                self.assertEqual(result.returncode, 1)
                self.assertIn(f"field={field}", result.stdout)

    def test_earliest_tick_wins_over_later_input_difference(self):
        left = recording(make_tick(), make_tick(tick=1))
        right = copy.deepcopy(left)
        right[1]["values"][5] ^= 1
        right[2]["values"][4] ^= 1
        update_hashes(right[1])
        update_hashes(right[2])
        result = self.run_comparison(left, right)
        self.assertEqual(result.returncode, 1)
        self.assertIn("race=0 tick=0 subsystem=physics", result.stdout)

    def test_raw_float_words_compare_exactly_including_signed_zero(self):
        left = recording(make_tick())
        right = copy.deepcopy(left)
        left[1]["values"][5] = 0
        right[1]["values"][5] = 0x80000000
        update_hashes(left[1])
        update_hashes(right[1])
        result = self.run_comparison(left, right)
        self.assertEqual(result.returncode, 1)
        self.assertIn("field=player[0].position_x", result.stdout)
        self.assertIn("0x00000000 (signed32=0", result.stdout)
        self.assertIn("0x80000000 (signed32=-2147483648", result.stdout)

    def test_corruption_after_valid_length_difference_is_invalid(self):
        left = recording(make_tick())
        right = recording(make_tick(), make_tick(tick=1), make_tick(tick=2))
        right[3]["hashes"]["rng"] = "bad"
        result = self.run_comparison(left, right)
        self.assertEqual(result.returncode, 2)
        self.assertNotIn("First observed divergence", result.stdout)

    def test_structural_counts_and_race_boundaries(self):
        cases = ((recording(make_tick()), recording(make_tick(racers=2)), "racers"),
                 (recording(make_tick()), recording(make_tick(projectiles=1)), "projectiles"),
                 (recording(make_tick(), make_tick(tick=1)), recording(make_tick(), make_tick(race=1)), "race"))
        for left, right, field in cases:
            with self.subTest(field=field):
                result = self.run_comparison(left, right)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(f"subsystem=structure field={field}", result.stdout)
                self.assertIn("signed32=", result.stdout)

    def test_valid_unequal_lengths_are_divergence_not_matching_prefixes(self):
        for reverse in (False, True):
            left = recording(make_tick())
            right = recording(make_tick(), make_tick(tick=1))
            result = self.run_comparison(*( (right, left) if reverse else (left, right) ))
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn("field=trace_length", result.stdout)
            self.assertIn("race=0 tick=1", result.stdout)
            self.assertNotIn("MATCH:", result.stdout)

    def test_platform_differences_allowed_and_shown(self):
        right = recording(make_tick())
        right[0]["platform"] = {"architecture": "aarch64", "compiler": "other", "rounding_mode": 1024}
        result = self.run_comparison(recording(make_tick()), right)
        self.assertEqual(result.returncode, 0)
        for field in ("architecture", "compiler", "rounding_mode"):
            self.assertIn(f"Platform difference (allowed): {field}", result.stderr)

    def test_identity_override_is_explicit_and_warns(self):
        for field in HEADER["identity"]:
            with self.subTest(field=field):
                right = recording(make_tick())
                right[0]["identity"][field] = "different"
                refused = self.run_comparison(recording(make_tick()), right)
                self.assertEqual(refused.returncode, 2)
                self.assertIn("--allow-identity-difference", refused.stderr)
                allowed = self.run_comparison(recording(make_tick()), right, "--allow-identity-difference")
                self.assertEqual(allowed.returncode, 0, allowed.stderr)
                self.assertIn("WARNING: experimental identity override", allowed.stderr)
                self.assertIn(field, allowed.stderr)

    def test_schema_override_is_never_allowed(self):
        right = recording(make_tick())
        right[0]["schema"]["player"][0]["name"] = "other_buttons"
        result = self.run_comparison(recording(make_tick()), right, "--allow-identity-difference")
        self.assertEqual(result.returncode, 2)
        self.assertIn("incompatible schemas", result.stderr)

    def test_corruption_overrides_earlier_divergence_on_either_side(self):
        for corrupt_left in (False, True):
            with self.subTest(corrupt_left=corrupt_left):
                left = recording(make_tick(), make_tick(tick=1))
                right = copy.deepcopy(left)
                right[1]["values"][4] = 9
                update_hashes(right[1])
                corrupt = left if corrupt_left else right
                corrupt[2]["hashes"]["rng"] = "0000000000000000"
                result = self.run_comparison(left, right)
                self.assertEqual(result.returncode, 2)
                self.assertIn("hash mismatch", result.stderr)
                self.assertNotIn("First observed divergence", result.stdout)
                self.assertNotIn("MATCH:", result.stdout)

    def test_both_files_are_validated_after_incompatibility(self):
        left = recording(make_tick())
        right = recording(make_tick())
        right[0]["identity"]["rom_hash"] = "different"
        left[-1]["ticks"] = 2
        right[1]["hashes"]["rng"] = "invalid"
        result = self.run_comparison(left, right)
        self.assertEqual(result.returncode, 2)
        self.assertIn("footer tick count", result.stderr)
        self.assertIn("lowercase hexadecimal", result.stderr)
        self.assertIn("incompatible", result.stderr)

    def test_invalid_and_incomplete_recordings_fail_closed(self):
        good = recording(make_tick())
        bad_cases = {}

        def changed(name, section, key, value):
            records = copy.deepcopy(good)
            records[section][key] = value
            bad_cases[name] = records

        bad_cases["empty file"] = ""
        bad_cases["header only"] = good[:1]
        bad_cases["zero ticks"] = recording()
        bad_cases["missing footer"] = good[:-1]
        bad_cases["partial JSON"] = json.dumps(good[0]) + '\n{"type":"tick"'
        bad_cases["extra tick after footer"] = good + [make_tick(tick=1)]
        bad_cases["extra blank after footer"] = "".join(json.dumps(row) + "\n" for row in good) + "\n"
        bad_cases["blank tick"] = json.dumps(good[0]) + "\n\n"
        bad_cases["excessive JSON nesting"] = "[" * 2000 + "0" + "]" * 2000 + "\n"
        bad_cases["incomplete"] = good[:-1] + [{"type": "end", "ticks": 1, "complete": False, "reason": "queue overflow"}]
        changed("wrong footer count", -1, "ticks", 2)
        changed("boolean footer count", -1, "ticks", True)
        changed("boolean complete", -1, "complete", 1)
        changed("boolean version", 0, "version", True)
        changed("unsupported version", 0, "version", 2)
        changed("boolean race", 1, "race", False)
        changed("boolean tick", 1, "tick", False)
        changed("initial race not zero", 1, "race", 1)
        changed("initial tick not zero", 1, "tick", 1)
        changed("negative race", 1, "race", -1)
        changed("negative tick", 1, "tick", -1)
        changed("boolean racers", 1, "racers", True)
        changed("too many racers", 1, "racers", 17)
        changed("negative racers", 1, "racers", -1)
        changed("too many projectiles", 1, "projectiles", 65)
        changed("boolean projectiles", 1, "projectiles", False)
        changed("float global tick", 1, "global_tick", 1.0)
        changed("global tick overflow", 1, "global_tick", 1 << 32)
        changed("too few words", 1, "values", [1])
        changed("too many words", 1, "values", good[1]["values"] + [0])
        changed("values not an array", 1, "values", {})
        for name, value in (("boolean word", True), ("negative word", -1), ("word overflow", 1 << 32),
                            ("float word", 1.0), ("NaN word", float("nan")), ("infinite word", float("inf"))):
            values = list(good[1]["values"])
            values[0] = value
            changed(name, 1, "values", values)
        for name, value in (("bad hash", "0" * 16), ("uppercase hash", "A" * 16),
                            ("short hash", "1234"), ("non-string hash", 5)):
            hashes = dict(good[1]["hashes"])
            hashes["rng"] = value
            changed(name, 1, "hashes", hashes)
        changed("missing group hash", 1, "hashes", {})
        hashes = dict(good[1]["hashes"], unknown="0" * 16)
        changed("unknown group hash", 1, "hashes", hashes)
        for name, records in bad_cases.items():
            with self.subTest(case=name):
                result = self.run_comparison(good, records)
                self.assertEqual(result.returncode, 2, (name, result.stdout, result.stderr))
                self.assertNotIn("MATCH:", result.stdout)
                self.assertNotIn("First observed divergence", result.stdout)

    def test_invalid_schema_descriptors(self):
        cases = []
        for collection in ("race", "player", "projectile"):
            schema = copy.deepcopy(HEADER["schema"])
            schema[collection] = []
            cases.append(schema)
        for field, value in (("group", "unknown"), ("group", []), ("name", "bad.name"), ("name", False)):
            schema = copy.deepcopy(HEADER["schema"])
            schema["race"][0][field] = value
            cases.append(schema)
        schema = copy.deepcopy(HEADER["schema"])
        schema["race"].append(dict(schema["race"][0]))
        cases.append(schema)
        for schema in cases:
            with self.subTest(schema=schema):
                bad = recording(make_tick())
                bad[0]["schema"] = schema
                self.assertEqual(self.run_comparison(recording(make_tick()), bad).returncode, 2)

    def test_noncontiguous_sequences(self):
        for race, tick in ((0, 2), (2, 0), (1, 1)):
            with self.subTest(race=race, tick=tick):
                bad = recording(make_tick(), make_tick(race=race, tick=tick))
                result = self.run_comparison(recording(make_tick()), bad)
                self.assertEqual(result.returncode, 2)
                self.assertIn("noncontiguous", result.stderr)
        bad = recording(make_tick(), make_tick(race=1), make_tick(race=0, tick=1))
        self.assertEqual(self.run_comparison(recording(make_tick()), bad).returncode, 2)

    def test_duplicate_json_keys_rejected(self):
        good = recording(make_tick())
        bad = json.dumps(good[0]) + "\n" + json.dumps(good[1]).replace('"race": 0', '"race": 0, "race": 0') + "\n" + json.dumps(good[2])
        result = self.run_comparison(good, bad)
        self.assertEqual(result.returncode, 2)
        self.assertIn("duplicate JSON key", result.stderr)

    def test_missing_file_and_invalid_utf8(self):
        self.save(self.left, recording(make_tick()))
        self.assertEqual(self.run_paths().returncode, 2)
        self.right.write_bytes(b"\xff\n")
        self.assertEqual(self.run_paths().returncode, 2)

    def test_absent_instances_still_require_offset_basis_hashes(self):
        good = recording(make_tick(racers=0, projectiles=0))
        self.assertEqual(good[1]["hashes"]["inputs"], f"{BASIS:016x}")
        self.assertEqual(self.run_comparison(good, good).returncode, 0)
        bad = copy.deepcopy(good)
        del bad[1]["hashes"]["projectiles"]
        self.assertEqual(self.run_comparison(good, bad).returncode, 2)

    def test_maximum_instance_counts_are_supported(self):
        good = recording(make_tick(racers=16, projectiles=64))
        self.assertEqual(self.run_comparison(good, good).returncode, 0)

    def test_events_do_not_compare_as_state(self):
        good = event_recording()
        plain = recording(make_tick(), make_tick(tick=1))
        self.assertEqual(self.run_comparison(good, plain).returncode, 0)
        changed = copy.deepcopy(good)
        changed[1]["task"] = 0xffffffff
        changed[1]["kind"] = "cache_snapshot"
        self.assertEqual(self.run_comparison(good, changed).returncode, 0)

    def test_invalid_events_override_earliest_divergence(self):
        good = event_recording()
        variants = []
        dropped = copy.deepcopy(good)
        del dropped[3]
        variants.append(dropped)
        reordered = copy.deepcopy(good)
        reordered[1], reordered[3] = reordered[3], reordered[1]
        variants.append(reordered)
        variants.append(copy.deepcopy(good[:-1]))
        variants.append(copy.deepcopy(good[:-2] + good[-1:]))
        for key, value in (("seq", True), ("kind", "unknown"), ("task", -1),
                           ("asset", 1 << 32), ("rng_a", 1.0), ("extra", 0)):
            bad = copy.deepcopy(good)
            bad[5][key] = value
            variants.append(bad)
        missing = copy.deepcopy(good)
        del missing[5]["buffer"]
        variants.append(missing)
        for bad in variants:
            with self.subTest(bad=bad):
                bad[2]["values"][0] = 2
                update_hashes(bad[2])
                self.assertEqual(self.run_comparison(good, bad).returncode, 2)

    def test_event_schema_and_footer_are_exact(self):
        good = event_recording()
        for section, key, value in (("events", "version", True), ("events", "kinds", {}),
                                    ("events", "fields", list(reversed(EVENT_WORDS))),
                                    ("events", "scope", ""), ("events", "extra", 0)):
            bad = copy.deepcopy(good)
            bad[0][section][key] = value
            self.assertEqual(self.run_comparison(good, bad).returncode, 2)
        for value in (2, 4, True, -1):
            bad = copy.deepcopy(good)
            bad[-1]["events"] = value
            self.assertEqual(self.run_comparison(good, bad).returncode, 2)
        bad = recording(make_tick())
        bad.insert(1, make_event())
        self.assertEqual(self.run_comparison(good, bad).returncode, 2)

    @unittest.skipUnless(RECORDER, "set SK2_DETERMINISM_RECORDER_TEST to the compiled native recorder fixture")
    def test_native_events_are_context_only(self):
        subprocess.run([RECORDER, "--fixture", str(self.left), "same"], check=True, timeout=10)
        subprocess.run([RECORDER, "--fixture", str(self.right), "events"], check=True, timeout=10)
        result = self.run_paths()
        self.assertEqual(result.returncode, 0, (result.stdout, result.stderr))

    @unittest.skipUnless(RECORDER, "set SK2_DETERMINISM_RECORDER_TEST to the compiled native recorder fixture")
    def test_native_recorder_consumer_contract(self):
        for mode, expected in (("same", 0), ("inputs", 1), ("rng", 1), ("short", 1),
                               ("inactive", 2), ("malformed", 2)):
            with self.subTest(mode=mode):
                for path in (self.left, self.right):
                    if path.exists():
                        path.unlink()
                subprocess.run([RECORDER, "--fixture", str(self.left), "same"], check=True, timeout=10)
                subprocess.run([RECORDER, "--fixture", str(self.right), mode], check=True, timeout=10)
                result = self.run_paths()
                self.assertEqual(result.returncode, expected, (result.stdout, result.stderr))
                if mode in ("inputs", "rng"):
                    self.assertIn(f"subsystem={mode}", result.stdout)


INPUT_HEADER = {"mode": "record", "format": 1, "tape_id": "0123456789abcdef", "start_tick": 0,
                "rom_hash": "rom", "mods_hash": "mods", "initial_save_hash": "save",
                "initial_save_size": 512, "boot": {"descriptive": [1, 2]}}
INPUT_END = {"mode": "record", "tape_hash": "fedcba9876543210", "frames": 4, "consumed": 4,
             "complete": True, "error": ""}


def input_recording(mode="record", *ticks, **changes):
    header = copy.deepcopy(HEADER)
    header["version"] = 3
    header["input"] = {**copy.deepcopy(INPUT_HEADER), "mode": mode}
    header["input"].update(changes.get("header", {}))
    end = {**INPUT_END, "mode": mode, **changes.get("end", {})}
    return [header, *(ticks or (make_tick(),)),
            {"type": "end", "ticks": len(ticks or (1,)), "complete": True, "input": end}]


class InputProvenanceTests(unittest.TestCase):
    setUp = ComparisonTests.setUp
    save = ComparisonTests.save
    run_comparison = ComparisonTests.run_comparison
    run_paths = ComparisonTests.run_paths

    def test_input_record_and_replay_of_same_tape_match_despite_mode_and_boot(self):
        replay = input_recording("replay", header={"boot": {"other": 3}})
        result = self.run_comparison(input_recording("record"), replay)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Input mode difference", result.stderr)

    def test_input_different_tape_identity_is_refused(self):
        for key, value in (("tape_id", "ffffffffffffffff"), ("start_tick", 1),
                           ("initial_save_hash", "other"), ("initial_save_size", 513)):
            with self.subTest(key=key):
                result = self.run_comparison(input_recording(), input_recording("replay", header={key: value}),
                                             "--allow-identity-difference")
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(f"different input tape {key}", result.stderr)

    def test_input_different_result_hash_or_frames_is_refused(self):
        for key, value in (("tape_hash", "0000000000000000"), ("frames", 5)):
            with self.subTest(key=key):
                end = {key: value, **({"consumed": 5} if key == "frames" else {})}
                result = self.run_comparison(input_recording(), input_recording("replay", end=end))
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn("different input tape result", result.stderr)

    def test_input_rom_difference_requires_override(self):
        other = input_recording("replay", header={"rom_hash": "other"})
        self.assertEqual(self.run_comparison(input_recording(), other).returncode, 2)
        self.assertEqual(self.run_comparison(input_recording(), other, "--allow-identity-difference").returncode, 0)

    def test_input_one_sided_provenance_is_refused_unless_overridden(self):
        self.assertEqual(self.run_comparison(input_recording(), recording(make_tick())).returncode, 2)
        self.assertEqual(self.run_comparison(input_recording(), recording(make_tick()),
                                             "--allow-identity-difference").returncode, 0)

    def test_input_partial_incomplete_or_malformed_results_are_invalid(self):
        for end in ({"consumed": 3}, {"complete": False, "error": "stopped"}, {"frames": 0, "consumed": 0},
                    {"mode": "replay"}, {"tape_hash": "XYZ"}, {"error": "late"}):
            with self.subTest(end=end):
                result = self.run_comparison(input_recording(end=end), input_recording())
                self.assertEqual(result.returncode, 2, result.stderr)
        records = input_recording()
        del records[-1]["input"]
        self.assertEqual(self.run_comparison(records, input_recording()).returncode, 2)
        records = input_recording()
        records[-1]["input"]["extra"] = 1
        self.assertEqual(self.run_comparison(records, input_recording()).returncode, 2)

    def test_input_malformed_header_is_invalid(self):
        for change in ({"mode": "live"}, {"format": 2}, {"tape_id": "XYZ"}, {"start_tick": 65536},
                       {"initial_save_size": -1}, {"rom_hash": 7}):
            with self.subTest(change=change):
                result = self.run_comparison(input_recording(header=change), input_recording())
                self.assertEqual(result.returncode, 2, result.stderr)
        records = input_recording()
        del records[0]["input"]
        self.assertEqual(self.run_comparison(records, input_recording()).returncode, 2)

    def test_input_state_difference_still_reports_divergence(self):
        right = input_recording("replay")
        right[1]["values"][5] ^= 1
        update_hashes(right[1])
        result = self.run_comparison(input_recording(), right)
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_input_events_are_optional_in_version_three(self):
        records = event_recording()
        records[0]["version"] = 3
        records[0]["input"] = copy.deepcopy(INPUT_HEADER)
        records[-1]["input"] = copy.deepcopy(INPUT_END)
        self.assertEqual(self.run_comparison(records, copy.deepcopy(records)).returncode, 0)


if __name__ == "__main__":
    unittest.main()
