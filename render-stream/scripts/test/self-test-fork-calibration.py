#!/usr/bin/env python3
"""Self-test of verify-fork-calibration.sh.

The synthetic part needs no engine: the insertion file and the committed live table, the
loader's refusals, and the judging rules on made-up evidence.

The engine part runs the verifier on the forked engine and on the official 4.7.2 template.
It must pass both, proving the headless shims on each, and fail a table shifted by one, a missing insertion and another build
ID. Without the two files it reports NOT RUN and exits 3: a run that judged no engine is
not a pass.

Usage: self-test-fork-calibration.py [--synthetic] [--fork FILE] [--official FILE]
  --synthetic    the synthetic part only
  --fork FILE    the forked engine (or GRC_FORK_ENGINE)
  --official     the official 4.7.2 Linux release template (or GRC_OFFICIAL_ENGINE; default:
                 the cached template)
"""

from __future__ import annotations

import argparse
import concurrent.futures
import contextlib
import copy
import io
import json
import os
import re
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "capture", "tools"))

import fork_binary  # noqa: E402
import fork_layouts  # noqa: E402
import raw_reads  # noqa: E402
import rid_entries  # noqa: E402
import rid_owners  # noqa: E402
import rid_walk  # noqa: E402
import verify_fork  # noqa: E402
from calibrate import format_abi_table, load_abi_table, wanted_indices  # noqa: E402

WRAPPER = os.path.join(ROOT, "scripts", "verify-fork-calibration.sh")
ABI = os.path.join(ROOT, "calibration", "abi")
FORKS = os.path.join(ROOT, "calibration", "forks")
OFFICIAL = os.path.expanduser(
    "~/.cache/godot-render-stream/templates/4.7.2-stable/linux_release.x86_64")
NOT_RUN = 3


def base_table() -> dict:
    return load_abi_table(os.path.join(ABI, verify_fork.BASE_TABLE), "RenderingServer", set())


def insertion_paths() -> list[str]:
    return [os.path.join(FORKS, name) for name in sorted(os.listdir(FORKS))
            if name.endswith(".json")]


def shifted_table(table: dict) -> dict:
    """Every slot one later, with as many virtuals: a new first one, the last one gone."""
    virtuals = list(table["virtuals"])
    positions = [i for i, v in enumerate(virtuals) if not v["override"] and not v["destructor"]]
    del virtuals[positions[-1]]
    virtuals.insert(positions[0], dict(virtuals[positions[0]], name="shifted_by_one"))
    out = dict(table, virtuals=virtuals)
    out["wanted_slots"] = wanted_indices(verify_fork.new_virtuals(out), 0, table["abstract_class"])
    return out


def write_json(folder: str, name: str, value: dict) -> str:
    path = os.path.join(folder, name)
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(value, handle)
    return path


# -- synthetic ---------------------------------------------------------------------------


class OfficialBuild(unittest.TestCase):
    """What the owner limits accept for the official 4.7.2 build alone."""

    def test_no_insertions_and_the_official_version_string(self):
        self.assertTrue(verify_fork.official_build(verify_fork.BASE_VERSION_STRING, None))
        fork = verify_fork.load_insertions(insertion_paths()[0])
        self.assertFalse(verify_fork.official_build(verify_fork.BASE_VERSION_STRING, fork))
        for version in (fork["version_string"], "Godot Engine v4.7.2.stable.custom_build"):
            self.assertFalse(verify_fork.official_build(version, None), version)

    def test_the_owners_without_a_limit_are_listed_as_not_shown(self):
        def lines(forked: bool, official: bool) -> str:
            return "\n".join(line for line in raw_reads.report({}, forked, official)
                             if line.startswith("not shown: "))

        for owns in rid_owners.OFFICIAL_UNLIMITED.values():
            self.assertIn(owns, lines(False, True))
            self.assertNotIn(owns, lines(True, False))
        self.assertIn("2^31 live entries", lines(False, True))


def omit_viewport_insertion(entries):
    # Keep every hooked call so the test measures the slot shift after the omission.
    return [entry for entry in entries if entry["name"] != "viewport_set_canvas_modulate"]


class Tables(unittest.TestCase):
    def test_committed_live_table_is_the_insertion_files(self):
        self.assertTrue(insertion_paths(), "no insertion file")
        for path in insertion_paths():
            insertions = verify_fork.load_insertions(path)
            table = verify_fork.apply_insertions(base_table(), insertions["insertions"])
            with open(os.path.join(ABI, insertions["live_table"]), encoding="utf-8") as handle:
                self.assertEqual(handle.read(), format_abi_table(table))
            names = [v["name"] for v in verify_fork.new_virtuals(table)]
            for entry in insertions["insertions"]:
                self.assertEqual(names[entry["slot"] - verify_fork.OBJECT_PREFIX], entry["name"])

    def test_insertions_shift_every_later_call(self):
        insertions = verify_fork.load_insertions(insertion_paths()[0])["insertions"]
        base = base_table()
        table = verify_fork.apply_insertions(base, insertions)
        for key, index in base["wanted_slots"].items():
            slot = index + verify_fork.OBJECT_PREFIX
            for entry in insertions:
                slot += entry["slot"] <= slot
            self.assertEqual(table["wanted_slots"][key] + verify_fork.OBJECT_PREFIX, slot, key)

    def test_a_missing_insertion_moves_the_calls_after_it(self):
        insertions = verify_fork.load_insertions(insertion_paths()[0])["insertions"]
        whole = verify_fork.apply_insertions(base_table(), insertions)
        missing = verify_fork.apply_insertions(base_table(), omit_viewport_insertion(insertions))
        moved = [key for key in whole["wanted_slots"]
                 if whole["wanted_slots"][key] != missing["wanted_slots"][key]]
        self.assertTrue(moved)

    def test_shifted_table_keeps_its_length_and_moves_every_call(self):
        table = base_table()
        shifted = shifted_table(table)
        self.assertEqual(len(shifted["virtuals"]), len(table["virtuals"]))
        self.assertEqual({shifted["wanted_slots"][k] - table["wanted_slots"][k]
                          for k in table["wanted_slots"]}, {1})

    def test_a_declared_virtual_cannot_be_inserted_again(self):
        with self.assertRaises(verify_fork.Refused):
            verify_fork.apply_insertions(base_table(), [
                {"name": "texture_2d_create", "slot": 30, "pure": True}])

    def test_bad_insertion_files_are_refused(self):
        good = verify_fork.load_insertions(insertion_paths()[0])

        def edited(edit):
            value = copy.deepcopy(good)
            edit(value)
            return value

        bad = {
            "schema": edited(lambda v: v.update(schema="other")),
            "base": edited(lambda v: v.update(base_table="other.json")),
            "order": edited(lambda v: v["insertions"].reverse()),
            "prefix": edited(lambda v: v["insertions"][0].update(slot=1)),
            "text-slot": edited(lambda v: v["insertions"][0].update(slot="141")),
            "build-id": edited(lambda v: v.pop("build_id")),
        }
        with tempfile.TemporaryDirectory() as folder:
            for name, value in bad.items():
                with self.assertRaises(verify_fork.Refused, msg=name):
                    verify_fork.load_insertions(write_json(folder, f"{name}.json", value))


def evidence(registrations: dict, reported: list[set[str]]) -> verify_fork.Evidence:
    made = verify_fork.Evidence.__new__(verify_fork.Evidence)
    made.registrations = registrations
    made.concrete = [None] * len(reported)
    made.slot_count = len(reported)
    made._reported = reported
    return made


class SuppliedTable(unittest.TestCase):
    def test_a_table_inside_out_is_never_written(self):
        with tempfile.TemporaryDirectory() as folder:
            engine = os.path.join(folder, "engine")
            with open(engine, "wb"):
                pass
            table = write_json(folder, "table.json", shifted_table(base_table()))
            with open(table, "rb") as handle:
                before = handle.read()
            binary = mock.Mock()
            binary.image.build_id.return_value = "0" * 40
            # The run stops where it would first read the engine: the table is chosen by then.
            with mock.patch.object(verify_fork.fork_binary, "Binary", return_value=binary), \
                    mock.patch.object(verify_fork, "engine_version_string",
                                      return_value=verify_fork.BASE_VERSION_STRING), \
                    mock.patch.object(verify_fork, "Evidence",
                                      side_effect=verify_fork.Refused("no engine")) as evidence:
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    status = verify_fork.main([engine, "--no-insertions", "--out", folder,
                                               "--table", table])
            self.assertEqual((status, evidence.call_count), (1, 1))
            with open(table, "rb") as handle:
                self.assertEqual(handle.read(), before)


    def test_an_input_under_a_name_it_writes_is_refused_and_left(self):
        written = ("listing.s", "listing.sha256", "record.json", "table.json")
        cases = [(option, name, how) for option in ("engine", "--table", "--insertions")
                 for name in written for how in ("itself", "link", "hard link")
                 # With --table no table.json is written, so it can be the table.
                 if not (option == "--table" and name == "table.json")]
        for option, name, how in cases:
            with self.subTest(option=option, name=name, how=how), tempfile.TemporaryDirectory() as folder:
                out = os.path.join(folder, "out")
                os.makedirs(out)
                given = os.path.join(out if how == "itself" else folder, name if how == "itself" else "given")
                with open(given, "wb") as handle:
                    handle.write(b"the caller's")
                if how == "link":
                    os.symlink(given, os.path.join(out, name))
                elif how == "hard link":
                    os.link(given, os.path.join(out, name))
                engine = given if option == "engine" else write_json(folder, "engine", {})
                arguments = [engine, "--out", out]
                arguments += [] if option == "engine" else [option, given]
                before = sorted(os.listdir(out))
                printed = io.StringIO()
                with mock.patch.object(verify_fork.fork_binary, "Binary") as binary, \
                        contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
                    status = verify_fork.main(arguments)
                self.assertEqual((status, binary.call_count), (1, 0), printed.getvalue())
                self.assertIn(f"is the {name} this run writes", printed.getvalue())
                self.assertEqual(sorted(os.listdir(out)), before)
                with open(given, "rb") as handle:
                    self.assertEqual(handle.read(), b"the caller's")


class Judging(unittest.TestCase):
    def test_registration_must_bind_exactly_that_slot(self):
        judge = evidence({"a": {("virtual", 1)}}, [set(), set(), set()]).judge
        self.assertEqual(judge("a", 1)[0], "registration")
        self.assertIsNone(judge("a", 2)[0])
        both = evidence({"a": {("virtual", 1), ("virtual", 2)}}, [set()] * 3).judge
        self.assertIsNone(both("a", 1)[0])

    def test_draw_is_judged_by_force_draw(self):
        judge = evidence({"force_draw": {("virtual", 1)}}, [set()] * 2).judge
        self.assertEqual(judge("draw", 1)[0], "registration-as")

    def test_an_error_report_counts_only_when_one_slot_has_it(self):
        one = evidence({}, [set(), {"call"}, set()]).judge
        self.assertEqual(one("call", 1)[0], "error-report")
        self.assertIsNone(one("call", 2)[0])
        two = evidence({}, [set(), {"call"}, {"call"}]).judge
        self.assertIsNone(two("call", 1)[0])
        self.assertIsNone(evidence({}, [set()] * 3).judge("call", 1)[0])


def source(*path: str) -> str:
    with open(os.path.join(ROOT, *path), encoding="utf-8") as handle:
        return handle.read()


class Profile(unittest.TestCase):
    """engine_profile.h's forked build against the insertion file and the verifier."""

    def test_the_profile_names_the_insertion_files_engine(self):
        insertions = verify_fork.load_insertions(insertion_paths()[0])
        profile = source("capture", "src", "engine_profile.h")
        fork = profile[profile.index("constexpr EngineProfile fork_of_472()"):]
        self.assertIn(f'fork.exact_version = "{insertions["version_string"]}";', fork)
        self.assertIn(f'fork.build_id = "{insertions["build_id"]}";', fork)

    def test_the_profiles_slots_are_the_verified_tables(self):
        insertions = verify_fork.load_insertions(insertion_paths()[0])
        table = verify_fork.apply_insertions(base_table(), insertions["insertions"])
        listed = {name: int(slot) for name, slot in re.findall(
            r'\{"(\w+)", (\d+)\}', source("capture", "src", "engine_fork_slots.h"))}
        self.assertEqual(listed, {key: verify_fork.OBJECT_PREFIX + index
                                  for key, index in table["wanted_slots"].items()})
        count = verify_fork.OBJECT_PREFIX + len(verify_fork.new_virtuals(table))
        self.assertIn(f"fork.slot_count = {count};", source("capture", "src", "engine_profile.h"))

    def test_the_verifier_and_the_profile_refuse_the_same(self):
        # The verdicts the forked engine gets: only the create wrapper is refused.
        verdicts = {name: "matches" for name, _function in fork_layouts.CHECKS}
        verdicts["canvas-texture-create"] = "refuse"
        profile = verify_fork.profile_refusals()
        self.assertEqual(verify_fork.refused_features(verdicts), profile)
        self.assertEqual(profile, {"audio hooks", "CanvasTexture storage lookup"})
        for name in ("headless-particles-shim", "headless-canvas-texture-shim"):
            self.assertNotEqual(verify_fork.refused_features(dict(verdicts, **{name: "refuse"})),
                                profile, name)
        verdicts["canvas-texture-create"] = "matches"
        self.assertNotEqual(verify_fork.refused_features(verdicts), profile)


class Body:
    """A layout context over made-up instructions."""

    def __init__(self, lines: list[str], code: bytes = b"") -> None:
        self.made, self.bytes = lines, code

    def method(self, _name):
        return 0x1000

    def lines(self, _function):
        return self.made

    def code(self, address, length):
        return self.bytes[address - 0x1000:address - 0x1000 + length]


class Nothing:
    """An engine in which every lookup fails."""

    def __getattr__(self, name):
        raise KeyError(name)


class Layouts(unittest.TestCase):
    def test_surface_stride_needs_the_walk_and_the_step(self):
        walk = "cmp %rax,-0x10(%rdx)"
        verdict, _seen = fork_layouts.surface_stride(Body([walk, "add $0xf0,%rbx"]))
        self.assertEqual(verdict, "matches")
        for lines in ([walk, "add $0xf8,%rbx"], ["add $0xf0,%rbx"]):
            with self.assertRaises(fork_layouts.Unproved):
                fork_layouts.surface_stride(Body(lines))

    def test_another_create_wrapper_is_a_refusal(self):
        prologue, _patterns = fork_layouts.profile_patterns()
        official = prologue + bytes(24 - len(prologue)) + bytes.fromhex("488b07ff10")
        self.assertEqual(fork_layouts.canvas_create(Body([], official))[0], "matches")
        other = bytes([official[0] ^ 1]) + official[1:]
        self.assertEqual(fork_layouts.canvas_create(Body([], other))[0], "refuse")

    def test_a_check_that_finds_nothing_is_unproved(self):
        verdicts = {name: verdict for name, verdict, _seen in fork_layouts.check(Nothing())}
        self.assertEqual(set(verdicts.values()), {"UNPROVED"}, verdicts)


def walk(**found) -> types.SimpleNamespace:
    """What the private-RID walk found in one function; by default, a clean one."""
    return types.SimpleNamespace(**{"problems": set(), "untied": set(), "writes": set(), "commands": set(),
                                    "guards": {(0x10, "owner", 8)}, **found})


COMMAND = ("U", 1)


def walks(call: dict | None = None, queued: dict | None = None) -> list:
    """The call writes the RID into the command it queues, as free_rid does."""
    first = walk(**{"writes": {(0x20, COMMAND, 0x28, 8)}, "commands": {COMMAND}, **(call or {})})
    return [("call", first), ("queued", walk(**(queued or {})))]


class PrivateRidFree(unittest.TestCase):
    def judge(self, found: list, server: dict | None = None, owners: list = [], seen: bool = False) -> str:
        context = fork_layouts.Context(None, [0x1000, 0x2000], {}, {}, None,
                                       {"init": [0], "free_rid": [1]} if server is None else server)
        derived = types.SimpleNamespace(vtables={}, occlusion="occlusion", occlusion_tables=[[0]])
        with mock.patch.object(fork_layouts.rid_globals, "derive", return_value=derived), \
                mock.patch.object(fork_layouts.rid_walk, "walk_call", return_value=found), \
                mock.patch.object(fork_layouts.rid_owners, "find", return_value=owners) as find:
            verdict = fork_layouts.private_rid_free(context)
        # The owners asked about are those the call's comparisons are tied to.
        self.assertEqual(find.call_args.args[2], {(0, "owner", 8)})
        return verdict[seen]

    def assert_fails(self, why: str, found: list, server: dict | None = None) -> None:
        with self.assertRaisesRegex(fork_layouts.Unproved, why):
            self.judge(found, server)

    def test_an_owner_without_a_limit(self):
        unlimited = [(8 - 4, 4, ("C", 1)), (8, 4, ("C", 0)), (8 + 4, 4, ("C", 0)), (8 + 8, 4, ("C", 0))]
        with self.assertRaisesRegex(fork_layouts.CalibrationError, "no coded limit"):
            self.judge(walks(), owners=[("7Another", "", 8, [unlimited])])
        named = [("20RaycastOcclusionCull", "", 0x2C, [[(0x28, 16, ("C", 1))]])]
        self.assertIn("none is coded for occluders", self.judge(walks(), owners=named, seen=True))

    def test_every_owner_turns_it_down(self):
        self.assertEqual(self.judge(walks()), "matches")

    def test_a_slot_that_is_missing_or_overloaded(self):
        self.assert_fails("0 RenderingServer slots are named free_rid", walks(), {"init": [0]})
        self.assert_fails("2 RenderingServer slots are named init", walks(), {"init": [0, 1], "free_rid": [1]})

    def test_what_the_walk_cannot_follow(self):
        found = walks(queued={"problems": {(0x30, "unresolved virtual call receives the RID", "a global")}})
        self.assert_fails("unresolved virtual call", found)

    def test_no_queued_walk(self):
        self.assert_fails("no queued command", walks()[:1])

    def test_a_write_beside_the_command(self):
        stray = {(0x40, "global", 0x5000, 8)}
        self.assert_fails("beside the queued command", walks(call={"writes": stray}))
        self.assert_fails("beside the queued command", walks(queued={"writes": stray}))

    def test_an_untied_comparison(self):
        self.assert_fails("no lookup ties", walks(queued={"untied": {(0x50, "field", 12)}}))

    def test_no_owner_comparison_or_another_set_when_queued(self):
        self.assert_fails("no owner's limit", walks(call={"guards": set()}, queued={"guards": set()}))
        self.assert_fails("different owners", walks(queued={"guards": set()}))


class PrivateRidCalls(unittest.TestCase):
    ENTRY = rid_entries.entry(rid_entries.reg("rsi"), rid_entries.command(0x28), rid_entries.unnamed())

    def test_every_skeleton_consumer_has_an_entry_even_without_a_hook(self):
        for path in insertion_paths():
            table = verify_fork.apply_insertions(base_table(), verify_fork.load_insertions(path)["insertions"])
            for method in verify_fork.new_virtuals(table):
                name = method["name"]
                if "skeleton" in name and name != "skeleton_create":
                    self.assertIn(name, rid_entries.ENTRIES)

    def judge(self, found: list, listed: dict | None = None, official: bool = False,
              batch: bool = False) -> str:
        def owners(_binary, _derived, compared):
            # An object called "unlimited" is constructed with chunk_limit 0, any other with a limit.
            return [("7Another", "", offset, [[(offset - 4, 16, ("C", 0x1000 | (obj != "unlimited") << 96))]])
                    for _table, obj, offset in compared]

        server = {"init": [0], "some_call": [1]}
        if batch:
            server["skeleton_set_bone_transforms_2d"] = [2]
        context = fork_layouts.Context(None, [0x1000, 0x2000, 0x3000], {}, {}, None, server, official=official)
        derived = types.SimpleNamespace(vtables={}, occlusion="occlusion", occlusion_tables=[[0]])
        with mock.patch.object(fork_layouts.rid_globals, "derive", return_value=derived), \
                mock.patch.object(fork_layouts.rid_walk, "walk_call", return_value=found), \
                mock.patch.object(rid_entries, "ENTRIES", {
                    "some_call": self.ENTRY, "skeleton_set_bone_transforms_2d": self.ENTRY}), \
                mock.patch.object(rid_entries, "NOT_WALKED", {}), \
                mock.patch.object(rid_entries, "NOT_SHOWN", listed or {}), \
                mock.patch.object(fork_layouts.rid_owners, "find", side_effect=owners):
            return fork_layouts.private_rid_calls(context)[1]

    def assert_fails(self, why: str, found: list, **how) -> None:
        with self.assertRaisesRegex(fork_layouts.Unproved, why):
            self.judge(found, **how)

    def test_batch_is_walked_only_when_the_engine_declares_it(self):
        self.assertIn("1 of 1 calls", self.judge(walks()))
        self.assertIn("2 of 2 calls", self.judge(walks(), batch=True))

    def test_a_call_that_writes_where_its_entry_says(self):
        self.assertIn("1 of 1 calls", self.judge(walks()))
        stored = {(0x40, ("unnamed", "0x8(%rax)"), 0, 8)}
        self.assertIn("1 of 1 calls", self.judge(walks(queued={"writes": stored})))

    def test_a_limit_the_call_stops_at_is_one_its_owner_codes(self):
        proven, unlimited = {(0x10, "owner", 8)}, {(0x30, "unlimited", 8)}
        self.assertIn("1 of 1 calls", self.judge(walks(call={"guards": proven}, queued={"guards": proven})))
        why = "some_call: the index is turned down at a limit not shown.*no coded limit"
        self.assert_fails(why, walks(call={"guards": unlimited}))
        # One that only the queued command compares with.
        self.assert_fails(why, walks(queued={"guards": unlimited}))

    def test_what_the_walk_cannot_follow(self):
        found = walks(queued={"problems": {(0x30, "address made from the RID", "(%rax)")}})
        self.assert_fails("some_call: address made from the RID", found)

    def test_a_write_the_entry_does_not_name(self):
        stray = {(0x40, ("global",), 0x5000, 8)}
        self.assert_fails("names no write: global\\+0x5000", walks(queued={"writes": stray}))

    def test_a_command_that_does_not_take_it(self):
        self.assert_fails("does not take the RID", walks(call={"writes": set()}))

    def test_a_call_listed_as_not_shown(self):
        found = walks(queued={"problems": {(0x30, "too many states", "")}})
        listed = {"some_call": {rid_entries.FORK: rid_entries.NotShown(frozenset({"too many states"}))}}
        self.assertIn("0 of 1 calls", self.judge(found, listed=listed))
        # On the other engine it has to hold.
        self.assert_fails("too many states", found, listed=listed, official=True)
        # The list stays true: one that holds is reported.
        self.assert_fails("now reports nothing", walks(), listed=listed)
        # And so is one the walk now stops at something else, alone or besides.
        other = (0x30, "address made from the RID", "(%rax)")
        for problems in ({other}, {other, (0x30, "too many states", "")}):
            self.assert_fails("listed as not shown for too many states, but the walk reports address",
                              walks(queued={"problems": problems}), listed=listed)

    def test_a_listed_call_writes_what_the_list_names(self):
        too_many, stray = {(0x30, "too many states", "")}, {(0x40, ("global",), 0x5000, 8)}

        def listed(*writes: tuple) -> dict:
            return {"some_call": {rid_entries.FORK: rid_entries.NotShown(
                frozenset({"too many states"}), frozenset(writes))}}

        wrote = walks(queued={"problems": too_many, "writes": stray})
        self.assertIn("0 of 1 calls", self.judge(wrote, listed=listed(("global", 0x5000, 8))))
        self.assert_fails("names writes to nowhere, and the walk finds global\\+0x5000", wrote,
                          listed=listed())
        self.assert_fails("names writes to global\\+0x5000.*finds none", walks(queued={"problems": too_many}),
                          listed=listed(("global", 0x5000, 8)))
        self.assert_fails("does not take the RID", walks(call={"writes": set()}, queued={"problems": too_many}),
                          listed=listed())


# The holder of the made-up storage object.
HOLDER = 0x9000
LOAD = [f"mov {HOLDER:#x}(%rip),%rdi", "mov (%rdi),%rax"]


def queued(offset: int) -> list[str]:
    return [f"mov {HOLDER:#x}(%rip),%r14", "mov %r14,0x10(%rax)", f"movq ${offset + 1:#x},0x18(%rax)"]


class Code:
    """A made-up engine: functions as instruction lines, and vtables over them."""

    def __init__(self) -> None:
        self.functions: dict[int, list[str]] = {}
        self.calls: dict[int, list[int]] = {}
        self.tables: dict[str, list[int]] = {}

    def add(self, lines: list[str], callees: tuple = ()) -> int:
        address = 0x1000 + 0x100 * len(self.functions)
        self.functions[address] = lines
        self.calls[address] = list(callees)
        return address

    def body(self, function):
        out = []
        for i, line in enumerate(self.functions[function]):
            mnemonic, _, operands = line.partition(" ")
            out.append((function + i, mnemonic, operands))
        return out

    def callees(self, function):
        return self.calls[function]

    def vtable(self, name):
        return self.tables[name]

    def context(self, methods: dict[str, int]) -> fork_layouts.Context:
        return fork_layouts.Context(self, list(methods.values()), {},
                                    {key: i for i, key in enumerate(methods)}, lambda _family: HOLDER)


ZERO_BOX = ["pxor %xmm0,%xmm0", "movq $0x0,0x10(%rdi)", "mov %rdi,%rax", "movups %xmm0,(%rdi)", "ret"]


def particles_engine(**edit) -> fork_layouts.Context:
    """Dummy slots: destructors, allocate 0x10, initialize 0x18, free 0x20, set_mode 0x28,
    request_process 0x30, a getter no call reaches 0x38. `rd` and `gl` name the slots where that
    renderer releases an owner entry."""
    code = Code()
    create = code.add(LOAD + ["call *0x10(%rax)", f"mov {HOLDER:#x}(%rip),%rsi", "mov $0x19,%edx",
                              "call 2000"])
    set_mode = code.add(queued(edit.get("queued", 0x28)) + LOAD + ["jmp *0x28(%rax)"])
    request = code.add(LOAD + ["jmp *0x30(%rax)"])
    add = code.add(["jmp 3000"], (request,))
    dummy = [["ret"], ["mov $0x8,%esi", "jmp 4000"], fork_layouts.NULL_RID, ["ret"], ["ret"], ["ret"], ["ret"],
             ZERO_BOX]
    for index, lines in edit.get("dummy", {}).items():
        dummy[index] = lines
    code.tables[fork_layouts.DUMMY_CLASSES["particles"]] = [code.add(lines) for lines in dummy]
    for renderer, mangled in fork_layouts.PARTICLE_STORAGE_CLASSES.items():
        retire = ["movl $0xffffffff,0x2f0(%rax)", "ret"]
        released = edit.get(renderer, (4,))
        code.tables[mangled] = [code.add(retire if index in released else ["ret"]) for index in range(8)]
    return code.context({"particles_create": create, "particles_set_mode": set_mode,
                         "canvas_item_add_particles": add})


def canvas_engine(**edit) -> fork_layouts.Context:
    """Dummy slots: allocate 0x0, initialize 0x8, free 0x10, set_channel 0x18."""
    code = Code()
    initialize = code.add(LOAD + ["jmp *0x8(%rax)"])
    create = code.add(LOAD + ["call *(%rax)"], (initialize,))
    channel = code.add(LOAD + ["jmp *0x18(%rax)"])
    dummy = [fork_layouts.NULL_RID, ["ret"], ["ret"], ["ret"]]
    for index, lines in edit.get("dummy", {}).items():
        dummy[index] = lines
    code.tables[fork_layouts.DUMMY_CLASSES["texture"]] = [code.add(lines) for lines in dummy]
    for renderer, mangled in fork_layouts.STORAGE_CLASSES.items():
        max_alloc = fork_layouts.CANVAS_OWNERS[renderer] + fork_layouts.OWNER_MAX_ALLOC
        retire = ["movl $0xffffffff,0x38(%rdx)", f"cmp {max_alloc:#x}(%rdi),%ebp", "ret"]
        table = [["ret"]] * 4
        table[0], table[edit.get(renderer, 2)] = retire, retire
        code.tables[mangled] = [code.add(lines) for lines in table]
    return code.context({"canvas_texture_create": create, "canvas_texture_set_channel": channel})


class Shims(unittest.TestCase):
    def test_particles_shim_needs_empty_dummy_functions(self):
        verdict, seen = fork_layouts.particles_shim(particles_engine())
        self.assertEqual(verdict, "matches", seen)
        writes = ["movl $0x1,(%rdi)", "ret"]
        for name, dummy in (("allocate returns something else", {2: ["mov $0x1,%eax", "ret"]}),
                            ("initialize writes", {3: writes}),
                            ("a slot no call reaches writes", {4: writes}),
                            ("a setter returns a value", {5: ["xor %eax,%eax", "ret"]})):
            verdict, seen = fork_layouts.particles_shim(particles_engine(dummy=dummy))
            self.assertEqual(verdict, "refuse", f"{name}: {seen}")

    def test_a_particles_slot_that_is_not_shown_empty_is_refused(self):
        stored = [line for line in ZERO_BOX if line != "mov %rdi,%rax"]
        for name, dummy in (("free has no instructions", {4: []}),
                            ("free writes a field", {4: ["movq $0x0,(%rdi)", "ret"]}),
                            ("free stores an unzeroed register", {4: ["movups %xmm0,0x58(%rdi)", "ret"]}),
                            ("free returns a zeroed box", {4: ZERO_BOX}),
                            ("a slot has no instructions", {7: []}),
                            ("a box is not returned", {7: stored}),
                            ("a box is stored before it is zeroed", {7: ZERO_BOX[1:]}),
                            ("the box's address is then cleared", {7: ZERO_BOX[:-1] + ["xor %eax,%eax", "ret"]}),
                            ("a function does not return", {7: ["xor %eax,%eax"]}),
                            ("a delete past the destructor slots",
                             {1: ["ret"], 4: ["mov $0x8,%esi", "jmp 4000"]})):
            verdict, seen = fork_layouts.particles_shim(particles_engine(dummy=dummy))
            self.assertEqual(verdict, "refuse", f"{name}: {seen}")

    def test_the_slot_after_initialize_must_release_an_entry_in_both_renderers(self):
        for edit in ({"rd": (6,)}, {"gl": (6,)}, {"rd": (), "gl": ()}):
            with self.assertRaises(fork_layouts.Unproved, msg=edit):
                fork_layouts.particles_shim(particles_engine(**edit))
        verdict, seen = fork_layouts.particles_shim(particles_engine(rd=(4, 7), gl=(4,)))
        self.assertEqual(verdict, "matches", seen)
        verdict, seen = fork_layouts.particles_shim(particles_engine(rd=(4, 7), gl=(4, 7)))
        self.assertEqual(verdict, "refuse", seen)

    def test_the_queued_call_must_name_the_direct_slot(self):
        with self.assertRaises(fork_layouts.Unproved):
            fork_layouts.particles_shim(particles_engine(queued=0x30))

    def test_canvas_texture_shim_needs_empty_dummy_functions(self):
        verdict, seen = fork_layouts.canvas_texture_shim(canvas_engine())
        self.assertEqual(verdict, "matches", seen)
        for name, dummy in (("allocate returns something else", {0: ["mov $0x1,%eax", "ret"]}),
                            ("free writes", {2: ["movl $0x1,(%rdi)", "ret"]}),
                            ("a setter calls", {3: ["call 5000", "ret"]})):
            verdict, seen = fork_layouts.canvas_texture_shim(canvas_engine(dummy=dummy))
            self.assertEqual(verdict, "refuse", f"{name}: {seen}")

    def test_the_renderers_must_free_at_one_slot(self):
        with self.assertRaises(fork_layouts.Unproved):
            fork_layouts.canvas_texture_shim(canvas_engine(gl=3))


# -- engines -----------------------------------------------------------------------------


# The checks each headless shim rests on, written out: a check dropped from the verifier's list fails here.
SHIMS = {
    "headless skeleton shim": ("private-rid-free", "private-rid-calls"),
    "headless particles shim": ("headless-particles-shim", "private-rid-free", "private-rid-calls"),
    "headless CanvasTexture shim": ("headless-canvas-texture-shim", "private-rid-free", "private-rid-calls"),
}


def judged(forked: bool, **changed: str | None) -> tuple[list[str], list[str]]:
    """verify()'s failures and printed lines when the layout checks give these verdicts (None: the check
    is missing). The engine's disassembly, registrations and record are made up: no engine file."""
    insertions = verify_fork.load_insertions(insertion_paths()[0]) if forked else None
    verdicts = {name: "matches" for name, _function in fork_layouts.CHECKS}
    if forked:
        verdicts["canvas-texture-create"] = "refuse"  # the forked engine's only refusal
    verdicts.update({name.replace("_", "-"): verdict for name, verdict in changed.items()})
    layouts = [(name, verdict, "seen") for name, verdict in verdicts.items() if verdict is not None]
    table = base_table()
    if forked:
        table = verify_fork.apply_insertions(table, insertions["insertions"])
    registrations = {entry["name"]: {("virtual", entry["slot"])}
                     for entry in (insertions["insertions"] if forked else [])}
    evidence = types.SimpleNamespace(
        slot_count=verify_fork.OBJECT_PREFIX + len(verify_fork.new_virtuals(table)),
        registrations=registrations, concrete=[], storage_global=None,
        judge=lambda _name, _slot: ("registration", ""))
    image = types.SimpleNamespace(build_id=lambda: insertions["build_id"] if forked else "0" * 40)
    version = insertions["version_string"] if forked else verify_fork.BASE_VERSION_STRING
    printed = io.StringIO()
    with tempfile.TemporaryDirectory() as folder, \
            mock.patch.object(verify_fork.fork_binary, "Binary",
                              return_value=types.SimpleNamespace(image=image)), \
            mock.patch.object(verify_fork, "engine_version_string", return_value=version), \
            mock.patch.object(verify_fork, "Evidence", return_value=evidence), \
            mock.patch.object(verify_fork.fork_layouts, "Context"), \
            mock.patch.object(verify_fork.fork_layouts, "check", return_value=layouts), \
            mock.patch.object(verify_fork, "build_record", return_value=({"slots": []}, None)), \
            contextlib.redirect_stdout(printed):
        engine = write_json(folder, "engine", {})
        failures = verify_fork.verify(argparse.Namespace(
            binary=engine, out=os.path.join(folder, "out"), insertions=None, no_insertions=not forked,
            table=None, keep_listing=True))
    return failures, printed.getvalue().splitlines()


class ShimRefusals(unittest.TestCase):
    """A headless shim is refused when a check it rests on is missing or does not match."""

    def test_every_check_matching_leaves_all_shims_on(self):
        for forked in (True, False):
            failures, printed = judged(forked)
            self.assertEqual(failures, [], forked)
            for shim in SHIMS:
                self.assertNotIn(f"refused on a fork: {shim}", printed)

    def cases(self) -> list:
        return [(shim, check, verdict) for shim, needs in SHIMS.items() for check in needs
                for verdict in (None, "UNPROVED", "refuse")]

    def test_on_a_fork(self):
        for shim, check, verdict in self.cases():
            with self.subTest(shim=shim, check=check, verdict=verdict or "missing"):
                failures, printed = judged(True, **{check.replace("-", "_"): verdict})
                self.assertIn(f"refused on a fork: {shim}", printed)
                differs = [f for f in failures if f.startswith("profile: it refuses ")]
                self.assertEqual(len(differs), 1, failures)
                self.assertIn(shim, differs[0].split("this engine needs ")[1])

    def test_on_the_official_build(self):
        for shim, check, verdict in self.cases():
            with self.subTest(shim=shim, check=check, verdict=verdict or "missing"):
                failures, _printed = judged(False, **{check.replace("-", "_"): verdict})
                self.assertIn(f"profile: it leaves the {shim} on without its checks", failures)


class NotShownLines(unittest.TestCase):
    """What verify() prints of the private RID proof, against the lists it comes from."""

    def test_every_line_is_printed(self):
        for forked, engine in ((True, rid_entries.FORK), (False, rid_entries.OFFICIAL)):
            _failures, printed = judged(forked)
            listed = {label: str(why[engine]) for label, why in rid_entries.NOT_SHOWN.items() if engine in why}
            listed.update(rid_entries.NOT_WALKED)
            self.assertTrue(listed)
            calls = "not shown: the private RID in "
            self.assertCountEqual([line for line in printed if line.startswith(calls)],
                                  [f"{calls}{label}: {why}" for label, why in listed.items()])
            walk_line = "not shown: the walk assumes: "
            self.assertTrue(rid_walk.ASSUMPTIONS)
            self.assertEqual([line for line in printed if line.startswith(walk_line)],
                             [walk_line + each for each in rid_walk.ASSUMPTIONS])
            unnamed = "not shown: where these calls store the private RID, at places the walk cannot name: "
            stored = [line for line in printed if line.startswith(unnamed)]
            self.assertEqual(len(stored), 1)
            self.assertEqual(stored[0][len(unnamed):].split(", "),
                             [label for label in rid_entries.stored_unnamed() if label not in listed])
            for later in ("not shown: the material lookup of canvas_item_set_material's private RID",
                          "not shown: what else reads a stored private RID later"):
                self.assertEqual(sum(line.startswith(later) for line in printed), 1, later)

    def test_the_list_opens_by_saying_what_it_is(self):
        head = ("these checks are a hand-made model of the instructions, tested on made-up listings and "
                "on the two engines; they are evidence, not a complete proof")
        for forked, official in ((True, False), (False, True), (False, False)):
            self.assertEqual(raw_reads.report({}, forked, official)[0], head)

    def test_both_engines_list_the_assumptions_and_the_gaps(self):
        calls = ("canvas_item_set_instance_shader_parameter, global_shader_parameter_add, "
                 "global_shader_parameter_set, global_shader_parameter_set_override, "
                 "instance_geometry_set_shader_parameter, material_set_param")
        for forked in (True, False):
            _failures, printed = judged(forked)
            for words in (("lightmap instances and occluders", "stops there"),
                          ("inside an Array given as a Variant", "type 23", f"what {calls} do"),
                          ("construction trace", "address it cannot name", "call it does not follow"),
                          ("construction trace", "indirect jump is taken as a tail call"),
                          ("construction trace", "stores none of its owner's four fields is left out")):
                found = [line for line in printed
                         if line.startswith("not shown: ") and all(word in line for word in words)]
                self.assertEqual(len(found), 1, f"forked={forked}: {words}")

    def test_an_unjudged_engine_gets_none(self):
        self.assertFalse([line for line in raw_reads.report({}, False, False) if "private RID" in line])


def run(name: str, engine: str, out: str, *options: str) -> tuple[str, int, str]:
    done = subprocess.run([WRAPPER, engine, "--out", out, *options],
                          capture_output=True, text=True, check=False)
    return name, done.returncode, done.stdout + done.stderr


def share_listing(source: str, out: str) -> str:
    os.makedirs(out)
    for name in ("listing.s", "listing.sha256"):
        os.link(os.path.join(source, name), os.path.join(out, name))
    return out


def blind_free(engine: str, out: str) -> str:
    """Why the free check fails on an engine `run` left its listing and table of, when no comparison
    of the RID's index is decided."""
    table = load_abi_table(os.path.join(out, "table.json"), "RenderingServer", set())
    binary = fork_binary.Binary(engine, os.path.join(out, "listing.s"), True)
    server = verify_fork.server_slots(verify_fork.new_virtuals(table), verify_fork.OBJECT_PREFIX)
    context = fork_layouts.Context(binary, binary.vtable(verify_fork.CONCRETE), {}, {}, None, server)
    try:
        return fork_layouts.private_rid_free(context, blind=True)[0]
    except fork_layouts.Unproved as exc:
        return str(exc)


def engine_cases(fork: str, official: str) -> int:
    scratch = os.path.join(ROOT, "..", "artifacts", "fork-calibration")
    os.makedirs(scratch, exist_ok=True)
    failed = 0
    with tempfile.TemporaryDirectory(prefix="self-test-", dir=scratch) as folder:
        first, second = os.path.join(folder, "fork"), os.path.join(folder, "official")
        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
            passing = [
                pool.submit(run, "fork passes", fork, first, "--keep-listing"),
                pool.submit(run, "official 4.7.2 passes", official, second,
                            "--no-insertions", "--keep-listing"),
            ]
            shims = ("layout headless-particles-shim: matches",
                     "layout headless-canvas-texture-shim: matches")
            shims += ("layout private-rid-free: matches",)
            # The dummy owners without a limit: named, and on the official build alone.
            dummies = ", ".join(rid_owners.OFFICIAL_UNLIMITED.values())
            refused = ("refused on a fork: audio hooks\n",
                       "refused on a fork: CanvasTexture storage lookup\n")
            results = [(job.result(), True, expected)
                       for job, expected in zip(passing, (shims + refused, shims + (f"that {dummies} keep",)))]
            if results[0][0][1] == 0:
                insertions = verify_fork.load_insertions(insertion_paths()[0])
                with open(os.path.join(first, "table.json"), encoding="utf-8") as handle:
                    live = json.load(handle)
                outs = [share_listing(first, os.path.join(folder, f"case{i}")) for i in range(3)]
                # Inside --out, under the name of the generated table: the run must leave it alone.
                shifted = write_json(outs[0], "table.json", shifted_table(live))
                with open(shifted, "rb") as handle:
                    supplied = handle.read()
                missing = write_json(folder, "missing.json", dict(
                    insertions, insertions=omit_viewport_insertion(insertions["insertions"])))
                other = write_json(folder, "other-build.json", dict(
                    insertions, build_id="0" * 40))
                cases = [
                    ("table shifted by one fails", ("--table", shifted),
                     ("FAILED: call ", "is registered for slot(s)")),
                    ("missing insertion fails", ("--insertions", missing),
                     ("FAILED: call ", "FAILED: table: it declares")),
                    ("another build ID fails", ("--insertions", other),
                     ("FAILED: identity: build ID is",)),
                ]
                jobs = [(pool.submit(run, name, fork, out, *options), expected)
                        for out, (name, options, expected) in zip(outs, cases)]
                results += [(job.result(), False, expected) for job, expected in jobs]
                with open(shifted, "rb") as handle:
                    kept = handle.read() == supplied
                failed += not kept
                print(f"{'ok' if kept else 'FAIL'}: the supplied table is left as it was")
        for (name, engine, out), ((_name, status, _output), _passes, _expected) in zip(
                (("fork", fork, first), ("official 4.7.2", official, second)), results):
            if status != 0:
                continue  # reported below
            why = blind_free(engine, out)
            ok = "address made from the RID" in why and "too many states" not in why
            failed += not ok
            print(f"{'ok' if ok else 'FAIL'}: control: with no comparison decided, the free check fails on "
                  f"{name}" + ("" if ok else f": {why}"))
        for (name, status, output), passes, expected in results:
            found = all(text in output for text in expected)
            if passes:
                ok = status == 0 and "\nresult: passed" in output and found
            else:
                ok = status == 1 and found
            failed += not ok
            print(f"{'ok' if ok else 'FAIL'}: {name} (exit {status})")
            if not ok:
                print("\n".join([line for line in output.splitlines() if "FAILED" in line][:8]
                                or output.splitlines()[-8:]))
        if len(results) < 5:
            print("FAIL: the failing cases did not run: the fork did not pass")
            failed += 1
    return failed


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--synthetic", action="store_true")
    parser.add_argument("--fork", default=os.environ.get("GRC_FORK_ENGINE"))
    parser.add_argument("--official", default=os.environ.get("GRC_OFFICIAL_ENGINE") or OFFICIAL)
    args = parser.parse_args()
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    if not unittest.TextTestRunner().run(suite).wasSuccessful():
        return 1
    if args.synthetic:
        print("self-test-fork-calibration: synthetic part passed")
        return 0
    absent = [name for name, path in (("forked engine", args.fork), ("official 4.7.2", args.official))
              if not path or not os.path.isfile(path)]
    if absent:
        print(f"self-test-fork-calibration: NOT RUN: no file for the {' and the '.join(absent)}")
        return NOT_RUN
    failed = engine_cases(args.fork, args.official)
    print(f"self-test-fork-calibration: {'FAILED, ' + str(failed) + ' case(s)' if failed else 'passed'}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
