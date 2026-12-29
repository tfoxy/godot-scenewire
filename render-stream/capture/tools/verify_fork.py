#!/usr/bin/env python3
"""Judge whether the capture's RenderingServer slot table holds for an x86-64 Linux engine.

Reads the engine file only. Every wanted call needs evidence from the binary that does not
come from the table or the insertion file:

  registration        the script method of that name binds the virtual at that slot
  registration-as     the same, under another script name (draw is force_draw)
  adapter-call        the script method binds an argument adapter whose one virtual call
                      on `this` is that slot
  error-report        the slot's own method, or a function it calls, reports errors under
                      that name, and no other slot of the table does
  storage-errors      the slot's method reads the storage object's global and calls
                      virtuals that report these names, in both renderers, and no other
                      slot of the table does

A call with no such evidence fails. fork_layouts.py then judges the private layouts the
capture reads and the dummy storage its headless shims rest on; one that nothing shows, and
no refused feature covers, fails too.
raw_reads.py ties each read of engine memory in the capture sources to one of those checks
or to a refusal, and a source that reads more than it lists fails. Nothing here enables an
engine: the capture selects by its own profiles.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys

import fork_binary
import fork_layouts
import raw_reads
from calibrate import (
    CalibrationError,
    build_record,
    engine_version_string,
    format_abi_table,
    load_abi_table,
    sha256_file,
    wanted_aliases,
    wanted_indices,
)

CALIBRATION = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "..", "calibration"))
BASE_TABLE = "godot-4.7.2-rendering-server.json"
BASE_VERSION_STRING = "Godot Engine v4.7.2.stable.official"
INSERTION_SCHEMA = "render-stream-fork-insertions/1"
# Object's virtuals, which every RenderingServer slot number includes.
OBJECT_PREFIX = 22
CONCRETE = "22RenderingServerDefault"
REGISTERED_AS = {"draw": "force_draw"}
# Calls that are not script methods under their own name and report no error themselves:
# the storage family each one drives and the storage methods it must reach.
STORAGE_PREFIXES = {"ParticlesStorage": "particles_set_", "MaterialStorage": "material_set_",
                    "TextureStorage": "texture_"}
STORAGE_CALLS = {
    "particles_set_seed": ("ParticlesStorage", ("particles_set_seed",)),
    "shader_create_from_code": ("MaterialStorage", ("shader_set_code", "shader_set_path_hint")),
    "material_create_from_shader": (
        "MaterialStorage",
        ("material_set_next_pass", "material_set_render_priority", "material_set_shader"),
    ),
}
RENDERERS = ("RendererRD", "GLES3")
# The feature each layout check keeps off when it says refuse.
REFUSABLE = {
    "canvas-texture-create": "CanvasTexture storage lookup",
    "headless-particles-shim": "headless particles shim",
    "headless-canvas-texture-shim": "headless CanvasTexture shim",
}
# The checks each headless shim rests on. The profile has no way to turn a shim off.
SHIM_CHECKS = {
    "headless skeleton shim": ("private-rid-free", "private-rid-calls"),
    "headless particles shim": ("headless-particles-shim", "private-rid-free", "private-rid-calls"),
    "headless CanvasTexture shim": ("headless-canvas-texture-shim", "private-rid-free", "private-rid-calls"),
}


class Refused(Exception):
    """An input that cannot be judged."""


# -- tables ------------------------------------------------------------------------------


def load_insertions(path: str) -> dict:
    try:
        with open(path, encoding="utf-8") as handle:
            data = json.load(handle)
        if data["schema"] != INSERTION_SCHEMA:
            raise ValueError("unsupported schema")
        if data["base_table"] != BASE_TABLE:
            raise ValueError("unsupported base table")
        slots = [entry["slot"] for entry in data["insertions"]]
        if any(type(slot) is not int or slot < OBJECT_PREFIX for slot in slots):
            raise ValueError("invalid slot")
        if slots != sorted(set(slots)):
            raise ValueError("slots must be ascending and distinct")
        for entry in data["insertions"]:
            if not isinstance(entry["name"], str) or type(entry["pure"]) is not bool:
                raise ValueError("invalid insertion")
        for key in ("version_string", "build_id", "live_table"):
            if not isinstance(data[key], str) or not data[key]:
                raise ValueError(f"missing {key}")
        return data
    except (OSError, ValueError, KeyError, TypeError) as exc:
        raise Refused(f"{path}: invalid insertion file: {exc}") from exc


def new_virtuals(table: dict) -> list[dict]:
    return [v for v in table["virtuals"] if not v["override"] and not v["destructor"]]


def apply_insertions(base: dict, insertions: list[dict]) -> dict:
    """The base table with each insertion at its absolute slot of the final table. A slot
    past the end, which only an incomplete insertion list has, appends; judging the table
    then reports the missing slots."""
    virtuals = list(base["virtuals"])
    for entry in insertions:
        index = entry["slot"] - OBJECT_PREFIX
        positions = [i for i, v in enumerate(virtuals) if not v["override"] and not v["destructor"]]
        if any(v["name"] == entry["name"] for v in virtuals):
            raise Refused(f"insertion {entry['name']}: the table already declares it")
        at = positions[index] if index < len(positions) else len(virtuals)
        # An insertion has no line in the header; it takes its predecessor's.
        line = virtuals[at - 1]["line"] if at else 1
        virtuals.insert(at, {"name": entry["name"], "pure": entry["pure"], "override": False,
                             "destructor": False, "line": line})
    table = dict(base, virtuals=virtuals)
    table["wanted_slots"] = wanted_indices(new_virtuals(table), 0, base["abstract_class"])
    table["wanted_slot_aliases"] = wanted_aliases(table["wanted_slots"])
    return table


def default_insertions(build_id: str | None) -> str | None:
    folder = os.path.join(CALIBRATION, "forks")
    if not os.path.isdir(folder):
        return None
    for name in sorted(os.listdir(folder)):
        path = os.path.join(folder, name)
        if name.endswith(".json") and load_insertions(path)["build_id"] == build_id:
            return path
    return None


# -- evidence for the calls --------------------------------------------------------------


class Evidence:
    def __init__(self, binary: fork_binary.Binary, names: list[str]) -> None:
        self.binary = binary
        self.concrete = binary.vtable(CONCRETE)
        self.slot_count = len(self.concrete)
        function = fork_binary.registration_function(binary, names)
        self.registrations = fork_binary.decode_registrations(
            binary, function, self.slot_count, OBJECT_PREFIX)
        self._reported: list[set[str]] | None = None
        self._storage: dict[tuple[str, str], list[set[str]]] = {}
        self._names: dict[int, set[str]] = {}

    def names_of(self, function: int) -> set[str]:
        if function not in self._names:
            self._names[function] = self.binary.reported_names(function)
        return self._names[function]

    def reported(self) -> list[set[str]]:
        """Per slot, the names the method and the functions it calls report under."""
        if self._reported is None:
            self._reported = []
            for function in self.concrete:
                found: set[str] = set()
                if function:
                    for each in [function, *self.binary.callees(function)]:
                        found |= self.names_of(each)
                self._reported.append(found)
        return self._reported

    def storage(self, renderer: str, family: str) -> list[set[str]]:
        """Per slot, the names reported by the virtuals of one storage class that the
        method calls or queues."""
        key = (renderer, family)
        if key not in self._storage:
            mangled = f"N{len(renderer)}{renderer}{len(family)}{family}E"
            table = self.binary.vtable(mangled)
            out = []
            for function in self.concrete:
                found: set[str] = set()
                if function:
                    for offset in fork_binary.interface_offsets(self.binary, function):
                        target = table[offset // 8] if offset % 8 == 0 and offset // 8 < len(table) else None
                        if target in self.binary.start_set:
                            found |= self.names_of(target)
                out.append(found)
            self._storage[key] = out
        return self._storage[key]

    def storage_global(self, family: str) -> int:
        """The global holding this storage object: the one most methods registered under
        the family's setter names read, and no method of the other family's setters does."""
        read = {}
        for each, prefix in STORAGE_PREFIXES.items():
            slots = [value for name, found in self.registrations.items() if name.startswith(prefix)
                     for kind, value in found if kind == "virtual"]
            read[each] = [self.binary.globals_loaded(self.concrete[slot]) for slot in slots]
        mine = read.pop(family)
        flat = [a for loaded in mine for a in loaded]
        theirs = {a for other in read.values() for loaded in other for a in loaded}
        own = {a for a in flat if flat.count(a) * 2 > len(mine) and a not in theirs}
        if len(own) != 1:
            raise CalibrationError(f"cannot tell the global of {family}: {len(own)} candidates")
        return own.pop()

    def judge(self, name: str, slot: int) -> tuple[str | None, str]:
        """(evidence kind, detail) for `name` at `slot`, or (None, why not)."""
        registered = REGISTERED_AS.get(name, name)
        found = self.registrations.get(registered, set())
        virtuals = sorted(value for kind, value in found if kind == "virtual")
        functions = sorted(value for kind, value in found if kind == "function")
        if virtuals:
            if virtuals != [slot] or functions:
                return None, f"{registered} is registered for slot(s) {virtuals}"
            if registered != name:
                return "registration-as", f"registered as {registered}"
            return "registration", ""
        if functions:
            calls = set()
            for function in functions:
                calls |= fork_binary.adapter_virtual_calls(self.binary, function)
            if calls == {slot}:
                return "adapter-call", "the registered adapter calls it on this"
            return None, f"the registered adapter calls slot(s) {sorted(calls)}"
        if name in STORAGE_CALLS:
            family, needed = STORAGE_CALLS[name]
            holder = self.storage_global(family)
            readers = {s for s, function in enumerate(self.concrete)
                       if function and holder in self.binary.globals_loaded(function)}
            for renderer in RENDERERS:
                owners = [s for s, names in enumerate(self.storage(renderer, family))
                          if s in readers and names >= set(needed)]
                if owners != [slot]:
                    return None, f"{renderer} {family} {'+'.join(needed)} is reached by slot(s) {owners}"
            return "storage-errors", f"{family} {'+'.join(needed)}, both renderers, one slot"
        owners = [s for s, names in enumerate(self.reported()) if name in names]
        if owners == [slot]:
            return "error-report", "one slot reports it"
        return None, f"no registration; the name is reported by slot(s) {owners}"


def server_slots(declared: list[dict], prefix: int) -> dict[str, list[int]]:
    """Method name -> its vtable slots, for every virtual the table declares."""
    out: dict[str, list[int]] = {}
    for index, entry in enumerate(declared):
        out.setdefault(entry["name"], []).append(prefix + index)
    return out


# -- what a fork must refuse -------------------------------------------------------------


def refused_features(verdicts: dict[str, str]) -> set[str]:
    """What the verdicts, and the reads no check covers, keep off on a fork."""
    checked = {REFUSABLE.get(name, name) for name, verdict in verdicts.items() if verdict == "refuse"}
    checked |= {shim for shim, needs in SHIM_CHECKS.items()
                if any(verdicts.get(check) != "matches" for check in needs)}
    return checked | {refused for _fact, _checks, refused in raw_reads.GROUPS.values() if refused}


def profile_refusals(source: str | None = None) -> set[str]:
    """What engine_profile.h refuses on the forked build: 4.7.2's fields with fork_of_472's
    assignments. It has no way to refuse the headless shims."""
    if source is None:
        with open(fork_layouts.PROFILE, encoding="utf-8") as handle:
            source = handle.read()
    base = source[source.index("inline constexpr EngineProfile kGodot472{"):]
    base = base[:base.index("\n};")]
    fork = source[source.index("constexpr EngineProfile fork_of_472()"):]
    fork = fork[:fork.index("\n}")]

    def field(name: str) -> str:
        found = re.search(rf"\bfork\.{name} = ([^;]+);", fork) or re.search(rf"\.{name} = ([^,]+),", base)
        return found[1].strip() if found else ""

    out = set()
    if field("audio_hooks") == "false":
        out.add("audio hooks")
    if field("canvas_storage_refusal") not in ("", '""', "{}"):
        out.add("CanvasTexture storage lookup")
    return out


# -- the command -------------------------------------------------------------------------


def write_live_table(path: str, insertions: dict | None) -> dict:
    """Write the table of this engine to `path` and return it."""
    base = load_abi_table(os.path.join(CALIBRATION, "abi", BASE_TABLE), "RenderingServer", set())
    table = apply_insertions(base, insertions["insertions"]) if insertions else base
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(format_abi_table(table))
    return table


def official_build(version: str, insertions: dict | None) -> bool:
    """Whether the engine is judged as the official 4.7.2 build: no insertions and its version string."""
    return insertions is None and version == BASE_VERSION_STRING


def same_file(a: str, b: str) -> bool:
    """Whether two paths lead to one file, by name once links are followed or by identity."""
    return os.path.realpath(a) == os.path.realpath(b) \
        or os.path.exists(a) and os.path.exists(b) and os.path.samefile(a, b)


def refuse_overwrite(args: argparse.Namespace) -> None:
    """A file the caller supplies is never one this run removes or writes."""
    written = ["listing.s", "listing.sha256", "record.json"] + ([] if args.table else ["table.json"])
    supplied = (("the engine", args.binary), ("--table", args.table), ("--insertions", args.insertions))
    for what, path in supplied:
        for name in written if path else []:
            if same_file(path, os.path.join(args.out, name)):
                raise Refused(f"{what} is the {name} this run writes in {args.out}: give it another --out")


def verify(args: argparse.Namespace) -> list[str]:
    """Print the report and return the failures."""
    refuse_overwrite(args)
    failures: list[str] = []
    out = args.out
    os.makedirs(out, exist_ok=True)
    listing = os.path.join(out, "listing.s")
    stamp = os.path.join(out, "listing.sha256")
    digest = sha256_file(args.binary)
    reuse = os.path.exists(listing) and os.path.exists(stamp) and open(stamp).read() == digest
    if not reuse and os.path.exists(stamp):
        os.remove(stamp)
    binary = fork_binary.Binary(args.binary, listing, reuse)
    with open(stamp, "w", encoding="utf-8") as handle:
        handle.write(digest)

    build_id = binary.image.build_id()
    version = engine_version_string(binary.image, "Godot Engine")
    insertion_path = args.insertions
    if insertion_path is None and not args.no_insertions:
        insertion_path = default_insertions(build_id)
    insertions = load_insertions(insertion_path) if insertion_path else None
    print(f"engine: {version} build_id={build_id}")
    print(f"insertions: {os.path.basename(insertion_path) if insertion_path else 'none'}")
    expected = insertions["version_string"] if insertions else BASE_VERSION_STRING
    if version != expected:
        failures.append(f"identity: version string is {version!r}, not {expected!r}")
    if insertions and build_id != insertions["build_id"]:
        failures.append(f"identity: build ID is {build_id}, not {insertions['build_id']}")

    # A table given with --table is the caller's evidence: nothing is generated that could replace it.
    if args.table:
        table_path = args.table
        table = load_abi_table(table_path, "RenderingServer", set())
    else:
        table_path = os.path.join(out, "table.json")
        table = write_live_table(table_path, insertions)
        if insertions:
            committed = os.path.join(CALIBRATION, "abi", insertions["live_table"])
            text = format_abi_table(table)
            if not os.path.exists(committed) or open(committed, encoding="utf-8").read() != text:
                failures.append(f"table: {insertions['live_table']} is not what the insertion file generates")

    declared = new_virtuals(table)
    evidence = Evidence(binary, sorted(v["name"] for v in declared))
    prefix = evidence.slot_count - len(declared)
    if prefix != OBJECT_PREFIX:
        failures.append(f"table: it declares {len(declared)} virtuals, the binary has "
                        f"{evidence.slot_count} slots ({evidence.slot_count - OBJECT_PREFIX} after Object's)")

    for entry in insertions["insertions"] if insertions else []:
        found = evidence.registrations.get(entry["name"], set())
        if found != {("virtual", entry["slot"])}:
            failures.append(f"insertion {entry['name']}: registration says {sorted(found)}, "
                            f"the file says slot {entry['slot']}")
        else:
            print(f"insertion {entry['slot']:3d} {entry['name']}: registration")

    counts: dict[str, int] = {}
    calls = {key: prefix + index for key, index in table["wanted_slots"].items()}
    for key in sorted(calls, key=calls.__getitem__):
        slot = calls[key]
        name = declared[table["wanted_slots"][key]]["name"]
        kind, detail = evidence.judge(name, slot)
        if kind is None:
            failures.append(f"call {name} at slot {slot}: {detail}")
            print(f"call {slot:3d} {name}: UNPROVED ({detail})")
        else:
            counts[kind] = counts.get(kind, 0) + 1
            print(f"call {slot:3d} {name}: {kind}" + (f" ({detail})" if detail else ""))
    summary = ", ".join(f"{kind} {count}" for kind, count in sorted(counts.items()))
    print(f"calls: {sum(counts.values())}/{len(calls)} proved ({summary})")

    layouts = fork_layouts.check(fork_layouts.Context(binary, evidence.concrete,
                                                      evidence.registrations, calls,
                                                      evidence.storage_global,
                                                      server_slots(declared, prefix),
                                                      official=official_build(version, insertions)))
    for name, verdict, seen in layouts:
        print(f"layout {name}: {verdict} ({seen})")
        if verdict == "UNPROVED":
            failures.append(f"layout {name}: {seen}")
    verdicts = {name: verdict for name, verdict, _seen in layouts}
    for line in raw_reads.report(verdicts, insertions is not None, official_build(version, insertions)):
        print(line)
    if insertions:
        refused, profile = refused_features(verdicts), profile_refusals()
        for feature in sorted(refused):
            print(f"refused on a fork: {feature}")
        if refused != profile:
            failures.append(f"profile: it refuses {sorted(profile)}, this engine needs {sorted(refused)}")
    elif official_build(version, insertions):
        # The official profile refuses nothing, so each shim needs its checks there too.
        failures += [f"profile: it leaves the {shim} on without its checks"
                     for shim in sorted(refused_features(verdicts) & SHIM_CHECKS.keys())]
    failures += [f"raw read not listed: {item}" for item in raw_reads.unlisted()]

    # The record holds addresses of this binary, so it stays in the ignored folder.
    record_args = argparse.Namespace(
        binary=args.binary, abi_table=table_path, abstract_class="RenderingServer",
        concrete_class="RenderingServerDefault", define=[], header=None, version_name="Godot Engine",
        flavor="template_release", arch=None)
    try:
        record, _derived = build_record(record_args, listing=listing)
    except CalibrationError as exc:
        failures.append(f"record and direct-call census: {exc}")
    else:
        with open(os.path.join(out, "record.json"), "w", encoding="utf-8") as handle:
            json.dump(record, handle, indent=2)
            handle.write("\n")
        devirtualized = [e["key"] for e in record.get("devirtualized_slots", [])]
        print(f"census: passed; devirtualized {devirtualized or 'none'}, "
              f"dropped families {record.get('dropped_families') or 'none'}")
        print(f"record: {len(record['slots'])} slots written to {os.path.join(out, 'record.json')}")

    if not args.keep_listing:
        os.remove(listing)
        os.remove(stamp)
    return failures


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("binary", nargs="?", help="the engine executable or export template")
    choice = parser.add_mutually_exclusive_group()
    choice.add_argument("--insertions", help="insertion file (default: the one with this build ID)")
    choice.add_argument("--no-insertions", action="store_true", help="judge the official 4.7.2 table")
    parser.add_argument("--table", help="judge this ABI table instead of the generated one")
    parser.add_argument("--out", help="ignored folder for the record (default: artifacts/fork-calibration/<name>)")
    parser.add_argument("--keep-listing", action="store_true", help="keep the disassembly for the next run")
    parser.add_argument("--write-table", metavar="INSERTIONS", help="write the live table of an insertion file")
    args = parser.parse_args(argv)
    try:
        if args.write_table:
            insertions = load_insertions(args.write_table)
            base = load_abi_table(os.path.join(CALIBRATION, "abi", BASE_TABLE), "RenderingServer", set())
            path = os.path.join(CALIBRATION, "abi", insertions["live_table"])
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(format_abi_table(apply_insertions(base, insertions["insertions"])))
            print(path)
            return 0
        if not args.binary:
            parser.error("the engine file is required")
        if not os.path.isfile(args.binary):
            raise Refused(f"no such file: {args.binary}")
        if args.out is None:
            args.out = os.path.join(CALIBRATION, "..", "..", "artifacts", "fork-calibration",
                                    sha256_file(args.binary)[:16])
        args.out = os.path.normpath(args.out)
        failures = verify(args)
    except (Refused, CalibrationError) as exc:
        print(f"FAILED: {exc}", file=sys.stderr)
        return 1
    for failure in failures:
        print(f"FAILED: {failure}")
    print(f"result: {'FAILED, ' + str(len(failures)) + ' finding(s)' if failures else 'passed'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
