"""The limit each RID owner is constructed with, read from the code that constructs its object.

RID_Alloc keeps elements_in_chunk, max_alloc, alloc_count and chunk_limit side by side, 32 bits
each. max_alloc starts at 0 and grows a chunk at a time. A thread-safe owner is constructed with
a chunk_limit its allocator stops at; any other keeps chunk_limit 0 and has no limit. Only the
construction is read: that an allocator compares with chunk_limit is the template's source, and
a write through an address the trace cannot name, or by a call it does not follow, is not seen.
Nothing here names an address.
"""

from __future__ import annotations

import re
import struct

import rid_globals
from calibrate import CalibrationError
from rid_walk import State, word

# max_alloc has to stay below this for a private RID's index to be refused.
INDEX_END = 1 << 31
# The owners whose construction codes no limit: (class of the object that holds the owner, offset
# of its max_alloc in that object), as official 4.7.2 has them -> what they own.
UNLIMITED = {("N13RendererDummy12LightStorageE", 0x7C): "lightmap instances",
             ("20RaycastOcclusionCull", 0x2C): "occluders"}
# The same, accepted on the official 4.7.2 build alone: its dummy renderer constructs these owners
# with chunk_limit 0 (as its source does), so their max_alloc stays below the index only because
# 2^31 live entries in one owner are out of reach. Any other engine has to code a limit for them.
OFFICIAL_UNLIMITED = {("N13RendererDummy14TextureStorageE", 0x34): "dummy textures",
                      ("N13RendererDummy11MeshStorageE", 0x64): "dummy meshes",
                      ("N13RendererDummy11MeshStorageE", 0xBC): "dummy multimeshes",
                      ("N13RendererDummy15MaterialStorageE", 0x4C): "dummy shaders",
                      ("N13RendererDummy15MaterialStorageE", 0x414): "dummy materials"}
THIS = ("U", "this")


class Unreadable(CalibrationError):
    pass


def byte_values(value, size: int) -> list:
    """The bytes of a stored value, each None where the trace does not know it."""
    if value is not None and value[0] == "C":
        return [(value[1] >> (8 * index)) & 0xFF for index in range(size)]
    if value is not None and value[0] == "X" and size == 16:
        return byte_values(value[1], 8) + byte_values(value[2], 8)
    return [None] * size


def limit(stores: list, offset: int) -> int | None:
    """The most an owner's max_alloc can reach, from every (offset, size, value) stored into the
    object holding it at `offset`; None when the construction codes no limit."""
    start = offset - 4
    seen = [set() for _ in range(16)]
    for at, size, value in stores:
        if size is None:
            if at is None or at < start + 16:
                raise Unreadable(f"the fields at {offset:#x} may be overwritten ({value})")
            continue
        for index, byte in enumerate(byte_values(value, size)):
            if start <= at + index < start + 16:
                seen[at + index - start].add(byte)
    if not all(seen):
        raise Unreadable(f"the construction does not store all four fields at {offset:#x}")
    if any(len(values) != 1 or None in values for values in seen):
        raise Unreadable(f"the fields at {offset:#x} are stored with a value not read, or with two")
    per_chunk, max_alloc, count, chunks = struct.unpack("<4I", bytes(next(iter(v)) for v in seen))
    if not per_chunk or max_alloc or count:
        raise Unreadable(f"no empty RID owner at {offset:#x}: elements_in_chunk {per_chunk}, "
                         f"max_alloc {max_alloc}, alloc_count {count}")
    return per_chunk * chunks if chunks else None


def plain(name: str) -> str:
    """A mangled class name, nested or not, as Namespace::Class."""
    parts, at = [], 1 if name.startswith("N") else 0
    while length := re.match(r"\d+", name[at:]):
        at += len(length[0])
        parts.append(name[at:at + int(length[0])])
        at += int(length[0])
    return "::".join(parts) or name


def judge(owners: list[tuple[str | None, str, int, list]], official: bool = False) -> tuple[int, list[str]]:
    """(owners with a limit below INDEX_END, the named ones without one). `owners`: (class of the
    holding object or None, what to call it without one, offset of max_alloc, the stores of each
    object it may be). `official`: the engine is the official 4.7.2 build. Raises on any other
    owner."""
    accepted = {**UNLIMITED, **(OFFICIAL_UNLIMITED if official else {})}
    limited, named, wrong = 0, set(), []
    for name, where, offset, objects in owners:
        owner = f"{plain(name) if name else where} +{offset:#x}"
        try:
            if not objects:
                raise Unreadable("no construction found")
            found = {limit(stores, offset) for stores in objects}
            if len(found) != 1:
                raise Unreadable("its constructions code different limits")
        except Unreadable as exc:
            wrong.append(f"{owner}: cannot be read ({exc})")
            continue
        most = found.pop()
        if most is None:
            if (name, offset) in accepted:
                named.add(accepted[name, offset])
            else:
                wrong.append(f"{owner}: no coded limit")
        elif most >= INDEX_END:
            wrong.append(f"{owner}: its limit lets max_alloc reach {most:#x}")
        else:
            limited += 1
    if wrong:
        raise CalibrationError(f"{len(wrong)} of {len(owners)} owners not shown to keep max_alloc below "
                               f"2^31: " + "; ".join(sorted(wrong)))
    return limited, sorted(named)


def unlimited_line(named: list[str]) -> str:
    """How the named owners without a limit read, and why a private index is out of their reach."""
    if not named:
        return ""
    listed = " or ".join(filter(None, [", ".join(named[:-1]), named[-1]]))
    return f"none is coded for {listed}: it would take 2^31 live entries in one owner to reach the index"


def class_name(binary, point: int) -> str | None:
    """The type name the vtable with this address point was compiled for."""
    typeinfo = word(binary, point - 8)
    return binary.image.read_cstring(word(binary, typeinfo + 8), 256) if typeinfo else None


def constructed(binary, point: int) -> list[list]:
    """The stores into each object given this vtable, by every function that refers to it. A
    constructor may be inlined into a module's large registration function, so calls are followed
    one level only: deeper, that function spends the trace's budget before the construction.
    Raises where a trace cannot tell what one of its instructions writes."""
    out = []
    for function in sorted({binary.function_of(a) for a in binary.listing.references(point)}):
        trace = rid_globals.Trace(binary)
        state = State()
        state.r["rdi"] = THIS
        trace.run(function, state, rid_globals.DEPTH - 1)
        if trace.walk.untold:
            raise Unreadable(f"{function:#x}, which refers to the vtable, writes where the trace cannot "
                             f"tell ({min(trace.walk.untold)})")
        out += [trace.walk.stores.get(obj, []) for (obj, offset), held in sorted(trace.fields.items(), key=str)
                if offset == 0 and held == {("C", point)}]
    return out


def touching(objects: list[list], offset: int) -> list[list]:
    """Those that store any of the four fields: a destructor gives the vtable and stores none."""
    return [stores for stores in objects
            if any((size is None and (at is None or at < offset + 12))
                   or (size is not None and at < offset + 12 and at + size > offset - 4)
                   for at, size, _value in stores)]


def holder(trace, expression):
    """The new object an expression of the walk names, or None."""
    if expression[:2] == ("F", "global"):
        return trace.object_at(expression[2])
    if expression[0] == "F":
        outer = holder(trace, expression[1])
        held = trace.fields.get((outer, expression[2]), set()) if outer else set()
        member = next(iter(held)) if len(held) == 1 else None
        return member if member and member[0] == "U" else None
    return None


def find(binary, derived, compared: set) -> list[tuple[str | None, str, int, list]]:
    """judge()'s list for `compared`: (occlusion class index, object expression, offset of
    max_alloc) of every comparison the walks tie to an owner. One entry per object that holds an
    owner: two expressions are one only where the trace shows the same object."""
    untold = derived.trace.walk.untold
    lost = [(None, None, f"the server's init writes where the trace cannot tell, at {min(untold)}")] \
        if untold else []
    out = {}
    for table, expression, offset in sorted(compared, key=str):
        # The occlusion culling object is a subclass a module constructs, outside the server's init.
        if expression == derived.occlusion and table:
            point = derived.subclass_points[table - 1]
            key, name, where = point, class_name(binary, point), f"occlusion culling class {point:#x}"
            objects = touching(constructed(binary, point), offset)
        else:
            obj = holder(derived.trace, expression)
            held = derived.trace.fields.get((obj, 0), set()) if obj else set()
            vtable = next(iter(held)) if len(held) == 1 else None
            name = class_name(binary, vtable[1]) if vtable and vtable[0] == "C" else None
            where = "the object in " + (f"global {expression[2]:#x}" if expression[:2] == ("F", "global")
                                        else str(expression))
            stores = derived.trace.walk.stores.get(obj, []) + lost if obj else []
            key, objects = obj or expression, touching([stores], offset)
        out[key, offset] = (name, where, offset, objects)
    return list(out.values())
