"""Version 4 input/message audit consumers: validation, alignment and comparison limits."""

import copy
import importlib.util
import json
import subprocess
import sys
import unittest

# Import modules, not their TestCase classes: discovery would otherwise collect (and repeat) them here.
import test_compare_determinism as legacy
import test_inspect_determinism_events as legacy_inspect
from test_compare_determinism import COMPARATOR, HEADER, make_event, make_tick, recording


spec = importlib.util.spec_from_file_location("sk2_compare", COMPARATOR)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

FNV_BASIS = 14695981039346656037


def line(record):
    return json.dumps(record, separators=(",", ":")) + "\n"


def pads(base):
    return [[(base + index) & 0xFFFF, index, -index, 0] for index in range(4)]


def derived():
    return [[index, -index, 1 << index, 0, 1 << index, 0, 0] for index in range(4)]


def boundary(frame, phase):
    return {"type": "input_before" if phase == "pre_input" else "input_after", "frame": frame,
            "guest_tick": frame & 0xFFFF, "phase": phase, "fresh": True, "present_mask": 15,
            "connected_mask": 15, "pads": pads(frame), "derived": derived(),
            "physical": {"fresh": True, "pending": 0, "index": frame & 0xFFFF}}


def delivery(at_frame, at_phase, serial, guest_tick=None, **changes):
    """A valid default delivery; SERIAL seeds request, correlation, os_call and drain (all overridable)."""
    record = {"type": "delivery", "frame": at_frame,
              "guest_tick": at_frame & 0xFFFF if guest_tick is None else guest_tick,
              "phase": at_phase, "source": 4, "producer_role": 1, "producer_thread": 0,
              "producer_generation": 1, "request": serial, "correlation": serial, "attempt": 0,
              "queue": 0x80001000, "enqueued_generation": 1, "queue_generation": 1, "message": 0x1234,
              "jam": False, "requeue": False, "outcome": "deliver", "consumer_thread": 3,
              "consumer_generation": 1, "os_call": serial, "drain": serial, "context": "drain"}
    record.update(changes)
    return record


def audit_file(frames=2, extra=None, ticks=(), events=False, hook=None, footer=None):
    """Exact writer model: contiguous seq and an FNV hash over the serialized audit lines."""
    extra = extra or {}
    items = copy.deepcopy(extra.get((0, "boot"), []))
    for frame in range(frames):
        items.extend(copy.deepcopy(extra.get((frame, "prepare"), [])))  # pre_input drain before input_before
        items.append(boundary(frame, "pre_input"))
        items.extend(copy.deepcopy(extra.get((frame, "pre_input"), [])))
        items.append(boundary(frame, "post_input"))
        if frame in ticks:
            tick = make_tick(tick=list(ticks).index(frame))
            tick.update(frame=frame, phase="post_input", global_tick=(frame + 1) & 0xFFFF)
            items.append(tick)
        if events and frame == 0:
            items.append(make_event(0, global_tick=1))
        items.extend(copy.deepcopy(extra.get((frame, "post_input"), [])))
    if hook:
        hook(items)
    seq = 0
    counts = {"input_before": 0, "input_after": 0, "delivery": 0}
    for item in items:
        if item["type"] in counts:
            item["seq"] = seq
            seq += 1
            counts[item["type"]] += 1
    digest = FNV_BASIS
    for item in items:
        if item["type"] in counts:
            for byte in line(item).encode():
                digest = ((digest ^ byte) * 1099511628211) % (1 << 64)
    header = copy.deepcopy(HEADER)
    header["version"] = 4
    header["audits"] = {"version": 1, "clock": module.AUDIT_CLOCK, "scope": module.AUDIT_SCOPE,
                        "input_fields": list(module.AUDIT_INPUT_FIELDS),
                        "delivery_fields": list(module.AUDIT_DELIVERY_FIELDS)}
    if events:
        header["events"] = legacy.event_recording()[0]["events"]
    end = {"type": "end", "ticks": len(ticks), "complete": True,
           "audits": {"records": seq, "input_before": counts["input_before"], "input_after": counts["input_after"],
                      "deliveries": counts["delivery"], "hash": f"fnv1a64:{digest:016x}", "overflow": False,
                      "clock_errors": 0}}
    if events:
        end["events"] = 1
        end = {key: end[key] for key in ("type", "ticks", "complete", "events", "audits")}
    if footer:
        end["audits"].update(footer)
    return [header, *items, end]


def edit(target_frame, target_type, **changes):
    """Hook updating records of TARGET_TYPE at TARGET_FRAME; CHANGES may name any field, even frame."""
    def apply(items):
        for item in items:
            if item["type"] == target_type and item["frame"] == target_frame:
                item.update(changes)
    return apply


def retry(**changes):
    """The valid second attempt of correlation 5: same immutable origin, requeue policy kept."""
    return delivery(1, "pre_input", 5, **{"attempt": 1, "requeue": True, **changes})


class AuditComparisonTests(unittest.TestCase):
    setUp = legacy.ComparisonTests.setUp
    save = legacy.ComparisonTests.save
    run_comparison = legacy.ComparisonTests.run_comparison
    run_paths = legacy.ComparisonTests.run_paths

    def accepted(self, records, *options):
        result = self.run_comparison(records, records, *(options or ("--audit", "all")))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def invalid(self, records):
        """A malformed recording is refused (exit 2) whatever the other side and never matched."""
        result = self.run_comparison(records, audit_file(2), "--audit", "inputs")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertNotIn("MATCH", result.stdout)
        result = self.run_comparison(audit_file(2), records, "--audit", "all")
        self.assertEqual(result.returncode, 2, result.stdout)

    def test_zero_race_audit_is_valid_but_selected_state_is_not_matched(self):
        left, right = audit_file(2), audit_file(2)
        result = self.run_comparison(left, right, "--audit", "inputs")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("MATCH (audit inputs): 2 input boundaries", result.stdout)
        result = self.run_comparison(left, right)
        self.assertEqual(result.returncode, 3, result.stdout)
        self.assertNotIn("MATCH", result.stdout)

    def test_selected_state_aligns_by_absolute_frame_not_race_local_tick(self):
        left = audit_file(4, ticks=(1, 2))
        right = audit_file(4, ticks=(2, 3))
        result = self.run_comparison(left, right)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("subsystem=structure field=frame", result.stdout)
        self.assertIn("LEFT  0x00000001", result.stdout)
        self.assertIn("RIGHT 0x00000002", result.stdout)
        result = self.run_comparison(left, right, "--audit", "inputs")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_first_differing_input_slot_is_named_by_frame_and_phase(self):
        right = audit_file(3, hook=edit(2, "input_after", derived=[[0, 0, 1, 0, 1, 0, 0]] * 4))
        left = audit_file(3, hook=edit(1, "input_after", derived=derived()[:3] + [[3, -3, 9, 0, 8, 0, 0]]))
        result = self.run_comparison(left, right, "--audit", "inputs")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("frame=1 phase=post_input record=input_after field=derived[3].held", result.stdout)
        self.assertIn("LEFT  9 (0x9)", result.stdout)
        self.assertIn("RIGHT 8 (0x8)", result.stdout)

    def test_applied_pad_difference_names_the_slot(self):
        changed = pads(1)
        changed[2][0] ^= 0x8000

        def both(items):
            edit(1, "input_before", pads=changed)(items)
            edit(1, "input_after", pads=changed)(items)

        result = self.run_comparison(audit_file(3), audit_file(3, hook=both), "--audit", "inputs")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("frame=1 phase=pre_input record=input_before field=pads[2].buttons", result.stdout)

    def test_physical_provenance_is_reported_but_not_semantic(self):
        right = audit_file(2, hook=edit(1, "input_before", physical={"fresh": False, "pending": 3, "index": 9}))
        result = self.run_comparison(audit_file(2), right, "--audit", "inputs")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("frame=1", result.stderr)
        self.assertIn("physical.fresh", result.stderr)

    def test_message_comparison_ignores_run_local_ids_but_not_logical_decisions(self):
        left = audit_file(2, extra={(1, "pre_input"): [delivery(1, "pre_input", 7, drain=3)]})
        same = audit_file(2, extra={(1, "pre_input"): [delivery(1, "pre_input", 900, request=7, drain=50, os_call=7)]})
        result = self.run_comparison(left, same, "--audit", "messages")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("MATCH (audit messages): 1 delivery observations", result.stdout)
        for change, field in ((dict(outcome="drop"), "outcome"), (dict(request=8), "request"),
                              (dict(queue=0x80003000), "queue"), (dict(consumer_thread=4), "consumer_thread")):
            with self.subTest(change=change):
                other = audit_file(2, extra={(1, "pre_input"): [delivery(1, "pre_input", 7, **change)]})
                result = self.run_comparison(left, other, "--audit", "messages")
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(f"frame=1 phase=pre_input record=delivery field=delivery[0].{field}", result.stdout)

    def test_extra_delivery_is_located_in_its_frame_not_by_run_local_count(self):
        a, b = delivery(1, "pre_input", 1), delivery(1, "pre_input", 2)
        left = audit_file(3, extra={(1, "pre_input"): [a], (2, "pre_input"): [delivery(2, "pre_input", 4)]})
        right = audit_file(3, extra={(1, "pre_input"): [a, b], (2, "pre_input"): [delivery(2, "pre_input", 5)]})
        result = self.run_comparison(left, right, "--audit", "messages")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("frame=1 phase=pre_input record=delivery field=delivery_presence", result.stdout)

    def test_unknown_producer_is_annotated_not_called_portable_identity(self):
        unknown = delivery(1, "pre_input", 0, producer_role=0, producer_generation=0, request=0,
                           correlation=0, source=255, context="send")
        records = audit_file(2, extra={(1, "pre_input"): [unknown]})
        result = self.run_comparison(records, records, "--audit", "messages")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("1 compared deliveries have unknown producer identity", result.stdout)

    def test_missing_trailing_frame_is_a_length_divergence(self):
        result = self.run_comparison(audit_file(2), audit_file(3), "--audit", "inputs")
        self.assertEqual(result.returncode, 1)
        self.assertIn("frame=2 phase=pre_input record=input_before field=audit_length", result.stdout)

    def test_invalid_file_overrides_an_earlier_divergence(self):
        # Both files are individually valid and differ legitimately at frame 0; only RIGHT is corrupt later.
        left = audit_file(3, hook=edit(0, "input_after", derived=[[9, 9, 9, 9, 9, 9, 9]] * 4))
        right = audit_file(3)
        result = self.run_comparison(left, right, "--audit", "inputs")
        self.assertEqual(result.returncode, 1, result.stdout)
        right[-2]["derived"][0][2] = 12345  # changed after the integrity hash was computed
        for first, second in ((left, right), (right, left)):
            result = self.run_comparison(first, second, "--audit", "all")
            self.assertEqual(result.returncode, 2, result.stdout)
        # State comparison also validates every audit record.
        self.assertEqual(self.run_comparison(audit_file(2, ticks=(1,)), right).returncode, 2)

    def test_version_mixing_is_refused_without_inventing_frames(self):
        legacy_file = recording(make_tick())
        for options in ((), ("--audit", "inputs")):
            result = self.run_comparison(legacy_file, audit_file(2, ticks=(0,)), *options)
            self.assertEqual(result.returncode, 2, options)
            self.assertNotIn("MATCH", result.stdout)

    def test_crlf_changes_the_hashed_bytes(self):
        text = "".join(line(record) for record in audit_file(2)).replace("\n", "\r\n")
        result = self.run_comparison(text, audit_file(2), "--audit", "inputs")
        self.assertEqual(result.returncode, 2)

    def test_footer_and_integrity_failures(self):
        self.accepted(audit_file(2))
        self.invalid(audit_file(2, footer={"deliveries": 1}))
        self.invalid(audit_file(2, footer={"input_after": 1}))
        self.invalid(audit_file(2, footer={"overflow": True}))
        self.invalid(audit_file(2, footer={"clock_errors": 1}))
        self.invalid(audit_file(2, footer={"hash": "fnv1a64:" + "0" * 16}))
        self.invalid(audit_file(2, footer={"hash": "0" * 16}))
        missing = audit_file(2)
        del missing[-1]["audits"]
        self.invalid(missing)
        self.invalid(audit_file(0))
        self.invalid(audit_file(2)[:-1])
        incomplete = audit_file(2)
        incomplete[-1].update(complete=False, reason="audit ring overflow")
        self.invalid(incomplete)

    def test_clock_pairing_and_sequence_failures(self):
        def drop_last_after(items):
            items.remove(next(i for i in reversed(items) if i["type"] == "input_after"))

        self.invalid(audit_file(2, hook=drop_last_after))
        self.invalid(audit_file(2, hook=lambda items: [i.update(frame=2, guest_tick=2)
                                                      for i in items if i.get("frame") == 1]))
        self.invalid(audit_file(2, hook=edit(1, "input_before", guest_tick=7)))
        self.invalid(audit_file(2, hook=edit(1, "input_after", pads=pads(77))))
        self.invalid(audit_file(2, hook=lambda items: items.insert(0, boundary(0, "post_input"))))
        broken = audit_file(2)
        broken[2]["seq"] = 99
        self.invalid(broken)

    def test_field_shapes_are_exact(self):
        # Extremes of every width are valid ...
        def both(**changes):
            def apply(items):
                edit(1, "input_before", **changes)(items)
                edit(1, "input_after", **changes)(items)
            return apply

        self.accepted(audit_file(2, hook=both(pads=[[65535, -128, 127, 255]] * 4,
                                              derived=[[127, -128, 2 ** 32 - 1, 0, 0, 0, 255]] * 4,
                                              physical={"fresh": False, "pending": 255, "index": 65535})))
        # ... and one step outside any of them is refused.
        for changes in (dict(fresh=1), dict(pads=pads(0)[:3]), dict(pads=[[65536, 0, 0, 0]] * 4),
                        dict(pads=[[0, 128, 0, 0]] * 4), dict(derived=[[0, 200, 0, 0, 0, 0, 0]] * 4),
                        dict(derived=[[0, 0, 2 ** 32, 0, 0, 0, 0]] * 4), dict(phase="later"),
                        dict(present_mask=256), dict(guest_tick=65536),
                        dict(physical={"fresh": True, "pending": 0, "index": 65536}),
                        dict(physical={"fresh": True, "pending": 256, "index": 0}),
                        dict(physical={"fresh": True, "pending": 0})):
            with self.subTest(changes=changes):
                self.invalid(audit_file(2, hook=both(**changes)))
        extra = audit_file(2)
        extra[1]["surprise"] = 1
        self.invalid(extra)

    def test_race_ticks_must_follow_the_boundary_clock(self):
        self.accepted(audit_file(2, ticks=(1,)), "--audit", "inputs")
        self.invalid(audit_file(2, ticks=(1,), hook=edit(1, "tick", frame=5, global_tick=6)))
        self.invalid(audit_file(2, ticks=(1,), hook=edit(1, "tick", global_tick=1)))
        self.invalid(audit_file(2, ticks=(1,), hook=edit(1, "tick", phase="pre_input")))
        stale = audit_file(3, ticks=(1, 2))
        stale[-2]["frame"] = 1
        stale[-2]["global_tick"] = 2
        self.invalid(stale)

    def test_tick_must_sit_at_the_current_post_input_cut(self):
        def move_tick_after(kind, frame):
            def apply(items):
                tick = next(i for i in items if i["type"] == "tick")
                items.remove(tick)
                position = next(n for n, i in enumerate(items) if i["type"] == kind and i["frame"] == frame)
                items.insert(position + 1, tick)
            return apply

        prepare = {(1, "prepare"): [delivery(1, "pre_input", 1)]}
        # Normal position (directly after its input_after, even with post_input deliveries) is valid.
        self.accepted(audit_file(3, ticks=(0,), extra={(0, "post_input"): [delivery(0, "post_input", 1)]}))
        # A frame-0 sample delayed past a later pair, the next frame's input_before, or the next prepare
        # drain is rejected although its frame, phase projection and race sequence still look valid.
        self.invalid(audit_file(3, ticks=(0,), hook=move_tick_after("input_after", 1)))
        self.invalid(audit_file(3, ticks=(0,), hook=move_tick_after("input_before", 1)))
        self.invalid(audit_file(3, ticks=(0,), extra=prepare, hook=move_tick_after("delivery", 1)))
        # A tick that appears before its own input_after is refused too.
        def early_tick(items):
            tick = next(i for i in items if i["type"] == "tick")
            items.remove(tick)
            items.insert(next(n for n, i in enumerate(items)
                              if i["type"] == "input_after" and i["frame"] == tick["frame"]), tick)

        self.invalid(audit_file(2, ticks=(1,), hook=early_tick))

    def test_delivery_lifetimes_retry_and_phase_rules(self):
        def chain(*records, frame=1):
            return audit_file(2, extra={(frame, "pre_input"): list(records)})

        first = delivery(1, "pre_input", 5, outcome="requeue", requeue=True)
        self.accepted(chain(first, retry()))
        self.accepted(chain(first, retry(queue_generation=2)))  # queue reinitialization between attempts
        self.invalid(chain(first, retry(attempt=2)))
        for change in (dict(request=6), dict(queue=0x80002000), dict(enqueued_generation=0), dict(jam=True),
                       dict(requeue=False), dict(message=0x99), dict(producer_role=5), dict(source=3)):
            with self.subTest(change=change):
                self.invalid(chain(first, retry(**change)))
        self.invalid(chain(first, delivery(1, "pre_input", 5)))  # restarted at attempt 0 while open
        self.invalid(chain(delivery(1, "pre_input", 6), delivery(1, "pre_input", 6)))
        self.invalid(chain(delivery(1, "pre_input", 6, outcome="drop"), delivery(1, "pre_input", 7),
                           delivery(1, "pre_input", 6, attempt=1, drain=9, os_call=9)))
        # Capture may begin after earlier attempts: a first observed attempt > 0 is legitimate history.
        self.accepted(chain(delivery(1, "pre_input", 5, attempt=3, request=9, context="drain_recv")))
        self.invalid(chain(delivery(1, "pre_input", 5, context="drain_wait")))
        self.invalid(chain(delivery(1, "pre_input", 5, outcome="requeue")))
        self.invalid(chain(delivery(1, "pre_input", 1, queue_generation=3, enqueued_generation=3),
                           delivery(1, "pre_input", 2, queue_generation=2, enqueued_generation=2)))
        self.invalid(chain(delivery(1, "pre_input", 1, enqueued_generation=4)))
        self.invalid(chain(delivery(1, "pre_input", 1, producer_role=0)))
        self.invalid(chain(delivery(1, "post_input", 1)))
        self.invalid(audit_file(2, extra={(0, "boot"): [delivery(1, "boot", 1)]}))
        # A recreated queue is logged, not suppressed.
        self.accepted(chain(delivery(1, "pre_input", 1, enqueued_generation=1, queue_generation=2)))

    def test_all_eight_contexts_are_accepted(self):
        contexts = ("drain", "wait", "timed_wait", "send", "jam", "drain_send", "drain_jam", "drain_recv")
        records = [delivery(1, "pre_input", number, context=context, jam=context == "jam")
                   for number, context in enumerate(contexts, 1)]
        self.accepted(audit_file(2, extra={(1, "pre_input"): records}))

    def test_post_input_delivery_accepts_current_or_next_guest_tick_only(self):
        for guest_tick, code in ((0, 0), (1, 0), (2, 2)):
            records = audit_file(2, extra={(0, "post_input"): [delivery(0, "post_input", 1, guest_tick=guest_tick)]})
            result = self.run_comparison(records, records, "--audit", "messages")
            self.assertEqual(result.returncode, code, (guest_tick, result.stderr))

    def test_prepare_drains_precede_their_input_before_and_never_regress(self):
        extra = {(0, "prepare"): [delivery(0, "pre_input", 1)],
                 (0, "post_input"): [delivery(0, "post_input", 2)],
                 (1, "prepare"): [delivery(1, "pre_input", 3)]}
        self.accepted(audit_file(2, extra=extra))

        def swap_last_two(items):
            positions = [n for n, item in enumerate(items) if item["type"] == "delivery"]
            items[positions[-2]], items[positions[-1]] = items[positions[-1]], items[positions[-2]]

        self.invalid(audit_file(2, extra=extra, hook=swap_last_two))
        self.invalid(audit_file(2, extra=extra, hook=lambda items: items.insert(1, delivery(0, "boot", 9))))
        # A prepare drain for a frame that never opens its pair is a complete, valid prefix.
        self.accepted(audit_file(1, hook=lambda items: items.append(delivery(1, "pre_input", 4))))

    def test_empty_message_audits_are_not_a_vacuous_match(self):
        left, right = audit_file(2), audit_file(2)
        result = self.run_comparison(left, right, "--audit", "messages")
        self.assertEqual(result.returncode, 3, result.stdout)
        self.assertNotIn("MATCH", result.stdout)
        result = self.run_comparison(left, right, "--audit", "all")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("MATCH (audit inputs)", result.stdout)
        self.assertNotIn("MATCH (audit messages)", result.stdout)

    def test_all_mode_compares_each_kind_independently_of_the_other_stream_length(self):
        many = [delivery(1, "pre_input", number) for number in range(1, 401)]
        result = self.run_comparison(audit_file(3, extra={(1, "pre_input"): many}), audit_file(3), "--audit", "all")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("MATCH (audit inputs)", result.stdout)
        self.assertIn("frame=1 phase=pre_input record=delivery field=audit_length", result.stdout)

    def test_guest_tick_wraps_at_u16_boundary(self):
        validator = module.AuditValidator(audit_file(1)[0]["audits"])
        validator.after, validator.state = 65535, "post"
        for kind, frame, phase in (("input_before", 65535, "pre_input"), ("input_after", 65535, "post_input"),
                                   ("input_before", 65536, "pre_input")):
            record = boundary(frame, phase)
            record["type"], record["seq"] = kind, validator.records
            validator.validate(record, line(record))
        self.assertEqual(validator.state, "pre")
        bad = boundary(65536, "post_input")
        bad.update(seq=validator.records, guest_tick=1)
        with self.assertRaises(ValueError):
            validator.validate(bad, line(bad))


class AuditInspectionTests(unittest.TestCase):
    setUp = legacy_inspect.InspectionTests.setUp
    run_path = legacy_inspect.InspectionTests.run_path

    def inspect(self, records, *options):
        self.path.write_text("".join(line(record) for record in records), encoding="utf-8")
        return self.run_path(*options)

    def test_audit_only_v4_without_events_is_valid_and_displayable(self):
        result = self.inspect(audit_file(3))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("VALID: 0 events, 0 ticks; 0 displayed", result.stdout)
        result = self.run_path("--audits", "--frame", "1:1")
        self.assertEqual(result.returncode, 0, result.stderr)
        shown = [row for row in result.stdout.splitlines() if row.startswith("audit ")]
        self.assertEqual(len(shown), 2)
        self.assertTrue(all('"frame":1,' in row for row in shown))

    def test_hidden_audit_corruption_is_invalid_under_every_filter(self):
        records = audit_file(3)
        records[-2]["derived"][0][2] = 5000  # after the hash was computed
        for options in ((), ("--audits", "--frame", "0:0")):
            self.assertEqual(self.inspect(records, *options).returncode, 2)

    def test_events_in_v4_and_option_misuse(self):
        result = self.inspect(audit_file(2, events=True), "--global-tick", "1:1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("seq=0 kind=cache_hit", result.stdout)
        self.assertEqual(self.inspect(audit_file(2), "--asset", "0").returncode, 2)
        self.assertEqual(self.inspect(recording(make_tick()), "--audits").returncode, 2)
        self.assertEqual(self.run_path("--frame", "0:1").returncode, 2)


def marked_file(first=range(4), second=range(2, 4), deliveries=None, restore=None, version=5, restores=1, hook=None):
    """A version 5 recording: PASS 0 FIRST frames, a restore record, then SECOND frames again (the input clock is
    rewound). DELIVERIES maps (pass, frame) to deliveries written after that frame's input_before."""
    deliveries = deliveries or {}
    items, tick_index = [], 0
    for index, frames in enumerate((first, second)):
        if index == 1:
            items.append(restore if restore is not None else {"type": "restore", "completed": 2, "logical_vis": 2})
        for frame in frames:
            items.append(boundary(frame, "pre_input"))
            items.extend(copy.deepcopy(deliveries.get((index, frame), [])))
            items.append(boundary(frame, "post_input"))
            tick = make_tick(tick=tick_index)
            tick.update(frame=frame, phase="post_input", global_tick=(frame + 1) & 0xFFFF)
            items.append(tick)
            tick_index += 1
    if hook:
        hook(items)
    seq, digest = 0, FNV_BASIS
    counts = {"input_before": 0, "input_after": 0, "delivery": 0}
    for item in items:
        if item["type"] in counts:
            item["seq"] = seq
            seq += 1
            counts[item["type"]] += 1
            for byte in line(item).encode():
                digest = ((digest ^ byte) * 1099511628211) % (1 << 64)
    header = copy.deepcopy(HEADER)
    header["version"] = version
    header["audits"] = {"version": 1, "clock": module.AUDIT_CLOCK, "scope": module.AUDIT_SCOPE,
                        "input_fields": list(module.AUDIT_INPUT_FIELDS),
                        "delivery_fields": list(module.AUDIT_DELIVERY_FIELDS)}
    end = {"type": "end", "ticks": tick_index, "complete": True,
           "audits": {"records": seq, "input_before": counts["input_before"], "input_after": counts["input_after"],
                      "deliveries": counts["delivery"], "hash": f"fnv1a64:{digest:016x}", "overflow": False,
                      "clock_errors": 0}}
    return [header, *items, end]


class MarkedRecordingTests(unittest.TestCase):
    setUp = legacy.ComparisonTests.setUp
    save = legacy.ComparisonTests.save
    run_comparison = legacy.ComparisonTests.run_comparison
    run_paths = legacy.ComparisonTests.run_paths

    def test_marked_file_is_refused_without_a_segment(self):
        result = self.run_comparison(marked_file(), marked_file())
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("--segment", result.stderr)
        self.assertEqual(self.run_comparison(marked_file(), marked_file(), "--audit", "all").returncode, 2)

    def test_segments_select_records_and_the_whole_file_is_validated(self):
        records = marked_file()
        for segment, ticks in (("0", 4), ("1", 2)):
            result = self.run_comparison(records, records, "--segment", segment)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(f"MATCH: {ticks} ticks", result.stdout)
        result = self.run_comparison(records, records, "--segment", "1", "--audit", "all")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # Segment 0 against segment 1 of the same file: a valid but shorter right side.
        result = self.run_comparison(records, records, "--segment", "0", "--right-segment", "1")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("structural mismatch", result.stdout)
        self.assertEqual(self.run_comparison(records, records, "--segment", "2").returncode, 2)
        self.assertEqual(self.run_comparison(records, records, "--right-segment", "1").returncode, 2)

    def test_second_pass_audit_matches_first_pass_over_the_same_frames(self):
        records = marked_file(deliveries={(0, 2): [delivery(2, "pre_input", 5)], (1, 2): [delivery(2, "pre_input", 9)]})
        result = self.run_comparison(records, records, "--segment", "1", "--audit", "all")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_unmarked_files_have_only_segment_zero(self):
        records = audit_file(2)
        self.assertEqual(self.run_comparison(records, records, "--segment", "0", "--audit", "inputs").returncode, 0)
        self.assertEqual(self.run_comparison(records, records, "--segment", "1", "--audit", "inputs").returncode, 2)

    def test_version_five_requires_a_restore_record_and_only_version_five_may_have_one(self):
        no_restore = marked_file(second=range(0))
        no_restore.pop(next(i for i, r in enumerate(no_restore) if r["type"] == "restore"))
        self.assertEqual(self.run_comparison(no_restore, no_restore, "--segment", "0").returncode, 2)
        as_v4 = marked_file(version=4)
        self.assertEqual(self.run_comparison(as_v4, as_v4, "--segment", "0").returncode, 2)
        self.assertEqual(self.run_comparison(marked_file(version=6), marked_file(), "--segment", "0").returncode, 2)

    def test_restore_record_and_clock_validation(self):
        bad_keys = marked_file(restore={"type": "restore", "completed": 2})
        self.assertEqual(self.run_comparison(bad_keys, bad_keys, "--segment", "1").returncode, 2)
        forward = marked_file(second=range(5, 6))
        self.assertEqual(self.run_comparison(forward, forward, "--segment", "1").returncode, 2)
        boot = marked_file(hook=lambda items: items.insert(
            next(i for i, r in enumerate(items) if r["type"] == "restore") + 1, delivery(0, "boot", 1)))
        self.assertEqual(self.run_comparison(boot, boot, "--segment", "1").returncode, 2)

    def test_immediate_restore_with_no_second_pass_records_is_valid(self):
        records = marked_file(second=range(0))
        self.assertEqual(self.run_comparison(records, records, "--segment", "1").returncode, 3)
        self.assertEqual(self.run_comparison(records, records, "--segment", "0").returncode, 0)

    def test_inspector_refuses_marked_files_without_a_segment(self):
        path = self.directory / "marked.ndjson"
        path.write_text("".join(line(record) for record in marked_file()), encoding="utf-8")
        inspector = legacy_inspect.INSPECTOR

        def inspect(*options):
            return subprocess.run([sys.executable, str(inspector), str(path), *options],
                                  capture_output=True, text=True, timeout=10)

        result = inspect("--audits")
        self.assertEqual(result.returncode, 2)
        self.assertIn("--segment", result.stderr)
        for segment, shown in (("0", 8), ("1", 4)):
            result = inspect("--audits", "--segment", segment)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(len([row for row in result.stdout.splitlines() if row.startswith("audit ")]), shown)
            self.assertIn("Marked recording: 1 restore records", result.stdout)
        self.assertEqual(inspect("--audits", "--segment", "2").returncode, 2)


if __name__ == "__main__":
    unittest.main()
