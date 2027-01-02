"""Every place the capture reads engine memory by offset, and what shows each on a forked engine.

A call through a proven vtable slot or through the GDExtension interface needs no layout.
Everything else does: GROUPS says which engine fact each such read needs and which
fork_layouts check shows it, and INVENTORY counts the reads per source file.
test/raw-read-source-test.py and verify_fork.py compare INVENTORY with capture/src, so a new
read fails until it is listed here with its proof or the feature to refuse.

The scan matches the idioms the sources use (READ and STAND_IN). A read written some other
way is not seen. Sources for other platforms are left out: a fork is Linux x86-64.

The RenderingServer object is read in one place only: its first word, the vtable pointer.
No member of RenderingServerDefault and no byte of its command queue is read.
"""

from __future__ import annotations

import os
import re

import rid_entries
import rid_owners
import rid_walk

SRC = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "src"))

# A memory copy out of an address into a local, a dereferenced or casted vtable pointer, and
# the capture's own readers of engine memory. `memcpy(&bits, &value, ...)` reads a local.
READ = re.compile(
    r"\bmemcpy\s*\(\s*&[^,;]+,(?!\s*&)"
    r"|\*\s*static_cast<[^;()<>]*\*\*>\s*\("
    r"|\breinterpret_cast<\s*void\s*\*\*\s*>"
    r"|\b(?:read_vptr|publish_vptr|storage_vptr|safe_read_self|cowdata_size|cowdata_refcount)\s*\("
    r"|\bword\s*\(\s*(?:reader|r|m)\s*,")
# abi.h's stand-ins for engine types: a hook that takes one reads the engine's object by offset.
STAND_IN = re.compile(r"\bVector<|\bSurfaceData(?:Prefix|411)\b")
OTHER_PLATFORM = re.compile(r"^(rs_platform|pe_image|macho_image|alloc_|rs_sha)|_(win32|darwin)")

# group: (engine fact needed, fork_layouts checks that show it, feature refused on a fork)
GROUPS = {
    "vtable": (
        "the Itanium C++ ABI (vtable pointer at offset 0, RTTI before the slots) and the slot "
        "table; the slots are shown call by call above", (), None),
    "vector": (
        "Vector's pointer at +8 and the CowData header before the elements",
        ("cowdata-header",), None),
    "surface-data": (
        "RenderingServer::SurfaceData's stride and field offsets",
        ("surface-data-stride", "surface-data-fields"), None),
    "canvas-storage": (
        "the CanvasTexture storage object, its owner and its entries",
        ("canvas-texture-storage", "canvas-texture-create"), None),
    "audio": (
        "members of the audio driver, the audio server and their streams", (), "audio hooks"),
    "own": ("none: the capture's own values, or a carrier module's table", (), None),
}

# source file: (reads matched by READ, whether it names a stand-in type, groups)
INVENTORY: dict[str, tuple[int, bool, tuple[str, ...]]] = {
    "abi.h": (3, True, ("vector", "surface-data")),
    "audio_driver_assets.cpp": (1, False, ("audio",)),
    "audio_driver_hook.cpp": (2, False, ("audio",)),
    "audio_driver_probe.cpp": (12, False, ("audio",)),
    "audio_driver_sample.cpp": (1, False, ("audio",)),
    "calib.cpp": (4, False, ("vtable",)),
    "calib_derive.cpp": (8, False, ("vtable",)),
    "calib_live.cpp": (2, False, ("vtable",)),
    "entry_arm.cpp": (2, False, ("vtable",)),
    "entry_start.cpp": (1, False, ("vtable",)),
    "hooks_canvas.cpp": (0, True, ("vector",)),
    "hooks_internal.h": (1, True, ("own", "vector")),
    "hooks_lean.cpp": (0, True, ("vector",)),
    "hooks_meshes.cpp": (0, True, ("vector", "surface-data")),
    "hooks_particles.cpp": (0, True, ("vector",)),
    "rs_adopt_census.cpp": (2, False, ("vector",)),
    "rs_adopt_textures.cpp": (6, False, ("vector",)),
    "rs_canvas_texture_derive.cpp": (25, False, ("canvas-storage",)),
    "rs_canvas_texture_derive.h": (1, False, ("canvas-storage",)),
    "rs_canvas_texture_resolver.cpp": (14, False, ("canvas-storage",)),
    "rs_canvas_texture_resolver_gd.cpp": (3, False, ("canvas-storage",)),
    "rs_carrier_ext.cpp": (1, False, ("own",)),
    "rs_mirror_meshes.cpp": (2, False, ("own",)),
    "rs_rigid3d_scene.h": (2, False, ("own",)),
    "rs_variant.cpp": (0, True, ("vector",)),
    "vtable.cpp": (8, False, ("vtable",)),
}

# The first line of the printed list, on every engine.
HEAD = ("these checks are a hand-made model of the instructions, tested on made-up listings and on the "
        "two engines; they are evidence, not a complete proof")

# Engine behaviour a feature rests on that no check reads from the binary, on either engine.
NOT_SHOWN = {
    "free() of a headless shim's private RID (CanvasTexture, particles or skeleton)":
        "that lightmap instances and occluders, whose construction codes no limit, keep max_alloc below "
        "2^31, which private-rid-free assumes without one, and that an owner whose construction codes a "
        "chunk limit has an allocator that stops there, as the engine's source does",
}

# What the construction trace, which names the object in each global and reads each owner's limit,
# does not see.
TRACE_LIMITS = (
    "a write through an address it cannot name leaves nothing unknown, and what a call it does not "
    "follow writes is not seen",
    "an indirect jump is taken as a tail call, so the code a jump table leads to is not traced",
    "an object that stores none of its owner's four fields is left out, taken for a destructor",
)


def rid_not_shown(official: bool) -> list[str]:
    """What private-rid-free and private-rid-calls leave unshown about a headless shim's private
    RID, a line each: the calls, what happens to a stored RID later, and what the walk assumes."""
    listed = rid_entries.not_shown(rid_entries.OFFICIAL if official else rid_entries.FORK)
    lines = [f"the private RID in {label}: {why}" for label, why in listed.items()]
    lines.append("where these calls store the private RID, at places the walk cannot name: "
                 + ", ".join(label for label in rid_entries.stored_unnamed() if label not in listed))
    lines.append("the material lookup of canvas_item_set_material's private RID, which the renderer does "
                 "later: not followed")
    lines.append("what else reads a stored private RID later: taken from the official engine source, not "
                 "read from the binary")
    lines.append("a private RID inside an Array given as a Variant: the walk reads a Variant only as one "
                 f"RID (type 23), so what {', '.join(rid_entries.variant_calls())} do with an array of "
                 "textures is neither walked nor listed")
    lines += [f"the walk assumes: {assumption}" for assumption in rid_walk.ASSUMPTIONS]
    return lines + [f"in the construction trace, {limit}" for limit in TRACE_LIMITS]


def stripped(text: str) -> str:
    """Source without comments and string literals."""
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return re.sub(r'"(?:\\.|[^"\\\n])*"', '""', text)


def scan(folder: str = SRC) -> dict[str, tuple[int, bool]]:
    """(reads, stand-in named) for every source file that has either."""
    found = {}
    for name in sorted(os.listdir(folder)):
        if not name.endswith((".h", ".hpp", ".cpp", ".cc")) or OTHER_PLATFORM.search(name):
            continue
        with open(os.path.join(folder, name), encoding="utf-8", errors="replace") as handle:
            source = stripped(handle.read())
        reads, stand_in = len(READ.findall(source)), bool(STAND_IN.search(source))
        if reads or stand_in:
            found[name] = (reads, stand_in)
    return found


def unlisted(folder: str = SRC) -> list[str]:
    """How the sources differ from INVENTORY."""
    found = scan(folder)
    listed = {name: entry[:2] for name, entry in INVENTORY.items()}
    out = []
    for name in sorted(found.keys() | listed.keys()):
        have, want = found.get(name, (0, False)), listed.get(name, (0, False))
        if have != want:
            out.append(f"{name}: {have[0]} reads, stand-in {'named' if have[1] else 'absent'}; "
                       f"listed {want[0]} and {'named' if want[1] else 'absent'}")
    return out


def report(verdicts: dict[str, str], forked: bool, official: bool = False) -> list[str]:
    """HEAD, then one line per group of reads: the fact it needs and what shows it, given each
    fork_layouts check's verdict; then what is not shown, on a fork and on the official build,
    which also lists its own dummy owners."""
    lines = [HEAD]
    for group, (fact, checks, refused) in GROUPS.items():
        files = sorted(name for name, entry in INVENTORY.items() if group in entry[2])
        if refused:
            shown = f"refused on a fork: {refused}"
        elif checks:
            shown = ", ".join(f"{check} {verdicts.get(check, 'UNPROVED')}" for check in checks)
        else:
            shown = "no layout check needed"
        lines.append(f"read {group}: {fact} [{shown}] in {', '.join(files)}")
    if forked or official:
        lines += [f"not shown: {behaviour}: {why}" for behaviour, why in NOT_SHOWN.items()]
    if official:
        named = ", ".join(rid_owners.OFFICIAL_UNLIMITED.values())
        lines.append(f"not shown: free() of a headless shim's private RID (CanvasTexture, particles or "
                     f"skeleton): that {named} keep max_alloc "
                     f"below 2^31: the official dummy renderer constructs their owners with chunk_limit 0, "
                     f"so it would take 2^31 live entries in one owner to reach the index")
    if forked or official:
        lines += [f"not shown: {line}" for line in rid_not_shown(official)]
    return lines
