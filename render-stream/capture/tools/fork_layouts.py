"""The private engine layouts the capture reads, and the dummy storage behaviour its headless
shims rest on, shown from an engine's own instructions.

Every expected value here is the official Godot 4.7.2 x86-64 Linux one. A check reads the
engine under test and compares; matching sources would prove nothing about a modified
engine. A check ends in one of three verdicts:

  matches    the instructions read say what official 4.7.2 does
  refuse     the named feature must stay off; the capture already can, or step 5 must
  UNPROVED   nothing shows the layout and no feature covers it: the engine is refused

Each check says what it cannot show. Register and offset shapes are those of the GCC
builds examined; another compiler's shapes end UNPROVED, never "matches".
"""

from __future__ import annotations

import os
import re
import struct

import fork_binary
import rid_entries
import rid_globals
import rid_owners
import rid_walk
from calibrate import CalibrationError

PROFILE = os.path.join(os.path.dirname(__file__), "..", "src", "engine_profile.h")
# Image::format_names of 4.7.2, by Image::Format.
FORMAT_NAMES = (
    "Lum8", "LumAlpha8", "Red8", "RedGreen", "RGB8", "RGBA8", "RGBA4444", "RGBA5551", "RFloat",
    "RGFloat", "RGBFloat", "RGBAFloat", "RHalf", "RGHalf", "RGBHalf", "RGBAHalf", "RGBE9995",
    "DXT1 RGB8", "DXT3 RGBA8", "DXT5 RGBA8", "RGTC Red8", "RGTC RedGreen8", "BPTC_RGBA",
    "BPTC_RGBF", "BPTC_RGBFU", "ETC", "ETC2_R11", "ETC2_R11S", "ETC2_RG11", "ETC2_RG11S",
    "ETC2_RGB8", "ETC2_RGBA8", "ETC2_RGB8A1", "ETC2_RA_AS_RG", "FORMAT_DXT5_RA_AS_RG",
    "ASTC_4x4", "ASTC_4x4_HDR", "ASTC_8x8", "ASTC_8x8_HDR", "R16", "RG16", "RGB16", "RGBA16",
    "R16Int", "RG16Int", "RGB16Int", "RGBA16Int",
)
SURFACE_BYTES = 240
# (offset, width) of the stores _dict_to_surf makes into the SurfaceData it returns, in
# the order it makes them. abi.h's SurfaceDataPrefix fields, a Vector's pointer 8 in.
SURFACE_STORES = (
    (0, 4), (152, 16), (8, 8), (92, 16), (24, 8), (40, 8), (56, 8), (64, 4), (80, 8), (88, 4),
    (108, 8), (128, 8), (144, 8), (168, 16), (208, 8), (184, 16), (232, 8), (216, 16),
)
SIGNATURES = {
    # RID, width, height, view_count
    "viewport_set_size": ("rsi:64", "rdx:32", "rcx:32", "r8:32"),
    # RID, time, residual
    "particles_request_process_time": ("rsi:64", "xmm0:32", "xmm1:32"),
}
# The wanted calls that are no script method, so no method hash vouches for their arguments.
UNEXPOSED_SIGNATURES = {
    "canvas_set_parent": ("rsi:64", "rdx:64", "xmm0:32"),
    "canvas_item_set_use_identity_transform": ("rsi:64", "rdx:32"),
    "particles_set_seed": ("rsi:64", "rdx:32"),
    "shader_create_from_code": ("rsi:64", "rdx:64"),
    "material_create_from_shader": ("rsi:64", "rdx:32", "rcx:64"),
}
# Checks of numbering and argument passing: they cover no read of engine memory.
NOT_READS = ("image-formats", "viewport-set-size-signature", "particle-process-time-signature",
             "unexposed-call-signatures", "headless-particles-shim", "headless-canvas-texture-shim",
             "private-rid-free", "private-rid-calls")
# Vtable slots of the canvas texture setters in both TextureStorage classes, as
# rs_canvas_texture_derive.cpp reads them.
STORAGE_SLOTS = {"channel": 3, "filter": 5, "repeat": 6}
STORAGE_CLASSES = {"rd": "N10RendererRD14TextureStorageE", "gl": "N5GLES314TextureStorageE"}
DUMMY_CLASSES = {"particles": "N13RendererDummy16ParticlesStorageE",
                 "texture": "N13RendererDummy14TextureStorageE"}
PARTICLE_STORAGE_CLASSES = {"rd": "N10RendererRD16ParticlesStorageE", "gl": "N5GLES316ParticlesStorageE"}
# Where each TextureStorage keeps its CanvasTexture owner, the offsets canvas-texture-storage
# shows, and the max_alloc field inside an RID owner.
CANVAS_OWNERS = {"rd": 216, "gl": 160}
OWNER_MAX_ALLOC = 28
NULL_RID = ["xor %eax,%eax", "ret"]
NOTHING = ["ret"]
# The instructions of a function that returns nothing, a null or a zeroed box and does no more.
EMPTY = re.compile(
    r"(?:ret|xor %eax,%eax|pxor %xmm0,%xmm0|mov %rdi,%rax"
    r"|(?:movq \$0x0|movups %xmm0),(?:0x[0-9a-f]+)?\(%rdi\))\Z")


class Context:
    def __init__(self, binary: fork_binary.Binary, concrete: list[int | None],
                 registrations: dict, slots: dict[str, int], holder, server: dict | None = None,
                 official: bool = False) -> None:
        self.binary = binary
        # The official 4.7.2 build: the verifier's own identity, never a fork.
        self.official = official
        self.concrete = concrete
        self.registrations = registrations
        self.slots = slots
        # family -> address of the global holding that storage object.
        self.holder = holder
        # Every method RenderingServer declares, wanted or not -> its slots.
        self.server = server or {}

    def method(self, name: str) -> int:
        return self.concrete[self.slots[name]]

    def lines(self, function: int) -> list[str]:
        return [f"{mnemonic} {operands}" for _a, mnemonic, operands in self.binary.body(function)]

    def code(self, address: int, length: int) -> bytes:
        offset = self.binary.image.vaddr_to_offset(address)
        return b"" if offset is None else bytes(self.binary.image.data[offset:offset + length])


class Unproved(CalibrationError):
    pass


def require(condition: bool, why: str) -> None:
    if not condition:
        raise Unproved(why)


def has(lines: list[str], pattern: str) -> bool:
    return any(re.match(pattern, line) for line in lines)


def jump_closure(context: Context, function: int, depth: int = 3) -> list[str]:
    """A function's instructions and those of the blocks it jumps out to."""
    seen, frontier, out = {function}, [function], []
    for _level in range(depth + 1):
        following = []
        for start in frontier:
            end = context.binary.function_end(start)
            body = context.binary.body(start)
            out += [f"{mnemonic} {operands}" for _a, mnemonic, operands in body]
            for _address, mnemonic, operands in body:
                target = fork_binary.TARGET.match(operands) if mnemonic.startswith("j") else None
                if target:
                    address = int(target[1], 16)
                    if address in context.binary.start_set and not start <= address < end and address not in seen:
                        seen.add(address)
                        following.append(address)
        frontier = following
    return out


# -- the checks ---------------------------------------------------------------------------


def cowdata(context: Context) -> tuple[str, str]:
    """Vector's pointer at +8; before the elements the reference count at -32, the
    capacity at -24 and the element count at -16."""
    binary = context.binary
    const = context.lines(fork_binary.interface_function(binary, "packed_vector2_array_operator_index_const"))
    require(has(const, r"mov 0x8\(%rdi\),%rax$"), "the accessor does not load the Vector's pointer at +8")
    require(has(const, r"cmp -0x10\(%rax\),%rsi$"), "the accessor does not bound the index by the word at -16")
    require(has(const, r"lea \(%rax,%rsi,8\),%rax$"), "the accessor does not index from the pointer")
    writable = fork_binary.interface_function(binary, "packed_byte_array_operator_index")
    calls = [o for _a, m, o in binary.body(writable) if m == "call"]
    require(bool(calls), "the writable accessor calls no copy-on-write")
    copy = jump_closure(context, int(fork_binary.TARGET.match(calls[0])[1], 16))
    count = next((i for i, line in enumerate(copy) if line == "mov -0x20(%rax),%rax"), None)
    require(count is not None and copy[count + 1] == "cmp $0x1,%rax",
            "copy-on-write does not test a reference count at -32")
    require("mov -0x10(%rax),%rdx" in copy and "mov -0x18(%rax),%rsi" in copy,
            "copy-on-write does not pass on the words at -16 and -24")
    return "matches", ("packed_vector2_array_operator_index_const bounds by -16; "
                       "packed_byte_array_operator_index's copy-on-write tests -32 against 1 and "
                       "passes -16 and -24. One template instantiation each of an inlined "
                       "header: not every reader is shown")


def surface_stride(context: Context) -> tuple[str, str]:
    lines = context.lines(context.method("mesh_create_from_surfaces"))
    require(has(lines, r"cmp %\w+,-0x10\(%\w+\)$"), "no walk bounded by the vector's element count")
    require(has(lines, rf"(imul|add) \${SURFACE_BYTES:#x},%"), f"no step of {SURFACE_BYTES} bytes")
    return "matches", (f"the proven mesh_create_from_surfaces method walks its vector in steps of "
                       f"{SURFACE_BYTES} bytes. Shows the size, not what the bytes hold")


def surface_fields(context: Context) -> tuple[str, str]:
    binary = context.binary
    adapters = [value for kind, value in context.registrations.get("mesh_add_surface", ())
                if kind == "function"]
    require(len(adapters) == 1, "mesh_add_surface has no registered adapter")
    converters = [f for f in binary.callees(adapters[0]) if "_dict_to_surf" in binary.reported_names(f)]
    require(len(converters) == 1, "the adapter calls no single _dict_to_surf")
    stores = [(offset, width) for _a, offset, width in
              fork_binary.field_accesses(binary, converters[0], "rdi")]
    length = len(SURFACE_STORES)
    require(any(tuple(stores[i:i + length]) == SURFACE_STORES for i in range(len(stores))),
            "_dict_to_surf does not store the fields in the official order")
    extra = sorted({offset for offset, _w in stores} - {offset for offset, _w in SURFACE_STORES})
    require(not extra, f"_dict_to_surf also stores at {extra}")
    return "matches", (f"_dict_to_surf makes the official {length} stores in the official order and "
                       "no other offset. Cannot show which dictionary key each store takes. "
                       "LOD elements are not read by the capture and not checked")


def image_formats(context: Context) -> tuple[str, str]:
    binary = context.binary
    tables = []
    for string in binary.image.find_bytes(FORMAT_NAMES[0].encode() + b"\0"):
        for table in binary.image.find_pointers_to(string):
            names = []
            while len(names) <= len(FORMAT_NAMES):
                offset = binary.image.vaddr_to_offset(table + 8 * len(names))
                name = binary.string(struct.unpack_from("<Q", binary.image.data, offset)[0])
                if name is None:
                    break
                names.append(name)
            tables.append((table, tuple(names)))
    require(len(tables) == 1, f"{len(tables)} tables start with {FORMAT_NAMES[0]}")
    table, names = tables[0]
    require(names == FORMAT_NAMES, "the format name table differs: "
            + str([(i, n) for i, n in enumerate(names) if i >= len(FORMAT_NAMES) or n != FORMAT_NAMES[i]][:6]))
    bounded = False
    for address in binary.listing.references(table):
        function = binary.function_of(address)
        if "get_format_name" in binary.reported_names(function):
            bounded |= has(context.lines(function), rf"cmp \${len(FORMAT_NAMES) - 1:#x},%")
    require(bounded, f"get_format_name does not bound the table at {len(FORMAT_NAMES)} entries")
    return "matches", (f"the engine's format name table has the {len(FORMAT_NAMES)} official names in "
                       "order, and get_format_name bounds it there. Shows the numbering by name, "
                       "not how each format's bytes are packed")


def profile_patterns() -> tuple[bytes, dict[str, bytes]]:
    """The 4.7.2 create prologue and setter prefixes, read from engine_profile.h."""
    with open(PROFILE, encoding="utf-8") as handle:
        source = handle.read()
    block = source[source.index("kGodot472CanvasTextureCode{"):]
    block = block[:block.index("\n};")]
    prologue = block[block.index(".create_prologue"):block.index(".rd_channel")]
    patterns = {}
    for name in [f"{renderer}_{setter}" for renderer in STORAGE_CLASSES for setter in STORAGE_SLOTS]:
        match = re.search(rf"\.{name} =((?:\s*\"[0-9a-f]+\")+)", block)
        require(match is not None, f"engine_profile.h has no {name} pattern")
        patterns[name] = bytes.fromhex("".join(re.findall(r'"([0-9a-f]+)"', match[1])))
    return bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2})", prologue)), patterns


def canvas_storage(context: Context) -> tuple[str, str]:
    _prologue, patterns = profile_patterns()
    for renderer, mangled in STORAGE_CLASSES.items():
        table = context.binary.vtable(mangled)
        for setter, slot in STORAGE_SLOTS.items():
            expected = patterns[f"{renderer}_{setter}"]
            require(context.code(table[slot], len(expected)) == expected,
                    f"{renderer} canvas_texture_set_{setter} is not the 4.7.2 code")
    return "matches", ("the complete 4.7.2 prefixes of the three setters match, byte for byte, in the "
                       "RD and GLES3 storage: owner offset, stride, validator and field offsets")


def canvas_create(context: Context) -> tuple[str, str]:
    """rs_canvas_texture_derive.cpp finds the live storage object through the create
    wrapper. It refuses a wrapper that is not the recorded one, so this is a refusal
    rather than a layout."""
    prologue, _patterns = profile_patterns()
    function = context.method("canvas_texture_create")
    dispatch = bytes.fromhex("488b07ff10")
    if context.code(function, len(prologue)) == prologue and context.code(function + 24, 5) == dispatch:
        return "matches", "the create wrapper starts with the 4.7.2 prologue and dispatch"
    return "refuse", ("CanvasTexture storage: canvas_texture_create's wrapper is not the 4.7.2 one, "
                      "so the capture cannot find the live storage object (derive-create-pattern). "
                      "Allowing it needs this engine's own prologue recorded")


def signature(name: str):
    def check(context: Context) -> tuple[str, str]:
        found = fork_binary.parameter_registers(context.binary, context.method(name))
        require(found == SIGNATURES[name],
                f"the method reads {', '.join(found)}, not {', '.join(SIGNATURES[name])}")
        return "matches", (f"the method's entry reads {', '.join(found)} before its first call. "
                           "Shows registers and widths, not what the last argument means")

    return check


def unexposed_signatures(context: Context) -> tuple[str, str]:
    for name, expected in UNEXPOSED_SIGNATURES.items():
        found = fork_binary.parameter_registers(context.binary, context.method(name))
        require(found == expected, f"{name} reads {', '.join(found)}, not {', '.join(expected)}")
    return "matches", (f"the {len(UNEXPOSED_SIGNATURES)} hooked calls that are no script method "
                       "read the official argument registers. Shows registers and widths, "
                       "not the types")


# -- the headless shims -------------------------------------------------------------------


def body_lines(context: Context, function: int) -> list[str]:
    return [line.rstrip() for line in context.lines(function)]


def reached(context: Context, key: str, holder: int) -> tuple[list, list]:
    """The storage calls of a proven method, and those of the functions it calls or queues."""
    method = context.method(key)
    own = fork_binary.global_calls(context.binary, method, holder)
    others = [call for function in context.binary.callees(method)
              for call in fork_binary.global_calls(context.binary, function, holder)]
    return own, others


def one_slot(context: Context, key: str, holder: int) -> int:
    """The one storage vtable offset a method reaches, directly and queued alike."""
    own, others = reached(context, key, holder)
    offsets = {offset for _kind, offset, _address in own + others}
    require(len(offsets) == 1, f"{key} reaches storage offsets {sorted(map(hex, offsets))}")
    return offsets.pop()


def created_slots(context: Context, key: str, holder: int) -> tuple[int, int]:
    """(allocate, initialize) offsets of a create method: its first storage call makes the
    RID, and the one other offset it reaches takes it."""
    own, others = reached(context, key, holder)
    direct = [offset for kind, offset, _address in own if kind == "direct"]
    require(bool(direct), f"{key} makes no storage call")
    rest = {offset for _kind, offset, _address in own + others} - {direct[0]}
    require(len(rest) == 1, f"{key} reaches, after allocating, offsets {sorted(map(hex, rest))}")
    return direct[0], rest.pop()


def differing(context: Context, table: list, expected: dict[int, list[str]]) -> list[str]:
    """The slots whose function is not the expected empty one."""
    out = []
    for offset, lines in sorted(expected.items()):
        found = body_lines(context, table[offset // 8])
        if found != lines:
            out.append(f"{offset:#x}: {'; '.join(found[:4])}")
    return out


def does_nothing(lines: list[str]) -> bool:
    """Whether a function returns and writes nothing but a zeroed box it returns: through %rdi
    only where %rdi is also what it returns, and from a register it zeroes before the store."""
    if not lines or lines[-1] != "ret" or not all(EMPTY.match(line) for line in lines):
        return False
    stores = [at for at, line in enumerate(lines) if line.endswith("(%rdi)")]
    if not stores:
        return True
    return ("mov %rdi,%rax" in lines and "xor %eax,%eax" not in lines
            and all("pxor %xmm0,%xmm0" in lines[:at] for at in stores if lines[at].startswith("movups ")))


def releasing_slots(context: Context, mangled: str) -> set[int]:
    """The offsets of a storage vtable whose function marks an owner entry free."""
    return {8 * index for index, function in enumerate(context.binary.vtable(mangled))
            if function and has(body_lines(context, function), r"movl \$0xffffffff,0x[0-9a-f]+\(")}


def particles_shim(context: Context) -> tuple[str, str]:
    holder = context.holder("ParticlesStorage")
    allocate, initialize = created_slots(context, "particles_create", holder)
    keys = [key for key in context.slots if key == "canvas_item_add_particles"
            or (key.startswith("particles_") and key != "particles_create")]
    require(len(keys) > 1, "no particles call to judge")
    setters = {key: one_slot(context, key, holder) for key in keys}
    require(allocate != initialize and not {allocate, initialize} & set(setters.values()),
            "a particles call reaches the allocation slots")
    # No proven method reaches particles_free. It releases an entry of an owner in both renderers,
    # and it is declared right after particles_initialize: that offset must be one of them, and
    # the dummy must do nothing at all of them.
    released = set.intersection(*(releasing_slots(context, mangled)
                                  for mangled in PARTICLE_STORAGE_CLASSES.values()))
    free = initialize + 8
    require(free in released and allocate not in released,
            f"the renderers both release an owner entry at {sorted(map(hex, released))}, "
            f"not at {free:#x} after initialize")
    table = context.binary.vtable(DUMMY_CLASSES["particles"])
    wrong = differing(context, table, {allocate: NULL_RID, initialize: NOTHING,
                                       **{offset: NOTHING for offset in released},
                                       **{offset: NOTHING for offset in setters.values()}})
    # Every other slot writes nothing but a box it returns. The deleting destructor, one of the
    # two destructor slots that lead the vtable, is the one function that ends in operator delete.
    destructors = 0
    for index, function in enumerate(table):
        lines = body_lines(context, function)
        if (index < 2 and len(lines) == 2 and re.match(r"mov \$0x[0-9a-f]+,%esi\Z", lines[0])
                and lines[1].startswith("jmp ")):
            destructors += 1
        elif not does_nothing(lines):
            wrong.append(f"{8 * index:#x}: {'; '.join(lines[:4])}")
    if destructors > 1:
        wrong.append(f"{destructors} slots end in a delete")
    if wrong:
        return "refuse", ("headless particles shim: the dummy particles storage does more than "
                          f"nothing at {wrong[:4]}")
    return "matches", (
        f"particles_create's first storage call ({allocate:#x}) returns a null RID; {initialize:#x} "
        f"and the {len(set(setters.values()))} offsets the {len(setters)} hooked calls reach are bare "
        f"returns, as are the {len(released)} offsets where both renderers release an owner entry, "
        f"among them {free:#x}, right after initialize and so taken for particles_free; every one of the "
        f"dummy's {len(table)} slots but its deleting destructor returns nothing, null or a zeroed box")


def retires_canvas_texture(context: Context, function: int, owner: int) -> bool:
    """Whether a function marks an entry of the CanvasTexture owner free."""
    if not any(line.startswith("movl $0xffffffff,") for line in body_lines(context, function)):
        return False
    return owner + OWNER_MAX_ALLOC in {
        offset for _a, offset, _w in fork_binary.field_accesses(context.binary, function, "rdi")}


def canvas_texture_shim(context: Context) -> tuple[str, str]:
    holder = context.holder("TextureStorage")
    allocate, initialize = created_slots(context, "canvas_texture_create", holder)
    keys = [key for key in context.slots if key.startswith("canvas_texture_set_")]
    require(bool(keys), "no canvas texture setter to judge")
    setters = {key: one_slot(context, key, holder) for key in keys}
    known = {allocate, initialize, *setters.values()}
    require(len(known) == 2 + len(setters), "two canvas texture calls share a slot")
    freed = set()
    for renderer, mangled in STORAGE_CLASSES.items():
        found = {8 * index for index, function in enumerate(context.binary.vtable(mangled))
                 if function and retires_canvas_texture(context, function, CANVAS_OWNERS[renderer])}
        found -= known
        require(len(found) == 1, f"{renderer}: the CanvasTexture owner is freed at {sorted(map(hex, found))}")
        freed |= found
    require(len(freed) == 1, f"the renderers free a CanvasTexture at {sorted(map(hex, freed))}")
    release = freed.pop()
    table = context.binary.vtable(DUMMY_CLASSES["texture"])
    wrong = differing(context, table, {allocate: NULL_RID, initialize: NOTHING, release: NOTHING,
                                       **{offset: NOTHING for offset in setters.values()}})
    if wrong:
        return "refuse", ("headless CanvasTexture shim: the dummy texture storage does more than "
                          f"nothing at {wrong[:4]}")
    return "matches", (
        f"canvas_texture_create's first storage call ({allocate:#x}) returns a null RID; "
        f"initialize {initialize:#x}, the {len(setters)} setters' offsets and canvas_texture_free "
        f"{release:#x} (where both renderers retire an owner entry) are bare returns")


def server_method(context: Context, name: str) -> int:
    found = context.server.get(name, [])
    require(len(found) == 1, f"{len(found)} RenderingServer slots are named {name}")
    return context.concrete[found[0]]


def private_rid_free(context: Context, blind: bool = False) -> tuple[str, str]:
    """free() hands a headless shim's private RID to the engine's free_rid, which asks every owner
    about it: each has to turn it down, in the call and in the command the call queues, against a
    limit its construction keeps below the index (rid_owners). `blind` is the control: no
    comparison of the RID's index is decided."""
    init, free = (server_method(context, name) for name in ("init", "free_rid"))
    derived = rid_globals.derive(context.binary, init)
    require(bool(derived.occlusion_tables), "no occlusion culling class")
    problems, beside, untied, asked, unqueued = set(), set(), set(), [], 0
    for table in derived.occlusion_tables:
        vtables = {**derived.vtables, derived.occlusion: table,
                   ("this",): context.concrete, ("server",): context.concrete}
        walks = rid_walk.walk_call(context.binary, vtables, free, {"rsi": rid_walk.RID}, blind=blind)
        problems |= {(what, pc, detail) for _kind, walk in walks for pc, what, detail in walk.problems}
        untied |= {entry for _kind, walk in walks for entry in walk.untied}
        beside |= {(pc, str(obj), offset) for _kind, pc, obj, offset, _size, command
                   in rid_walk.writes(walks) if not command}
        unqueued += all(kind != "queued" for kind, _walk in walks)
        asked.append([set().union(*(walk.guards for kind, walk in walks if kind == wanted))
                      for wanted in ("call", "queued")])
    if problems:
        reasons = sorted({what for what, _pc, _detail in problems})
        first = min(problems, key=str)
        raise Unproved("; ".join(f"{what} ({sum(each[0] == what for each in problems)} places)" for what in reasons)
                       + f"; for one, {first[0]} at {first[1]:#x} {first[2]}".rstrip())
    require(not unqueued, "no queued command takes the RID")
    require(not beside, "the RID is written beside the queued command: "
            + ", ".join(f"at {pc:#x} to {obj}+{offset:#x}" for pc, obj, offset in sorted(beside)[:4]))
    require(not untied, "comparisons of the index with a field that no lookup ties to an owner: "
            + ", ".join(f"{pc:#x}" for pc, _obj, _offset in sorted(untied, key=str)[:4]))
    require(all(call for call, _queued in asked), "the call compares the index with no owner's limit")
    require(all(call == queued for call, queued in asked),
            "the call and the queued command compare the index with different owners' limits")
    limited, unlimited = rid_owners.judge(rid_owners.find(context.binary, derived, {
        (index, obj, offset) for index, (call, _queued) in enumerate(asked) for _pc, obj, offset in call}),
        context.official)
    counts = sorted({len(call) for call, _queued in asked})
    return "matches", (
        f"free_rid {free:#x} and the command it queues turn the index down at {' or '.join(map(str, counts))} "
        f"owner limits, with each of {len(asked)} occlusion culling classes, and write the RID only into that "
        f"command; {limited} owners are constructed with a limit below 2^31"
        + (f", and {rid_owners.unlimited_line(unlimited)}" if unlimited else ""))


# rid_walk's name for where a write went -> rid_entries'.
PLACES = {"U": "block", "RET": "returned", "unnamed": "unnamed", "stack": "stack"}


def walk_entry(context: Context, derived, name: str, entry: rid_entries.Entry) -> tuple[set, set, set]:
    """(problems, writes, guards) of one entry: the walk of its call and of the command it queues. A
    problem is (what, instruction, detail), a write (place, offset, size) as rid_entries names it, a
    guard (occlusion class index, object, offset of max_alloc) of a comparison the walk took for an
    owner's limit."""
    function = server_method(context, name)
    kind, where = entry.where
    seed, assume = {}, {}
    if entry.sret:
        seed["rdi"], seed["rsi"] = ("P", ("sret",), 0), ("P", ("this",), 0)
    if kind == "reg":
        seed[where] = rid_walk.RID
    elif kind == "stack":
        seed[("stack", where)] = rid_walk.RID
    else:
        # The type word of a Variant that holds a RID, then the RID.
        seed[where] = ("P", ("variant",), 0)
        assume = {(("variant",), 0): (4, ("C", 23)), (("variant",), 8): (8, rid_walk.RID)}
    # Only the instance calls reach the occlusion culling object.
    tables = derived.occlusion_tables if name.startswith("instance_") else derived.occlusion_tables[:1]
    problems, writes, guards = set(), set(), set()
    for index, table in enumerate(tables):
        vtables = {**derived.vtables, derived.occlusion: table,
                   ("this",): context.concrete, ("server",): context.concrete}
        walks = rid_walk.walk_call(context.binary, vtables, function, seed, assume=assume, keeps=True)
        problems |= {(what, pc, detail) for _kind, walk in walks for pc, what, detail in walk.problems}
        writes |= {("command", offset, size) if command else
                   (PLACES.get(obj[0], obj[0]), None if obj[0] == "unnamed" else offset, size)
                   for _kind, _pc, obj, offset, size, command in rid_walk.writes(walks)}
        guards |= {(index, obj, offset) for _kind, walk in walks for _pc, obj, offset in walk.guards}
    return problems, writes, guards


def unproved_guards(context: Context, derived, guards: dict) -> list[str]:
    """A walk leaves out what an index past an owner's limit cannot reach, so every limit it took
    has to be one the owner's construction codes (rid_owners). `guards`: guard -> the calls that
    took it. One line per guard that is not shown."""
    out = []
    for guard, labels in sorted(guards.items(), key=str):
        try:
            rid_owners.judge(rid_owners.find(context.binary, derived, {guard}), context.official)
        except (CalibrationError, KeyError, IndexError, TypeError, ValueError, struct.error) as exc:
            out.append(f"{', '.join(sorted(labels)[:3])}: the index is turned down at a limit not shown ({exc})")
    return out


def judge_entry(entry: rid_entries.Entry, problems: set, writes: set) -> str:
    """Why one walked entry is not shown; "" where it is."""
    if problems:
        first = min(problems, key=str)
        return (f"{'; '.join(sorted({what for what, _pc, _detail in problems}))}; for one, at {first[1]:#x} "
                f"{first[2]}").rstrip()
    unexpected = sorted(writes - entry.writes, key=str)
    if unexpected:
        return "writes the RID where the entry names no write: " \
            + ", ".join(map(rid_entries.described, unexpected[:4]))
    missing = sorted((w for w in entry.writes - writes if w[0] == "command"), key=str)
    if missing or not any(w[0] == "command" for w in writes):
        return "the queued command does not take the RID where the entry says: " \
            + ", ".join(map(rid_entries.described, missing))
    return ""


def judge_listed(entry: rid_entries.Entry, listed: rid_entries.NotShown, problems: set,
                 writes: set) -> str:
    """Why the walk no longer reports what the list says of this call; "" where it does."""
    kinds = {what for what, _pc, _detail in problems}
    if not kinds:
        return "listed as not shown, but the walk now reports nothing"
    if kinds != listed.problems:
        return (f"listed as not shown for {', '.join(sorted(listed.problems))}, but the walk reports "
                f"{', '.join(sorted(kinds))}")
    missing = sorted((w for w in entry.writes - writes if w[0] == "command"), key=str)
    if missing:
        return "the queued command does not take the RID where the entry says: " \
            + ", ".join(map(rid_entries.described, missing))
    if writes - entry.writes != listed.writes:
        return ("beyond its entry the list names writes to "
                f"{', '.join(map(rid_entries.described, sorted(listed.writes, key=str))) or 'nowhere'}, "
                f"and the walk finds "
                f"{', '.join(map(rid_entries.described, sorted(writes - entry.writes, key=str))) or 'none'}")
    return ""


def private_rid_calls(context: Context) -> tuple[str, str]:
    """Every call that can hand a headless shim's private RID to the engine (rid_entries) only
    carries it: nothing uses it as an index or an address, and it is written only where the entry
    says. A comparison of the index that ends a path has to be with a limit its owner's construction
    codes. What the walk cannot show is listed there, and has to stay unshown."""
    derived = rid_globals.derive(context.binary, server_method(context, "init"))
    require(bool(derived.occlusion_tables), "no occlusion culling class")
    engine = rid_entries.OFFICIAL if context.official else rid_entries.FORK
    listed = rid_entries.not_shown(engine)
    failures, shown, total, guards = [], 0, 0, {}
    for label, entry in rid_entries.ENTRIES.items():
        if label == "skeleton_set_bone_transforms_2d" and label not in context.server:
            continue  # Only some builds declare the batch setter.
        total += 1
        if label in rid_entries.NOT_WALKED:
            continue
        try:
            problems, writes, used = walk_entry(context, derived, label.split("#")[0], entry)
        except (CalibrationError, KeyError, IndexError, TypeError, ValueError, struct.error) as exc:
            failures.append(f"{label}: {exc!r}")
            continue
        if label in listed:
            why = judge_listed(entry, rid_entries.NOT_SHOWN[label][engine], problems, writes)
            if why:
                failures.append(f"{label}: {why}")
            continue
        why = judge_entry(entry, problems, writes)
        if why:
            failures.append(f"{label}: {why}")
        else:
            shown += 1
            for guard in used:
                guards.setdefault(guard, set()).add(label)
    failures += unproved_guards(context, derived, guards)
    if failures:
        raise Unproved(f"{len(failures)} calls: " + " | ".join(failures[:6]))
    return "matches", (
        f"{shown} of {total} calls only carry a private RID and write it where their "
        f"entry says; {len(listed)} are listed as not shown")


CHECKS = (
    ("cowdata-header", cowdata),
    ("surface-data-stride", surface_stride),
    ("surface-data-fields", surface_fields),
    ("image-formats", image_formats),
    ("canvas-texture-storage", canvas_storage),
    ("canvas-texture-create", canvas_create),
    ("viewport-set-size-signature", signature("viewport_set_size")),
    ("particle-process-time-signature", signature("particles_request_process_time")),
    ("unexposed-call-signatures", unexposed_signatures),
    ("headless-particles-shim", particles_shim),
    ("headless-canvas-texture-shim", canvas_texture_shim),
    ("private-rid-free", private_rid_free),
    ("private-rid-calls", private_rid_calls),
)


def check(context: Context) -> list[tuple[str, str, str]]:
    """(check, verdict, what was seen) for every layout."""
    out = []
    for name, function in CHECKS:
        try:
            verdict, seen = function(context)
        except (CalibrationError, KeyError, IndexError, TypeError, ValueError, struct.error) as exc:
            verdict, seen = "UNPROVED", str(exc)
        out.append((name, verdict, seen))
    return out
