"""Synthetic fixtures for scripts/compare-restore.py: checkpoint trace, site-audit and determinism-log inputs.

Every file is built here; none comes from the game. Outputs are checked by exit status and key fields."""

import copy
import importlib.util
import io
import json
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
import tempfile
import unittest

import test_audit_determinism as audits
import test_compare_determinism as legacy


spec = importlib.util.spec_from_file_location(
    "compare_restore", Path(__file__).resolve().parents[1] / "scripts" / "compare-restore.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)


def h(value):
    return f"{value & ((1 << 64) - 1):016x}"


def frontier(completed, rdram=None, chunk=None, domains=None, park=None, vis=None):
    """A deterministic function of COMPLETED unless a field is overridden."""
    chunks = [h(5000 + index) for index in range(128)]
    if chunk is not None:
        chunks[chunk] = h(7)
    return {"type": "frontier", "completed": completed, "logical_vis": completed if vis is None else vis,
            "rdram_hash": h(completed * 17 if rdram is None else rdram), "chunks": chunks,
            "domains": domains or {"frame_step": h(completed), "audio": h(completed * 3)},
            "park_digest": h(completed * 5 if park is None else park)}


def marker(event, completed, vis=None):
    return {"type": "marker", "event": event, "completed": completed,
            "logical_vis": completed if vis is None else vis}


def trace_records(items):
    frontiers = sum(item["type"] == "frontier" for item in items)
    return [*items, {"type": "end", "frontiers": frontiers, "markers": len(items) - frontiers}]


def standard(first=(11, 12, 13), second=(10, 11, 12, 13), base=10):
    """pre frontier, checkpoint at BASE, pass A, restore, pass B (starting with the restored frontier)."""
    return [frontier(base), marker("checkpoint", base), *map(frontier, first), marker("restore", 13),
            *map(frontier, second)]


def settle(completed, seq=0, site="80070A00", main_tick=0):
    thread = {"id": 3, "os_thread": 1, "kind": "recv", "queue": 16, "args": [16, 0, 1], "site": 0x80070A00,
              "site_id": site, "deep": False, "verified": True}
    idle = {"id": 1, "os_thread": 2, "kind": "running", "queue": None, "args": None, "site": None,
            "site_id": "running", "deep": False, "verified": None}
    return {"type": "settle", "seq": seq, "admitted": completed, "completed": completed, "logical_vis": completed,
            "logical_ticks": completed * 781250, "main_tick": main_tick, "run_queue_empty": True,
            "ingress_empty": True, "polling_zero": True, "tasks_pending_zero": True, "threads": [idle, thread]}


def site_records(items, version=2):
    """ITEMS: settle dicts or markers; seq is assigned in order."""
    records, seq = [], 0
    for item in items:
        if item["type"] == "settle":
            item = {**item, "seq": seq}
            seq += 1
        records.append(item)
    header = {"type": "header", "format": "sk2-site-audit", "version": version, "policy": "idle-frontier-v1",
              "tick_vram": 0x8009ADE0}
    return [header, *records, {"type": "end", "settles": seq, "records": seq, "error": ""}]


def standard_site(**changes):
    items = [settle(10), marker("checkpoint", 10), settle(11), settle(12), settle(13), marker("restore", 13),
             settle(10), settle(11), settle(12), settle(13)]
    return items


FRAME = 7  # records written per frame by Log.frame()


class Log:
    """A version 6 determinism log built like the runtime writes it. With REWIND (default, the current runtime) a restore
    rewinds the run-local counters (request, os_call, tick ordinal) to their values at the checkpoint, so pass B repeats
    pass A's absolute values; with rewind=False (builds that predate rewinding) they keep counting and pass B's values
    differ from pass A's by a constant offset per counter. Correlation and drain are never rewound. One frame is d_vi, d_guest, input_before, input_after, d_sp, tick, d_pi and is
    followed by the frontier record that ends its slice. d_guest and d_pi are two sources of one guest thread, so they
    share one request counter; d_vi is a canonical (Vi) source."""

    def __init__(self, rewind=True):
        self.rewind, self.snapshot = rewind, None
        self.items, self.marks = [], []
        self.clock, self.checkpoint_at = 0, None
        self.requests, self.os_calls = {}, {}
        self.serial = self.drain = self.ticks = 0
        self.frontier()

    def count(self, table, key):
        table[key] = table.get(key, 0) + 1
        return table[key]

    def send(self, frame, phase, source, role, thread, consumer, **changes):
        self.serial += 1
        self.drain += 1
        key = ("source", source) if source in (0, 3, 4) else (role, thread)
        record = audits.delivery(frame, phase, self.serial, source=source, producer_role=role,
                                 producer_thread=thread, producer_generation=1, consumer_thread=consumer,
                                 request=self.count(self.requests, key), os_call=self.count(self.os_calls, consumer),
                                 drain=self.drain, message=0x1000 + 16 * frame + source)
        record.update(changes)
        return record

    def vi(self, frame):
        return self.send(frame, "pre_input", 4, 1, 0, 3)

    def guest(self, frame):
        return self.send(frame, "pre_input", 255, 5, 6, 4)

    def sp(self, frame):
        return self.send(frame, "post_input", 1, 2, 0, 3)

    def pi(self, frame):
        return self.send(frame, "post_input", 5, 5, 6, 4)

    def tick(self, frame):
        tick = legacy.make_tick(tick=self.ticks)
        self.ticks += 1
        tick.update(frame=frame, phase="post_input", global_tick=(frame + 1) & 0xFFFF)
        tick["values"][0] = frame
        return legacy.update_hashes(tick)

    def frame(self, frame):
        self.drain += 3  # empty idle polls while paused: logged, never compared
        return [self.vi(frame), self.guest(frame), audits.boundary(frame, "pre_input"),
                audits.boundary(frame, "post_input"), self.sp(frame), self.tick(frame), self.pi(frame)]

    def mark(self, kind, completed):
        self.items.append({"type": kind, "completed": completed, "logical_vis": completed})

    def frontier(self):
        self.mark("frontier", self.clock)

    def run(self, frames):
        for _ in range(frames):
            self.items.extend(self.frame(self.clock))
            self.clock += 1
            self.frontier()
        return self

    def partial(self, records=FRAME):
        """The first RECORDS records of the next frame, not closed by a frontier record."""
        self.items.extend(self.frame(self.clock)[:records])
        return self

    def checkpoint(self, frontier_after=False):
        self.mark("checkpoint", self.clock)
        if frontier_after:
            self.frontier()
        self.checkpoint_at = self.clock
        self.snapshot = (dict(self.requests), dict(self.os_calls), self.ticks)
        self.marks.append(("checkpoint", self.clock))
        return self

    def restore(self, replay=False):
        self.clock = self.checkpoint_at
        if self.rewind:
            self.requests, self.os_calls, self.ticks = dict(self.snapshot[0]), dict(self.snapshot[1]), self.snapshot[2]
        self.mark("restore", self.clock)
        self.frontier()
        self.marks.append(("restore", self.clock))
        if replay:  # a message of the abandoned branch's last pre-checkpoint frame delivered again
            self.items.append(self.pi(self.clock - 1))
        return self

    def finish(self, hook=None, version=6):
        items = copy.deepcopy(self.items)
        if hook:
            hook(items)
        seq, digest, counts = 0, audits.FNV_BASIS, {"input_before": 0, "input_after": 0, "delivery": 0}
        for item in items:
            if item["type"] in counts:
                item["seq"] = seq
                seq += 1
                counts[item["type"]] += 1
                for byte in audits.line(item).encode():
                    digest = ((digest ^ byte) * 1099511628211) % (1 << 64)
        header = copy.deepcopy(legacy.HEADER)
        header["version"] = version
        header["audits"] = {"version": 1, "clock": audits.module.AUDIT_CLOCK, "scope": audits.module.AUDIT_SCOPE,
                            "input_fields": list(audits.module.AUDIT_INPUT_FIELDS),
                            "delivery_fields": list(audits.module.AUDIT_DELIVERY_FIELDS)}
        end = {"type": "end", "ticks": sum(item["type"] == "tick" for item in items), "complete": True,
               "audits": {"records": seq, "input_before": counts["input_before"], "input_after": counts["input_after"],
                          "deliveries": counts["delivery"], "hash": f"fnv1a64:{digest:016x}", "overflow": False,
                          "clock_errors": 0}}
        return [header, *items, end]

    def trace(self):
        """A checkpoint trace whose markers agree with the log's."""
        items = []
        for event, completed in self.marks:
            if event == "checkpoint":
                items += [marker("checkpoint", completed), frontier(completed + 1)]
            else:
                items += [marker("restore", completed), frontier(completed), frontier(completed + 1)]
        return items


def scenario(a=3, b=3, before=3, rewind=True, **options):
    """Checkpoint after BEFORE frames, pass A of A frames, then one restore (and pass B) per entry of B."""
    log = Log(rewind).run(before).checkpoint(**{key: options.pop(key) for key in ("frontier_after",) if key in options})
    log.run(a)
    for frames in (b if isinstance(b, tuple) else (b,)):
        log.restore(**options)
        log.run(frames)
    return log


def pass_slice(items, event, nth, index, frontier_after=False):
    """(start, end) item indexes of slice INDEX of the pass after the NTH marker of EVENT (full frames only)."""
    marks = [i for i, item in enumerate(items) if item["type"] == event]
    start = marks[nth] + (2 if event == "restore" or frontier_after else 1) + (FRAME + 1) * index
    return start, start + FRAME


def direct(items, shift=False):
    """compare_determinism on in-memory records: (exit code, output)."""
    groups, _ = tool.split_passes(copy.deepcopy(items), "memory")
    out = io.StringIO()
    try:
        with redirect_stdout(out):
            _, failed = tool.compare_determinism(groups, "memory", shift)
    except tool.Invalid as error:
        return 2, f"{out.getvalue()}{error}"
    return failed, out.getvalue()


class RestoreComparison(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def write(self, name, records):
        path = self.root / name
        if isinstance(records, (str, bytes)):
            path.write_bytes(records if isinstance(records, bytes) else records.encode())
        else:
            path.write_text("".join(json.dumps(record, separators=(",", ":")) + "\n" for record in records),
                            encoding="utf-8")
        return str(path)

    def run_tool(self, records, *options):
        path = self.write("trace.ndjson", trace_records(records) if isinstance(records, list) else records)
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = tool.main([path, *options])
        return code, out.getvalue(), err.getvalue()

    def test_valid_round_trip_matches(self):
        code, out, err = self.run_tool(standard())
        self.assertEqual((code, err), (0, ""), out)
        self.assertIn("MATCH: 4 frontiers", out)
        self.assertIn("not proof of full determinism", out)

    def test_restored_frontier_is_optional(self):
        code, out, _ = self.run_tool(standard(second=(11, 12, 13)))
        self.assertEqual(code, 0, out)
        self.assertIn("MATCH: 3 frontiers", out)

    def test_restored_frontier_must_equal_the_checkpoint_frontier(self):
        records = standard()
        records[5 + 1 + 0] = frontier(10, park=99)
        code, out, _ = self.run_tool(records)
        self.assertEqual(code, 1)
        self.assertIn("frontier=0 completed=10 field=park_digest", out)

    def test_rdram_difference_reports_the_first_chunk(self):
        records = standard()
        records[-2] = frontier(12, rdram=1, chunk=5)
        code, out, _ = self.run_tool(records)
        self.assertEqual(code, 1)
        for expected in ("pass=B1", "frontier=2", "completed=12", "field=rdram_hash", "index 5", "0x80050000"):
            self.assertIn(expected, out)

    def test_rdram_difference_outside_the_chunks_and_chunk_only_difference(self):
        records = standard()
        records[-1] = frontier(13, rdram=1)
        code, out, _ = self.run_tool(records)
        self.assertEqual(code, 1)
        self.assertIn("outside the chunked range", out)
        records = standard()
        records[-1] = frontier(13, chunk=9)
        code, out, _ = self.run_tool(records)
        self.assertEqual(code, 1)
        self.assertIn("field=chunks[9]", out)

    def test_domain_digest_difference_names_the_domain(self):
        records = standard()
        records[-3] = frontier(11, domains={"frame_step": h(11), "audio": h(1)})
        code, out, _ = self.run_tool(records)
        self.assertEqual(code, 1)
        self.assertIn("field=domains.audio", out)
        records[-3] = frontier(11, domains={"frame_step": h(11)})
        code, out, _ = self.run_tool(records)
        self.assertEqual(code, 1)
        self.assertIn("field=domains\n", out)

    def test_park_digest_and_counters_differ(self):
        records = standard()
        records[-1] = frontier(13, park=1)
        self.assertIn("field=park_digest", self.run_tool(records)[1])
        records = standard()
        records[-1] = frontier(13, vis=99)
        self.assertIn("field=logical_vis", self.run_tool(records)[1])
        records = standard(second=(11, 12, 14))
        self.assertIn("field=completed", self.run_tool(records)[1])

    def test_shorter_second_pass_is_a_prefix_match_and_longer_is_informational(self):
        code, out, _ = self.run_tool(standard(second=(10, 11)))
        self.assertEqual(code, 0, out)
        self.assertIn("MATCH: 2 frontiers", out)
        code, out, _ = self.run_tool(standard(second=(10, 11, 12, 13, 14, 15)))
        self.assertEqual(code, 0, out)
        self.assertIn("2 unreferenced extra frontiers", out)
        self.assertIn("MATCH: 4 frontiers", out)

    def test_restore_without_second_pass_frontiers_has_only_the_restored_frontier(self):
        code, out, _ = self.run_tool(standard(second=(10,)))
        self.assertEqual(code, 0, out)
        self.assertIn("MATCH: 1 frontiers", out)
        code, out, err = self.run_tool(standard(second=()))
        self.assertEqual(code, 2)
        self.assertIn("nothing to compare", err)

    def test_multiple_restores_from_one_checkpoint_and_several_groups(self):
        records = [*standard(), marker("restore", 13), *map(frontier, (10, 11, 12))]
        code, out, _ = self.run_tool(records)
        self.assertEqual(code, 0, out)
        self.assertIn("1 checkpoint group(s) and 2 restore pass(es)", out)
        records[-1] = frontier(12, park=3)
        code, out, _ = self.run_tool(records)
        self.assertEqual(code, 1)
        self.assertIn("pass=B2", out)
        two_groups = [*standard(), marker("checkpoint", 13), *map(frontier, (14, 15)), marker("restore", 15),
                      *map(frontier, (13, 14, 15))]
        code, out, _ = self.run_tool(two_groups)
        self.assertEqual(code, 0, out)
        self.assertIn("2 checkpoint group(s)", out)

    def test_trace_without_a_restore_marker_has_nothing_to_compare(self):
        code, _, err = self.run_tool([frontier(10), marker("checkpoint", 10), frontier(11)])
        self.assertEqual(code, 2)
        self.assertIn("no restore marker", err)

    def test_invalid_traces_are_exit_two(self):
        good = trace_records(standard())
        text = "".join(json.dumps(record) + "\n" for record in good)

        def variant(label, records):
            with self.subTest(label):
                self.assertEqual(self.run_tool(records)[0], 2, label)

        variant("truncated line", text[:-10])
        variant("missing footer", text.rsplit("\n", 2)[0] + "\n")
        variant("no footer line terminator", text.rstrip("\n"))
        variant("empty", "")
        variant("trailing data", text + text.splitlines()[0] + "\n")
        variant("crlf", text.replace("\n", "\r\n"))
        variant("duplicate key", text.replace('{"type": "frontier"', '{"type": "frontier", "type": "frontier"', 1))
        variant("not json", text + "x\n")
        variant("invalid utf-8", b"\xff\xfe\n")
        variant("nan", text.replace('"completed": 11', '"completed": NaN', 1))
        for label, change in (
                ("extra key", lambda f: f.update(extra=1)),
                ("missing key", lambda f: f.pop("park_digest")),
                ("127 chunks", lambda f: f["chunks"].pop()),
                ("129 chunks", lambda f: f["chunks"].append(h(1))),
                ("uppercase hex", lambda f: f.update(rdram_hash="A" * 16)),
                ("short hex", lambda f: f.update(park_digest="abc")),
                ("bad domain digest", lambda f: f["domains"].update(audio="zz")),
                ("bad domain name", lambda f: f["domains"].update({"1x": h(1)})),
                ("bool completed", lambda f: f.update(completed=True)),
                ("negative vis", lambda f: f.update(logical_vis=-1)),
                ("oversized", lambda f: f.update(completed=1 << 64)),
                ("domains not object", lambda f: f.update(domains=[]))):
            records = copy.deepcopy(good)
            change(records[2])
            variant(label, records)
        records = copy.deepcopy(good)
        records[1]["extra"] = 1
        variant("marker extra key", records)
        records = copy.deepcopy(good)
        records[1]["event"] = "save"
        variant("unknown marker event", records)
        records = copy.deepcopy(good)
        records[-1]["frontiers"] += 1
        variant("footer count", records)
        records = copy.deepcopy(good)
        records[-1]["extra"] = 1
        variant("footer extra key", records)
        records = copy.deepcopy(good)
        records[0]["type"] = "other"
        variant("unknown record", records)

    def test_completed_must_increase_within_a_segment_and_follow_markers(self):
        for label, records in (
                ("equal in pass A", standard(first=(11, 11, 13))),
                ("decreasing in pass A", standard(first=(12, 11, 13))),
                ("decreasing in pass B", standard(second=(10, 12, 11))),
                ("A not after the checkpoint frontier", standard(first=(10, 11, 12))),
                ("B before the checkpoint frontier", standard(second=(9, 10, 11)))):
            with self.subTest(label):
                code, _, err = self.run_tool(records)
                self.assertEqual(code, 2, label)
                self.assertIn("completed", err)
        self.assertEqual(self.run_tool([marker("restore", 1), frontier(1)])[0], 2)
        self.assertEqual(self.run_tool([frontier(2), frontier(1), marker("checkpoint", 1), marker("restore", 1)])[0], 2)

    def test_missing_file_is_exit_two(self):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            self.assertEqual(tool.main([str(self.root / "absent")]), 2)

    def test_site_audit_round_trip_and_differences(self):
        site = self.write("site.ndjson", site_records(standard_site()))
        code, out, err = self.run_tool(standard(), "--site-audit", site)
        self.assertEqual(code, 0, out + err)
        self.assertIn("4 site-audit settle lines", out)
        items = standard_site()
        items[-1] = settle(13, site="80070A40")
        site = self.write("site.ndjson", site_records(items))
        code, out, _ = self.run_tool(standard(), "--site-audit", site)
        self.assertEqual(code, 1)
        self.assertIn("source=site-audit", out)
        self.assertIn("field=threads[1].site_id", out)
        items = standard_site()
        items[-2] = settle(12, main_tick=4)
        site = self.write("site.ndjson", site_records(items))
        code, out, _ = self.run_tool(standard(), "--site-audit", site)
        self.assertEqual(code, 1)
        self.assertIn("field=main_tick", out)

    def test_site_audit_markers_must_agree_and_file_must_be_valid(self):
        items = standard_site()
        items[5] = marker("restore", 12)
        site = self.write("site.ndjson", site_records(items))
        self.assertEqual(self.run_tool(standard(), "--site-audit", site)[0], 2)
        site = self.write("site.ndjson", site_records(standard_site(), version=1))
        self.assertEqual(self.run_tool(standard(), "--site-audit", site)[0], 2)
        text = "".join(json.dumps(record) + "\n" for record in site_records(standard_site()))
        for label, broken in (("no footer", text.rsplit("\n", 2)[0] + "\n"), ("truncated", text[:-8]),
                              ("trailing", text + text.splitlines()[0] + "\n")):
            with self.subTest(label):
                site = self.write("site.ndjson", broken)
                self.assertEqual(self.run_tool(standard(), "--site-audit", site)[0], 2)

    def verdict(self, log, hook=None, *options, trace=None, version=6):
        det = self.write("det.ndjson", log.finish(hook, version))
        return self.run_tool(log.trace() if trace is None else trace, "--determinism", det, *options)

    def expect(self, log, code, *needles, hook=None, trace=None, options=()):
        result, out, err = self.verdict(log, hook, *options, trace=trace)
        self.assertEqual(result, code, out + err)
        for needle in needles:
            self.assertIn(needle, out + err)
        return out

    def test_determinism_rewound_counters_match_by_value(self):
        out = self.expect(scenario(), 0, "MATCH: 1 frontiers", "21 determinism records",
                          "request/os_call/tick/race counters equal by value")
        self.assertNotIn("counter offsets", out)
        self.assertNotIn("WEAKER", out)

    def test_determinism_summary_names_the_lenient_mode(self):
        out = self.expect(scenario(rewind=False), 0, "request/os_call/tick counter offsets single-valued",
                          "WEAKER CHECK: uniform counter shifts accepted (--allow-counter-shift)",
                          options=("--allow-counter-shift",))
        self.assertNotIn("equal by value", out)

    def test_determinism_strict_rejects_a_non_rewinding_log(self):
        out = self.expect(scenario(rewind=False), 1, "First observed divergence", "slice=0", "field=",
                          "predate counter rewinding", "--allow-counter-shift")
        self.assertNotIn("MATCH", out)

    def test_determinism_strict_rejects_uniform_counter_shifts(self):
        def request(items):
            for item in items[pass_slice(items, "restore", 0, 0)[0]:]:
                if item["type"] == "delivery" and item["source"] == 5:
                    item["request"] += 5
        self.expect(scenario(), 1, "field=request", "request[producer role 5 thread 6 generation 1]",
                    "expected to rewind the run-local counters", "slice=0", hook=request)

        def os_call(items):
            for item in items[pass_slice(items, "restore", 0, 0)[0]:]:
                if item["type"] == "delivery" and item["consumer_thread"] == 3:
                    item["os_call"] += 5
        self.expect(scenario(), 1, "field=os_call", "os_call[consumer thread 3 generation 1]", hook=os_call)

        def tick(items):  # a restored branch may restart the ordinal lower (the reader accepts it), never differ
            for item in items[pass_slice(items, "restore", 0, 0)[0]:]:
                if item["type"] == "tick":
                    item["tick"] -= 3
        self.expect(scenario(), 1, "field=tick", "tick[race 0]", hook=tick)

        def race(items):  # pass A in race 1, the restored pass B repeats the checkpoint's race 0
            start = pass_slice(items, "restore", 0, 0)[0]
            for item in items[:start]:
                if item["type"] == "tick" and item["tick"] >= 3:
                    item["race"], item["tick"] = 1, item["tick"] - 3
        self.expect(scenario(), 1, "field=race", "counter race", hook=race)

    def test_determinism_strict_rejects_a_single_record_difference(self):
        def one(items):
            start, _ = pass_slice(items, "restore", 0, 1)
            items[start]["request"] += 2
        self.expect(scenario(), 1, "field=request", "request[source 4]", "slice=1", hook=one)

    def test_determinism_multi_pass_match_with_offsets(self):
        out = self.expect(scenario(rewind=False), 0, "MATCH: 1 frontiers", "21 determinism records", "1 restore pass(es)",
                          "3 slices and 21 records compared", "request[source 4]=+3",
                          "request[producer role 5 thread 6 generation 1]=+6", "os_call[consumer thread 3 generation 1]=+6",
                          "tick[race 0]=+3", "not proof of full determinism", options=("--allow-counter-shift",))
        self.assertIn("pass A 0 extra slices, 0 records in total (0 in the unterminated tail)", out)

    def test_determinism_two_restores_from_one_checkpoint(self):
        out = self.expect(scenario(b=(3, 3), rewind=False), 0, "2 restore pass(es)", "42 determinism records",
                          options=("--allow-counter-shift",))
        self.assertIn("request[source 4]=+3", out)   # B1: pass A created three VI messages
        self.assertIn("request[source 4]=+6", out)   # B2: B1 created three more

    def test_determinism_lengths_may_differ_beyond_the_common_slices(self):
        out = self.expect(scenario(a=3, b=5), 0, "3 slices and 21 records compared")
        self.assertIn("pass B1 2 extra slices, 14 records in total", out)
        out = self.expect(scenario(a=5, b=3), 0, "3 slices and 21 records compared")
        self.assertIn("pass A 2 extra slices, 14 records in total", out)

    def test_determinism_unterminated_tails_are_reported_not_compared(self):
        a_tail = Log().run(3).checkpoint().run(3).partial()      # pass A ends in a full frame without frontier
        a_tail.restore().run(3)
        out = self.expect(a_tail, 0, "3 slices and 21 records compared")
        self.assertIn("pass A 0 extra slices, 7 records in total (7 in the unterminated tail)", out)
        b_tail = Log().run(3).checkpoint().run(3).restore().run(3).partial(2)
        out = self.expect(b_tail, 0, "3 slices and 21 records compared")
        self.assertIn("2 records in total (2 in the unterminated tail)", out)

    def test_determinism_checkpoint_taken_right_after_a_restore(self):
        log = Log().run(3).checkpoint().run(3).restore().checkpoint().run(3).restore().run(3)
        out = self.expect(log, 0, "2 checkpoint group(s) and 2 restore pass(es)", "21 determinism records")
        self.assertIn("pass B1 of checkpoint group 1 at completed=3: empty", out)

    def test_determinism_frontier_record_directly_after_the_checkpoint_is_the_origin(self):
        self.expect(scenario(frontier_after=True), 0, "21 determinism records")
        self.expect(Log().run(3).checkpoint(frontier_after=True).run(3).restore().run(3), 0, "21 determinism records")

    def test_determinism_empty_pass_is_informational(self):
        out = self.expect(scenario(b=(0, 3)), 0, "2 restore pass(es)", "21 determinism records")
        self.assertIn("pass B1 of checkpoint group 1 at completed=3: empty", out)

    def test_determinism_ce1_missing_head_of_pass_b(self):
        out = self.expect(scenario(), 1, "source=determinism pass=B1 slice=0 frontier_completed=4 record=0",
                          hook=lambda items: items.pop(pass_slice(items, "restore", 0, 0)[0]))
        self.assertIn("LEFT  (pass A)", out)
        def cut(keep):
            def hook(items):
                start = pass_slice(items, "restore", 0, 0)[0]
                del items[start:start + keep]
            return hook
        self.expect(scenario(), 1, "slice=0", hook=cut(2))  # drop d_vi and d_guest: B starts at input_before
        # a whole first slice: B's slice 0 is empty against A's seven records
        self.expect(scenario(), 1, "field=record count", hook=cut(FRAME))

        def first_slice_and_pre_input(items):
            start, end = pass_slice(items, "restore", 0, 0)
            del items[end + 1:end + 3]   # the next frame's two pre_input deliveries
            del items[start:end]
        self.expect(scenario(), 1, "slice=0", hook=first_slice_and_pre_input)

    def test_determinism_ce1b_missing_head_in_memory(self):
        for drop in (1, 3):
            with self.subTest(drop=drop):
                items = copy.deepcopy(scenario().items)
                start, _ = pass_slice(items, "restore", 0, 0)
                del items[start:start + drop]
                code, out = direct(items)
                self.assertEqual(code, 1, out)

    def test_determinism_ce2_replayed_pre_checkpoint_record_at_the_head_of_pass_b(self):
        out = self.expect(scenario(replay=True), 1, "slice=0", "record=0")
        self.assertIn("pass B1", out)

    def test_determinism_ce3_reordered_records(self):
        def swap(i, j):
            def hook(items):
                start, _ = pass_slice(items, "restore", 0, 0)
                a, b = items[start + i], items[start + j]
                items[start + i], items[start + j] = b, a
                a["drain"], b["drain"] = b["drain"], a["drain"]  # keep the file valid: drain never moves backwards
            return hook
        self.expect(scenario(), 1, "slice=0", hook=swap(0, 1))
        self.expect(scenario(), 1, "slice=0", hook=swap(4, 6))

    def test_determinism_ce4_truncated_tails_of_complete_slices(self):
        for side in ("restore", "checkpoint"):   # pass B / pass A
            for cut in (1, 2, 3):                # d_pi / tick + d_pi / d_sp + tick + d_pi
                with self.subTest(side=side, cut=cut):
                    def hook(items, side=side, cut=cut):
                        _, end = pass_slice(items, side, 0, 2)
                        del items[end - cut:end]
                    self.expect(scenario(), 1, "slice=2", "field=record count", hook=hook)

    def test_determinism_ce4b_cut_before_the_last_frames_tick(self):
        def hook(items):
            start, end = pass_slice(items, "restore", 0, 2)
            del items[start + 5:end]   # tick and the delivery after it
        self.expect(scenario(), 1, "slice=2", hook=hook)

    def test_determinism_ce5_skew_of_one_source_of_a_thread_with_a_shared_counter(self):
        def hook(items):
            for item in items[pass_slice(items, "restore", 0, 0)[0]:]:
                if item["type"] == "delivery" and item["source"] == 5:
                    item["request"] += 1000
        out = self.expect(scenario(rewind=False), 1, "counter offset drift", "request[producer role 5 thread 6 generation 1]",
                          "record=6", hook=hook, options=("--allow-counter-shift",))
        self.assertIn("+6", out)

    def test_determinism_uniform_counter_shift_is_accepted_but_a_change_is_drift(self):
        def shift(items):
            for item in items[pass_slice(items, "restore", 0, 0)[0]:]:
                if item["type"] == "delivery" and item["source"] == 4:
                    item["request"] += 5
        self.expect(scenario(rewind=False), 0, "request[source 4]=+8", hook=shift, options=("--allow-counter-shift",))

        def one(items):
            start, end = pass_slice(items, "restore", 0, 1)
            items[start]["request"] += 2
        self.expect(scenario(), 1, "counter offset drift", "request[source 4]", "slice=1", hook=one,
                    options=("--allow-counter-shift",))

        def os_call(items):
            start, _ = pass_slice(items, "restore", 0, 2)
            items[start + 4]["os_call"] += 5   # the last record of consumer thread 3: the file stays valid
        self.expect(scenario(), 1, "counter offset drift", "os_call[consumer thread 3 generation 1]", hook=os_call,
                    options=("--allow-counter-shift",))

    def test_determinism_tick_ordinal_drift_in_memory(self):
        items = copy.deepcopy(scenario().items)
        start, _ = pass_slice(items, "restore", 0, 1)
        items[start + 5]["tick"] += 1
        code, out = direct(items)  # strict: a plain value divergence
        self.assertEqual(code, 1, out)
        self.assertIn("field=tick", out)
        code, out = direct(items, shift=True)
        self.assertEqual(code, 1, out)
        self.assertIn("counter offset drift", out)
        self.assertIn("tick[race 0]", out)

    def test_determinism_ce6_pass_with_only_an_unterminated_slice_compared_nothing(self):
        log = Log().run(3).checkpoint().run(3).restore().partial()
        result, out, err = self.verdict(log)
        self.assertEqual(result, 2, out)
        self.assertIn("compared nothing", err)
        # a pass B whose pass A has no complete slice either
        log = Log().run(3).checkpoint().restore().run(3)
        result, out, err = self.verdict(log)
        self.assertEqual(result, 2, out)
        self.assertIn("compared nothing", err)

    def test_determinism_frontier_keys_must_agree_at_every_compared_slice(self):
        def hook(items):
            start, end = pass_slice(items, "restore", 0, 1)
            items[end]["logical_vis"] += 1
        self.expect(scenario(), 1, "field=frontier", "slice=1", hook=hook)

    def test_determinism_content_differences_are_still_found(self):
        def message(items):
            items[pass_slice(items, "restore", 0, 2)[0]]["message"] = 0x9999
        self.expect(scenario(), 1, "field=message", "slice=2", hook=message)

        def pads(items):
            start, _ = pass_slice(items, "restore", 0, 1)
            for item in items[start + 2:start + 4]:   # input_before and input_after apply the same input
                item["pads"][0][0] = 0x1234
        self.expect(scenario(), 1, "field=pads", hook=pads)

        def state(items):
            start, _ = pass_slice(items, "restore", 0, 1)
            items[start + 5]["values"][3] = 77
            legacy.update_hashes(items[start + 5])
        out = self.expect(scenario(), 1, "slice=1", hook=state)
        self.assertRegex(out, r"field=(hashes|values)")

        def physical(items):
            start, _ = pass_slice(items, "restore", 0, 1)
            items[start + 2]["physical"]["index"] = 9
            items[start]["correlation"] += 10 ** 6
            items[start]["drain"] += 0
        self.expect(scenario(), 0, hook=physical)

    def test_determinism_log_must_be_version_six(self):
        log = scenario()
        result, out, err = self.verdict(log, None, version=5)
        self.assertEqual(result, 2, out)
        self.assertIn("predates the frontier/checkpoint records", err)
        records = audits.marked_file()
        det = self.write("det.ndjson", records)
        result, out, err = self.run_tool(log.trace(), "--determinism", det)
        self.assertEqual(result, 2, out)
        self.assertIn("predates the frontier/checkpoint records", err)
        self.assertIn("re-record", err)
        unmarked = self.write("det.ndjson", audits.audit_file(2))
        self.assertEqual(self.run_tool(log.trace(), "--determinism", unmarked)[0], 2)

    def test_determinism_markers_must_agree_with_the_trace(self):
        log = scenario()
        self.expect(log, 2, "marker sequence", trace=[*log.trace(), marker("restore", 3), frontier(3)])
        wrong_vis = log.trace()
        wrong_vis[2] = marker("restore", 3, vis=4)
        self.expect(log, 2, "marker sequence", trace=wrong_vis)
        self.expect(log, 2, "marker sequence", trace=scenario(before=4).trace())
        self.expect(Log().run(3).checkpoint().run(3), 2, "no restore marker",
                    trace=[frontier(3), marker("checkpoint", 3), frontier(4)])
        # the log lacks a restore the trace has
        self.expect(Log().run(3).checkpoint().run(3), 2, "marker sequence", trace=scenario().trace())

    def test_determinism_log_validation_errors_are_exit_two(self):
        def bad(label, hook):
            with self.subTest(label):
                self.expect(scenario(), 2, hook=hook)
        bad("frontier extra key", lambda items: items[0].update(extra=1))
        bad("frontier bool", lambda items: items[0].update(completed=True))
        bad("frontier oversized", lambda items: items[0].update(logical_vis=1 << 64))
        bad("frontier backwards", lambda items: items[pass_slice(items, "checkpoint", 0, 1)[1]].update(completed=0))

        def no_frontier_after_restore(items):
            items.pop(next(i for i, item in enumerate(items) if item["type"] == "restore") + 1)
        bad("restore without its frontier", no_frontier_after_restore)

    def test_frontier_difference_is_reported_before_other_sources(self):
        site = self.write("site.ndjson", site_records(standard_site()))
        records = standard()
        records[-1] = frontier(13, park=1)
        code, out, _ = self.run_tool(records, "--site-audit", site)
        self.assertEqual((code, "source=trace" in out), (1, True))


if __name__ == "__main__":
    unittest.main()
