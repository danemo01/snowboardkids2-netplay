"""Tests of scripts/make-input-tape.py: the per-frame, per-pad authoring tool for SK2 input tapes.

The expected bytes are built here by an independent encoder written from the format description in src/game/input.cpp
(header, 23-byte records, FNV-1a-64 footer); the game's own reader accepts the tool's output in the
`--rollback-session` fixtures of tests/frame_step.cpp, which author their tapes with this tool.
"""

import contextlib
import importlib.util
import io
import json
import struct
import tempfile
import unittest
from pathlib import Path


spec = importlib.util.spec_from_file_location(
    "make_input_tape", Path(__file__).resolve().parents[1] / "scripts" / "make-input-tape.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

IDENTITY = ["--rom-hash", "rom", "--mods-hash", "mods", "--build-hash", "build", "--build-version", "2.0.2+test",
            "--save-hash", "zero-save", "--save-size", "512"]


def fnv(data):
    state = 14695981039346656037
    for byte in data:
        state = ((state ^ byte) * 1099511628211) % (1 << 64)
    return state


def expected_tape(frames, tape_id, start_tick=0, identity=("rom", "mods", "build", "2.0.2+test", "zero-save"), save_size=512):
    """frames: list of (fresh, present, connected, [(buttons, x, y, error)] * 4)."""
    out = b"SK2INPUT" + struct.pack("<IQHI", 1, tape_id, start_tick, save_size)
    for text in identity:
        out += bytes([len(text)]) + text.encode()
    for fresh, present, connected, pads in frames:
        out += bytes([fresh, present, connected])
        for buttons, x, y, error in pads:
            out += struct.pack("<Hbb", buttons, x, y) + bytes([error])
    return out + b"SK2INEND" + struct.pack("<QQ", len(frames), fnv(out))


NEUTRAL = (0, 0, 0, 0)


class MakeInputTape(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def run_tool(self, *arguments):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = tool.main([str(argument) for argument in arguments])
        return code, out.getvalue(), err.getvalue()

    def write(self, name, text):
        path = self.root / name
        path.write_text(text)
        return path

    def test_json_authoring_is_byte_exact_with_four_distinct_pads(self):
        frames = self.write("frames.json", json.dumps({"frames": [
            {"pads": [{"buttons": 0x8000, "x": -128, "y": 127}, {"buttons": 0x4000, "x": 5, "y": -5},
                      {"buttons": 1, "error": 8}, None]},
            {"fresh": False, "present": 11, "connected": 3, "repeat": 2,
             "pads": [{"buttons": 65535}, {"x": 7}, {"y": -9}, {"buttons": 2, "x": 1, "y": 1, "error": 255}]},
            {}]}))
        out = self.root / "out.tape"
        code, stdout, _ = self.run_tool("author", "--output", out, "--frames", frames, *IDENTITY, "--tape-id", 77)
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(stdout)["frames"], 4)
        pads_1 = [(65535, 0, 0, 0), (0, 7, 0, 0), (0, 0, -9, 0), (2, 1, 1, 255)]
        self.assertEqual(out.read_bytes(), expected_tape([
            (0, 15, 15, [(0x8000, -128, 127, 0), (0x4000, 5, -5, 0), (1, 0, 0, 8), NEUTRAL]),  # frame 0: fresh defaults to False
            (0, 11, 3, pads_1), (0, 11, 3, pads_1),
            (1, 15, 15, [NEUTRAL] * 4)], 77))

    def test_a_bare_list_and_the_csv_form_describe_the_same_tape(self):
        as_json = self.write("a.json", json.dumps([{"pads": [{"buttons": 256, "x": 1, "y": 2}, {"buttons": 512, "x": 3, "y": 4}]},
                                                   {"pads": [None, {"buttons": 513}]}]))
        as_csv = self.write("a.csv", "frame,pad,buttons,x,y\n0,0,256,1,2\n0,1,512,3,4\n1,1,513,0,0\n")
        first, second = self.root / "first.tape", self.root / "second.tape"
        self.assertEqual(self.run_tool("author", "--output", first, "--frames", as_json, *IDENTITY, "--tape-id", 9)[0], 0)
        self.assertEqual(self.run_tool("author", "--output", second, "--frames", as_csv, *IDENTITY, "--tape-id", 9)[0], 0)
        self.assertEqual(first.read_bytes(), second.read_bytes())

    def test_csv_hold_repeats_the_previous_frame_and_pad(self):
        csv_path = self.write("hold.csv", "frame,pad,buttons,x,y,error,fresh\n0,0,100,1,1,0,true\n0,2,300,3,3,5,true\n3,0,101,1,1,0,\n")
        out = self.root / "hold.tape"
        self.assertEqual(self.run_tool("author", "--output", out, "--frames", csv_path, *IDENTITY, "--tape-id", 3, "--hold")[0], 0)
        _, _, _, frames = tool.parse_tape(out.read_bytes())
        self.assertEqual([frame["pads"][0][0] for frame in frames], [100, 100, 100, 101])
        self.assertEqual([frame["pads"][2] for frame in frames], [(300, 3, 3, 5)] * 4)  # a pad with no row keeps its value
        self.assertEqual([frame["fresh"] for frame in frames], [True, True, True, True])  # explicit on frame 0, default after
        # without --hold a frame with no rows is an error, and a pad with no row is neutral
        self.assertEqual(self.run_tool("author", "--output", self.root / "x.tape", "--frames", csv_path, *IDENTITY)[0], 2)
        self.assertFalse((self.root / "x.tape").exists())
        dense = self.write("dense.csv", "frame,pad,buttons,x,y\n0,0,1,0,0\n0,3,4,0,0\n1,0,2,0,0\n")
        self.assertEqual(self.run_tool("author", "--output", self.root / "d.tape", "--frames", dense, *IDENTITY)[0], 0)
        _, _, _, frames = tool.parse_tape((self.root / "d.tape").read_bytes())
        self.assertEqual([frame["pads"] for frame in frames], [[(1, 0, 0, 0), NEUTRAL, NEUTRAL, (4, 0, 0, 0)],
                                                                 [(2, 0, 0, 0), NEUTRAL, NEUTRAL, NEUTRAL]])

    def test_identity_and_start_tick_come_from_a_recorded_tape(self):
        base = self.root / "recorded.tape"
        base.write_bytes(expected_tape([(0, 15, 15, [NEUTRAL] * 4)], 5, start_tick=3, identity=("R", "M", "B", "V", "S"), save_size=1024))
        frames = self.write("f.json", json.dumps([{"pads": [{"buttons": 1}]}]))
        out = self.root / "out.tape"
        self.assertEqual(self.run_tool("author", "--output", out, "--frames", frames, "--identity-from", base, "--tape-id", 6)[0], 0)
        self.assertEqual(out.read_bytes(), expected_tape([(0, 15, 15, [(1, 0, 0, 0), NEUTRAL, NEUTRAL, NEUTRAL])], 6, start_tick=3,
                                                         identity=("R", "M", "B", "V", "S"), save_size=1024))
        other = self.root / "other.tape"
        self.assertEqual(self.run_tool("author", "--output", other, "--frames", frames, "--identity-from", base, "--start-tick", 0)[0], 0)
        self.assertEqual(tool.parse_tape(other.read_bytes())[2], 0)
        # without --identity-from every identity field is required
        code, _, err = self.run_tool("author", "--output", self.root / "n.tape", "--frames", frames, "--rom-hash", "r")
        self.assertEqual(code, 2)
        self.assertIn("--mods-hash", err)
        self.assertFalse((self.root / "n.tape").exists())

    def test_every_malformed_description_is_refused_and_writes_nothing(self):
        bad_json = [
            "not json", "[]", "{}", '{"frames": []}', '{"frames": 3}', "[1]", '[{"pads": 3}]', '[{"pads": [null, null, null, null, null]}]',
            '[{"pads": [{"buttons": 65536}]}]', '[{"pads": [{"buttons": -1}]}]', '[{"pads": [{"x": 128}]}]', '[{"pads": [{"y": -129}]}]',
            '[{"pads": [{"error": 256}]}]', '[{"pads": [{"buttons": 1.5}]}]', '[{"pads": [{"buttons": true}]}]',
            '[{"pads": [{"turbo": 1}]}]', '[{"pads": ["x"]}]', '[{"present": 16}]', '[{"connected": -1}]', '[{"fresh": 1}]',
            '[{"repeat": 0}]', '[{"repeat": "2"}]', '[{"speed": 2}]']
        for number, text in enumerate(bad_json):
            with self.subTest(text=text):
                frames = self.write(f"bad{number}.json", text)
                out = self.root / f"bad{number}.tape"
                self.assertEqual(self.run_tool("author", "--output", out, "--frames", frames, *IDENTITY)[0], 2)
                self.assertFalse(out.exists())
        bad_csv = ["", "frame,pad,buttons,x\n0,0,1,1\n", "frame,pad,buttons,x,y,turbo\n0,0,1,1,1,1\n", "frame,pad,buttons,x,y\n0,4,1,1,1\n",
                   "frame,pad,buttons,x,y\n-1,0,1,1,1\n", "frame,pad,buttons,x,y\n0,0,70000,1,1\n", "frame,pad,buttons,x,y\n0,0,1,200,1\n",
                   "frame,pad,buttons,x,y\n0,0,1,1,1\n0,0,2,1,1\n", "frame,pad,buttons,x,y\n0,0,1,1,1\n2,0,1,1,1\n",
                   "frame,pad,buttons,x,y,fresh\n0,0,1,1,1,true\n0,1,1,1,1,false\n", "frame,pad,buttons,x,y,present\n0,0,1,1,1,16\n",
                   "frame,pad,buttons,x,y\nzero,0,1,1,1\n", "frame,pad,buttons,x,y,fresh\n0,0,1,1,1,maybe\n"]
        for number, text in enumerate(bad_csv):
            with self.subTest(csv=text):
                frames = self.write(f"bad{number}.csv", text)
                out = self.root / f"badc{number}.tape"
                self.assertEqual(self.run_tool("author", "--output", out, "--frames", frames, *IDENTITY)[0], 2)
                self.assertFalse(out.exists())

    def test_header_fields_are_validated(self):
        frames = self.write("f.json", json.dumps([{}]))
        for override in (["--rom-hash", "x" * 256], ["--rom-hash", "tab\there"], ["--build-version", "caf\u00e9"], ["--save-size", 1 << 32],
                         ["--start-tick", 65536], ["--tape-id", 0]):
            with self.subTest(override=override):
                arguments = [*IDENTITY, *override]  # later options win in argparse
                code, _, _ = self.run_tool("author", "--output", self.root / "h.tape", "--frames", frames, *arguments)
                self.assertEqual(code, 2)
                self.assertFalse((self.root / "h.tape").exists())

    def test_an_existing_output_is_never_overwritten(self):
        frames = self.write("f.json", json.dumps([{}]))
        out = self.root / "keep.tape"
        out.write_bytes(b"precious")
        code, _, err = self.run_tool("author", "--output", out, "--frames", frames, *IDENTITY)
        self.assertEqual(code, 2)
        self.assertIn("already exists", err)
        self.assertEqual(out.read_bytes(), b"precious")

    def test_length_extends_by_holding_the_last_frame_and_truncate_is_explicit(self):
        frames = self.write("f.json", json.dumps([{"pads": [{"buttons": 1}]}, {"pads": [{"buttons": 2}]}]))
        out = self.root / "l.tape"
        self.assertEqual(self.run_tool("author", "--output", out, "--frames", frames, *IDENTITY, "--length", 5)[0], 0)
        self.assertEqual([frame["pads"][0][0] for frame in tool.parse_tape(out.read_bytes())[3]], [1, 2, 2, 2, 2])
        self.assertEqual(self.run_tool("author", "--output", self.root / "t.tape", "--frames", frames, *IDENTITY, "--length", 1)[0], 2)
        self.assertEqual(self.run_tool("author", "--output", self.root / "t.tape", "--frames", frames, *IDENTITY, "--length", 1, "--truncate")[0], 0)
        self.assertEqual(len(tool.parse_tape((self.root / "t.tape").read_bytes())[3]), 1)

    def test_dump_is_the_inverse_of_author(self):
        frames = self.write("f.json", json.dumps([
            {"pads": [{"buttons": 3, "x": 4, "y": 5, "error": 6}, {"buttons": 7}, None, {"y": -1}]},
            {"fresh": True, "present": 5, "connected": 5, "repeat": 3, "pads": [{"x": 1}]}]))
        first = self.root / "a.tape"
        self.assertEqual(self.run_tool("author", "--output", first, "--frames", frames, *IDENTITY, "--tape-id", 11, "--start-tick", 2)[0], 0)
        code, text, _ = self.run_tool("dump", first)
        self.assertEqual(code, 0)
        document = json.loads(text)
        self.assertEqual(document["start_tick"], 2)
        self.assertEqual(document["tape_id"], 11)
        self.assertEqual(document["identity"]["save_size"], 512)
        self.assertEqual(len(document["frames"]), 4)
        again = self.root / "b.tape"
        redo = self.write("again.json", json.dumps(document["frames"]))
        self.assertEqual(self.run_tool("author", "--output", again, "--frames", redo, *IDENTITY, "--tape-id", 11, "--start-tick", 2)[0], 0)
        self.assertEqual(first.read_bytes(), again.read_bytes())
        dumped = self.root / "dump.json"
        self.assertEqual(self.run_tool("dump", first, "--output", dumped)[0], 0)
        self.assertEqual(json.loads(dumped.read_text()), document)
        self.assertEqual(self.run_tool("dump", first, "--output", dumped)[0], 2)  # never overwritten

    def test_a_corrupt_tape_is_refused_by_dump_and_as_an_identity_source(self):
        good = expected_tape([(0, 15, 15, [NEUTRAL] * 4)], 5)
        frames = self.write("f.json", json.dumps([{}]))
        footer = good.index(b"SK2INEND")
        corrupt = {
            "magic": b"SK2INPUX" + good[8:],
            "version": good[:8] + struct.pack("<I", 2) + good[12:],
            "footer hash": good[:-1] + bytes([good[-1] ^ 1]),
            "record byte": good[:footer - 5] + bytes([good[footer - 5] ^ 1]) + good[footer - 4:],
            "truncated": good[:-9],
            "empty": b"",
            "no ticks": expected_tape([], 5),
            "malformed record": good[:footer - 23] + bytes([2]) + good[footer - 22:],
        }
        for name, data in corrupt.items():
            with self.subTest(name=name):
                path = self.root / (name.replace(" ", "_") + ".tape")
                path.write_bytes(data)
                self.assertEqual(self.run_tool("dump", path)[0], 2)
                self.assertEqual(self.run_tool("author", "--output", self.root / "o.tape", "--frames", frames, "--identity-from", path)[0], 2)
                self.assertFalse((self.root / "o.tape").exists())

    def test_the_limits_of_the_format_hold(self):
        frames = self.write("f.json", json.dumps([{"repeat": 10}, {"repeat": 2_917_770}]))  # one record over 64 MiB: refused unexpanded
        self.assertEqual(self.run_tool("author", "--output", self.root / "big.tape", "--frames", frames, *IDENTITY)[0], 2)
        self.assertFalse((self.root / "big.tape").exists())
        frames = self.write("many.json", json.dumps([{"repeat": 5000}]))
        out = self.root / "many.tape"
        self.assertEqual(self.run_tool("author", "--output", out, "--frames", frames, *IDENTITY)[0], 0)
        self.assertEqual(len(tool.parse_tape(out.read_bytes())[3]), 5000)


if __name__ == "__main__":
    unittest.main()
