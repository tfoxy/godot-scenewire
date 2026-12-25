"""Read facts out of an x86-64 Linux Godot release template without running it.

The pieces verify_fork.py judges with: function boundaries from the unwind table, one
shared disassembly, the script method registrations of RenderingServer, the virtual call
of an argument adapter, and a masked form of a function body that can be compared
between two builds. Stdlib only and read-only.
"""

from __future__ import annotations

import bisect
import mmap
import re
import struct
import subprocess

import census
from calibrate import CalibrationError, Elf, find_vtable

LINE = re.compile(rb"^\s*([0-9a-f]+):\t([^\n]*)", re.M)
NAME = re.compile(r"[a-z_][a-z0-9_]{2,}\Z")
IMMEDIATE = re.compile(r"\$0x([0-9a-f]+)")
TARGET = re.compile(r"^([0-9a-f]+)(?:\s|$)")
RIP_DISPLACEMENT = re.compile(r"(?:-?0x[0-9a-f]+)?(?=\(%rip\))")
PREFIXES = ("data16", "cs", "ds", "bnd", "notrack", "rex", "rex.W", "lock", "rep", "repz", "repnz")
# Registers the System V ABI lets a callee overwrite.
VOLATILE = {"rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11"}
ALIASES: dict[str, str] = {}
for _full, _parts in {
    "rax": "eax ax al ah", "rbx": "ebx bx bl bh", "rcx": "ecx cx cl ch", "rdx": "edx dx dl dh",
    "rsi": "esi si sil", "rdi": "edi di dil", "rbp": "ebp bp bpl", "rsp": "esp sp spl",
}.items():
    ALIASES[_full] = _full
    ALIASES.update({part: _full for part in _parts.split()})
for _n in range(8, 16):
    ALIASES.update({f"r{_n}{suffix}": f"r{_n}" for suffix in ("", "d", "w", "b")})


def register(token: str) -> str | None:
    """The 64-bit register a `%reg` operand lives in, or None."""
    if not token.startswith("%"):
        return None
    name = token[1:]
    return ALIASES.get(name, name if name.startswith("xmm") else None)


def split_operands(operands: str) -> list[str]:
    """AT&T operands, split at the commas that are outside parentheses."""
    out, depth, start = [], 0, 0
    for i, char in enumerate(operands):
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
        elif char == "," and depth == 0:
            out.append(operands[start:i])
            start = i + 1
    if operands:
        out.append(operands[start:])
    return out


class Listing:
    """One `objdump -d` of the executable sections, read back by address range."""

    def __init__(self, image: Elf, path: str, reuse: bool = False, objdump: str = "objdump") -> None:
        self.path = path
        if not reuse:
            with open(path, "w", encoding="utf-8") as out:
                status = subprocess.run(census.objdump_command(image, objdump), stdout=out,
                                        env=census.objdump_environment()).returncode
            if status:
                raise CalibrationError(f"objdump exited {status} on {image.path}")
        self.handle = open(path, "rb")
        self.data = mmap.mmap(self.handle.fileno(), 0, access=mmap.ACCESS_READ)

    def _offset(self, address: int) -> int:
        """File offset of the first instruction line at or past `address`. The listing is
        in address order within a section and the sections are in address order."""
        lo, hi = 0, len(self.data)
        while hi - lo > 4096:
            mid = (lo + hi) // 2
            found = LINE.search(self.data, mid, hi)
            if found is None or int(found[1], 16) >= address:
                hi = mid
            else:
                lo = found.end()
        for found in LINE.finditer(self.data, lo):
            if int(found[1], 16) >= address:
                return found.start()
        return len(self.data)

    def references(self, address: int) -> list[int]:
        """Instructions whose operands name this address."""
        needle = re.compile(rb"0x%x(?![0-9a-f])" % address)
        out = []
        for found in needle.finditer(self.data):
            line = self.data.rfind(b"\n", 0, found.start()) + 1
            instruction = LINE.match(self.data, line)
            if instruction and int(instruction[1], 16) != address:
                out.append(int(instruction[1], 16))
        return out

    def body(self, start: int, end: int) -> list[tuple[int, str, str]]:
        """(address, mnemonic, operands) in [start, end), without padding. A rip-relative
        operand shows the address it reaches in place of its displacement."""
        out = []
        for found in LINE.finditer(self.data, self._offset(start)):
            address = int(found[1], 16)
            if address >= end:
                break
            text, _, comment = found[2].decode("ascii", "replace").partition("#")
            text = text.strip()
            if comment and "(%rip)" in text:
                text = RIP_DISPLACEMENT.sub(f"0x{comment.split()[0]}", text, count=1)
            parts = text.split(None, 1)
            while len(parts) == 2 and parts[0] in PREFIXES:
                parts = parts[1].split(None, 1)
            if not parts:
                continue
            mnemonic, operands = parts[0], parts[1].strip() if len(parts) == 2 else ""
            if mnemonic.startswith("nop") or mnemonic == "int3" or (mnemonic, operands) == ("xchg", "%ax,%ax"):
                continue
            out.append((address, mnemonic, operands))
        return out


class Binary:
    def __init__(self, path: str, listing_path: str, reuse: bool = False) -> None:
        self.image = Elf(path)
        self.listing = Listing(self.image, listing_path, reuse)
        self.starts = function_starts(self.image)
        self.start_set = set(self.starts)
        self._bodies: dict[int, list[tuple[int, str, str]]] = {}

    def function_end(self, start: int) -> int:
        index = bisect.bisect_right(self.starts, start)
        return self.starts[index] if index < len(self.starts) else start + 0x4000

    def function_of(self, address: int) -> int:
        index = bisect.bisect_right(self.starts, address)
        if not index:
            raise CalibrationError(f"{address:#x} precedes the first function")
        return self.starts[index - 1]

    def body(self, start: int) -> list[tuple[int, str, str]]:
        if start not in self._bodies:
            self._bodies[start] = self.listing.body(start, self.function_end(start))
        return self._bodies[start]

    def string(self, address: int) -> str | None:
        if self.image.section_of(address) != ".rodata":
            return None
        return self.image.read_cstring(address, 512)

    def vtable(self, typeinfo_name: str) -> list[int | None]:
        """Primary vtable of the class with this mangled type name (nested names too)."""
        found = []
        for name in self.image.find_bytes(typeinfo_name.encode() + b"\0"):
            offset = self.image.vaddr_to_offset(name)
            if self.image.data[offset - 1:offset] != b"\0":
                continue
            found += [ref - 8 for ref in self.image.find_pointers_to(name)]
        if len(found) != 1:
            raise CalibrationError(f"expected one typeinfo for {typeinfo_name}, got {len(found)}")
        return find_vtable(self.image, found[0], typeinfo_name)["slots"]

    # -- what a function refers to ----------------------------------------------------

    def callees(self, start: int) -> list[int]:
        """Functions this one calls, jumps to, or takes the address of."""
        end = self.function_end(start)
        out = []
        for _address, mnemonic, operands in self.body(start):
            values = []
            if mnemonic.startswith(("call", "j")):
                direct = TARGET.match(operands)
                if direct:
                    values.append(int(direct[1], 16))
            else:
                values += [int(x, 16) for x in IMMEDIATE.findall(operands)]
            out += [v for v in values if v in self.start_set and not start <= v < end and v not in out]
        return out

    def globals_loaded(self, start: int) -> set[int]:
        """Addresses of the writable globals this function reads a pointer from."""
        out = set()
        # .bss has no file bytes, so section_of does not know it.
        writable = [(s["addr"], s["addr"] + s["size"]) for s in self.image.sections
                    if s["name"] in (".bss", ".data")]
        for _address, mnemonic, operands in self.body(start):
            loaded = re.match(r"0x([0-9a-f]+)\(%rip\),%r", operands) if mnemonic == "mov" else None
            if loaded and any(lo <= int(loaded[1], 16) < hi for lo, hi in writable):
                out.add(int(loaded[1], 16))
        return out

    def reported_names(self, start: int) -> set[str]:
        """Identifier strings this function passes as a first argument: the FUNCTION_STR
        of the engine's error reports is one of them."""
        out = set()
        for _address, mnemonic, operands in self.body(start):
            if mnemonic.startswith("mov") and operands.endswith(",%edi"):
                immediate = IMMEDIATE.match(operands)
                if immediate:
                    text = self.string(int(immediate[1], 16))
                    if text and NAME.match(text):
                        out.add(text)
        return out


def function_starts(image: Elf) -> list[int]:
    """Function entry points, from the binary search table of .eh_frame_hdr."""
    section = next((s for s in image.alloc if s["name"] == ".eh_frame_hdr"), None)
    if section is None:
        raise CalibrationError(".eh_frame_hdr is missing")
    data = image.data[section["offset"]:section["offset"] + section["size"]]
    # version 1, pcrel|sdata4 frame pointer, udata4 count, datarel|sdata4 table.
    if data[:4] != bytes((1, 0x1B, 0x03, 0x3B)):
        raise CalibrationError(f"unsupported .eh_frame_hdr encoding {data[:4].hex()}")
    count, = struct.unpack_from("<I", data, 8)
    return sorted(section["addr"] + struct.unpack_from("<i", data, 12 + 8 * i)[0] for i in range(count))


# -- GDExtension interface functions ---------------------------------------------------


def interface_function(binary: Binary, name: str) -> int:
    """The function the engine registers under this GDExtension interface name: the
    registration builds the name and then loads the function's address."""
    text = next(s for s in binary.image.sections if s["name"] == ".text")
    code = binary.image.data[text["offset"]:text["offset"] + text["size"]]
    found = set()
    for at in binary.image.find_bytes(b"\0" + name.encode() + b"\0"):
        string = at + 1
        needle = struct.pack("<I", string)
        reference = code.find(needle)
        while reference >= 0:
            body = binary.body(binary.function_of(text["addr"] + reference))
            loads = [i for i, (_a, _m, operands) in enumerate(body)
                     if operands.startswith(f"${string:#x},")]
            for load in loads:
                for _address, _mnemonic, operands in body[load + 1:load + 8]:
                    immediate = IMMEDIATE.match(operands)
                    if immediate and int(immediate[1], 16) in binary.start_set:
                        found.add(int(immediate[1], 16))
                        break
            reference = code.find(needle, reference + 1)
    if len(found) != 1:
        raise CalibrationError(f"interface function {name}: {len(found)} candidates")
    return found.pop()


# -- script method registrations -------------------------------------------------------


def registration_function(binary: Binary, names: list[str]) -> int:
    """The function that loads the most of a sample of these names: _bind_methods."""
    sections = {s["name"]: binary.image.data[s["offset"]:s["offset"] + s["size"]]
                for s in binary.image.sections if s["name"] in (".text", ".rodata")}
    addresses = {s["name"]: s["addr"] for s in binary.image.sections}
    # Long names are unlikely to be loaded for anything but their registration.
    sample = sorted(names, key=lambda name: (-len(name), name))[:24]
    loaded: dict[int, set[str]] = {}
    for name in sample:
        at = sections[".rodata"].find(name.encode() + b"\0")
        while at >= 0:
            needle = struct.pack("<I", addresses[".rodata"] + at)
            ref = sections[".text"].find(needle)
            while ref >= 0:
                start = binary.function_of(addresses[".text"] + ref)
                loaded.setdefault(start, set()).add(name)
                ref = sections[".text"].find(needle, ref + 1)
            at = sections[".rodata"].find(name.encode() + b"\0", at + 1)
    ranked = sorted(loaded, key=lambda start: -len(loaded[start]))
    if not ranked or len(loaded[ranked[0]]) * 2 <= len(sample):
        raise CalibrationError("no function registers the RenderingServer method names")
    if len(ranked) > 1 and len(loaded[ranked[1]]) * 2 > len(sample):
        raise CalibrationError("two functions register the RenderingServer method names")
    return ranked[0]


def decode_registrations(binary: Binary, function: int, slot_count: int,
                         prefix: int) -> dict[str, set[tuple[str, int]]]:
    """name -> {("virtual", slot) | ("function", address)}.

    A registration loads the member pointer and then the name, whether the two go to one
    outlined helper or to a MethodBind constructor and then bind_methodfi. An Itanium
    member pointer to a virtual is its vtable byte offset plus one; to a plain method it
    is the function's address.
    """
    out: dict[str, set[tuple[str, int]]] = {}
    pending: tuple[str, int] | None = None
    for _address, mnemonic, operands in binary.body(function):
        if mnemonic.startswith(("j", "call")):
            continue
        immediate = IMMEDIATE.match(operands)
        if not immediate:
            continue
        value = int(immediate[1], 16)
        if value % 8 == 1 and prefix <= value // 8 < slot_count:
            pending = ("virtual", value // 8)
        elif value in binary.start_set:
            pending = ("function", value)
        else:
            text = binary.string(value)
            if text and NAME.match(text) and pending:
                out.setdefault(text, set()).add(pending)
                pending = None
    return out


def adapter_virtual_calls(binary: Binary, function: int) -> set[int]:
    """Slots this method calls on its own `this` (arriving in %rdi). Branches are not
    followed: a register keeps its meaning in address order until it is overwritten,
    which holds for the short argument adapters this is used on."""
    this = {"rdi"}
    vtable: set[str] = set()
    pointers: dict[str, int] = {}
    slots: set[int] = set()
    saved_this: set[str] = set()
    for _address, mnemonic, operands in binary.body(function):
        parts = split_operands(operands)
        if mnemonic.startswith(("call", "jmp")):
            indirect = re.match(r"\*(0x[0-9a-f]+)?\(%(\w+)\)\Z", operands)
            if indirect and indirect[2] in vtable:
                slots.add(int(indirect[1] or "0", 16) // 8)
            elif operands.startswith("*%") and register(operands[1:]) in pointers:
                slots.add(pointers[register(operands[1:])] // 8)
            if mnemonic.startswith("call"):
                this -= VOLATILE
                vtable -= VOLATILE
                pointers = {r: v for r, v in pointers.items() if r not in VOLATILE}
            continue
        if not parts:
            continue
        destination = register(parts[-1])
        source = parts[0] if len(parts) == 2 else None
        if destination is None:
            # A store: remember a spill of `this`.
            if mnemonic.startswith("mov") and source and register(source) in this:
                saved_this.add(parts[-1])
            continue
        if mnemonic.startswith(("cmp", "test", "push")):
            continue
        new_this = source is not None and mnemonic == "mov" and (
            register(source) in this or source in saved_this)
        load = re.match(r"(0x[0-9a-f]+)?\(%(\w+)\)\Z", source or "") if mnemonic == "mov" else None
        offset = int(load[1] or "0", 16) if load else 0
        new_vtable = bool(load and not offset and load[2] in this)
        new_pointer = offset if load and load[2] in vtable else None
        this.discard(destination)
        vtable.discard(destination)
        pointers.pop(destination, None)
        if new_this:
            this.add(destination)
        if new_vtable:
            vtable.add(destination)
        if new_pointer is not None:
            pointers[destination] = new_pointer
    return slots


def interface_offsets(binary: Binary, function: int) -> set[int]:
    """Vtable byte offsets this function calls on another object: virtual calls made
    through a pointer it loads, and virtual member pointers it stores (a queued command
    keeps the method it will call as offset plus one)."""
    offsets: set[int] = set()
    vtable: set[str] = set()
    pointers: dict[str, int] = {}
    for _address, mnemonic, operands in binary.body(function):
        parts = split_operands(operands)
        if mnemonic.startswith(("call", "jmp")):
            indirect = re.match(r"\*(0x[0-9a-f]+)?\(%(\w+)\)\Z", operands)
            if indirect and indirect[2] in vtable:
                offsets.add(int(indirect[1] or "0", 16))
            elif operands.startswith("*%") and register(operands[1:]) in pointers:
                offsets.add(pointers[register(operands[1:])])
            if mnemonic.startswith("call"):
                vtable -= VOLATILE
                pointers = {r: v for r, v in pointers.items() if r not in VOLATILE}
            continue
        if len(parts) != 2:
            continue
        source, destination = parts[0], register(parts[1])
        if destination is None:
            stored = IMMEDIATE.match(source)
            if stored and mnemonic.startswith("mov"):
                value = int(stored[1], 16)
                if value % 8 == 1 and value < 0x1000:
                    offsets.add(value - 1)
            continue
        if mnemonic.startswith(("cmp", "test", "push")):
            continue
        load = re.match(r"(0x[0-9a-f]+)?\(%(\w+)\)\Z", source) if mnemonic == "mov" else None
        offset = int(load[1] or "0", 16) if load else 0
        new_pointer = offset if load and load[2] in vtable else None
        new_vtable = bool(load and not offset and new_pointer is None)
        vtable.discard(destination)
        pointers.pop(destination, None)
        if new_vtable:
            vtable.add(destination)
        if new_pointer is not None:
            pointers[destination] = new_pointer
    return offsets


# -- calls on one global object -----------------------------------------------------------

MEMORY = re.compile(r"(-?0x[0-9a-f]+)?\((%\w+)\)\Z")

def global_calls(binary: Binary, function: int, holder: int) -> list[tuple[str, int, int]]:
    """Virtual calls on the object whose pointer the global at `holder` holds, as
    ("direct" | "queued", vtable byte offset, instruction address), in address order.

    Direct is a call or jump through that object's vtable. Queued is an Itanium member
    pointer to a virtual (offset plus one) kept beside that object: stored in the word
    after it, or passed in %rdx with the object in %rsi. Branches are not followed."""
    objects: set[str] = set()
    vtables: set[str] = set()
    pointers: dict[str, int] = {}
    values: dict[str, int] = {}
    stored: set[tuple[str, int]] = set()
    out: list[tuple[str, int, int]] = []

    def member_pointer(value: int | None) -> bool:
        return value is not None and 8 < value < 0x1000 and value % 8 == 1

    for address, mnemonic, operands in binary.body(function):
        parts = split_operands(operands)
        if mnemonic.startswith(("call", "jmp")):
            indirect = re.match(r"\*(0x[0-9a-f]+)?\(%(\w+)\)\Z", operands)
            if indirect and indirect[2] in vtables:
                out.append(("direct", int(indirect[1] or "0", 16), address))
            elif operands.startswith("*%") and register(operands[1:]) in pointers:
                out.append(("direct", pointers[register(operands[1:])], address))
            if "rsi" in objects and member_pointer(values.get("rdx")):
                out.append(("queued", values["rdx"] - 1, address))
            if mnemonic.startswith("call"):
                objects -= VOLATILE
                vtables -= VOLATILE
                pointers = {r: v for r, v in pointers.items() if r not in VOLATILE}
                values = {r: v for r, v in values.items() if r not in VOLATILE}
            continue
        if len(parts) != 2 or mnemonic.startswith(("cmp", "test")):
            continue
        source, destination = parts[0], register(parts[1])
        immediate = IMMEDIATE.match(source)
        if destination is None:
            memory = MEMORY.match(parts[1])
            if memory and mnemonic.startswith("mov"):
                base, offset = memory[2], int(memory[1] or "0", 16)
                if register(source) in objects:
                    stored.add((base, offset))
                elif immediate and member_pointer(int(immediate[1], 16)) and (base, offset - 8) in stored:
                    out.append(("queued", int(immediate[1], 16) - 1, address))
            continue
        loaded = re.match(r"0x([0-9a-f]+)\(%rip\)\Z", source) if mnemonic == "mov" else None
        load = MEMORY.match(source) if mnemonic == "mov" else None
        offset = int(load[1] or "0", 16) if load else 0
        base = register(load[2]) if load else None
        new_object = bool(loaded and int(loaded[1], 16) == holder) or (
            mnemonic == "mov" and register(source) in objects)
        new_vtable = bool(load and not offset and base in objects)
        new_pointer = offset if base in vtables else None
        objects.discard(destination)
        vtables.discard(destination)
        pointers.pop(destination, None)
        values.pop(destination, None)
        stored = {(b, o) for b, o in stored if register(b) != destination}
        if new_object:
            objects.add(destination)
        if new_vtable:
            vtables.add(destination)
        if new_pointer is not None:
            pointers[destination] = new_pointer
        if immediate:
            values[destination] = int(immediate[1], 16)
    return out


# -- comparing functions between builds ------------------------------------------------


def masked(binary: Binary, function: int) -> list[str]:
    """The body with everything that depends on where code and data landed replaced:
    addresses, rip displacements, thread-local offsets and call targets. Field offsets,
    constants, registers and widths stay."""
    end = binary.function_end(function)
    out = []
    for _address, mnemonic, operands in binary.body(function):
        if mnemonic.startswith(("call", "j")) and not operands.startswith("*"):
            direct = TARGET.match(operands)
            if direct:
                target = int(direct[1], 16)
                operands = f"+{target - function:x}" if function <= target < end else "OUT"
        else:
            operands = re.sub(r"(?:-?0x[0-9a-f]+)?\(%rip\)", "RIP", operands)
            operands = re.sub(r"%fs:0x[0-9a-f]+", "%fs:TLS", operands)
            operands = IMMEDIATE.sub(
                lambda m: "$ADDR" if binary.image.section_of(int(m[1], 16)) else m[0], operands)
            operands = re.sub(
                r"(?<![$\w(])0x([0-9a-f]{6,})(?![0-9a-f(])",
                lambda m: "ADDR" if binary.image.section_of(int(m[1], 16)) else m[0], operands)
        out.append(f"{mnemonic} {operands}".rstrip())
    return out


def parameter_registers(binary: Binary, function: int) -> tuple[str, ...]:
    """The argument registers the entry code reads before writing them, each with the
    widest width read, up to the first call. Every RenderingServerDefault wrapper saves
    all of its parameters before it takes its queue's lock or calls anything."""
    arguments = ("rsi", "rdx", "rcx", "r8", "r9") + tuple(f"xmm{i}" for i in range(8))
    written: set[str] = set()
    read: dict[str, int] = {}
    for _address, mnemonic, operands in binary.body(function):
        if mnemonic.startswith("call"):
            break
        parts = split_operands(operands)
        if not parts:
            continue
        clears = mnemonic.startswith(("xor", "pxor")) and len(parts) == 2 and parts[0] == parts[1]
        writes_only = mnemonic.startswith(("mov", "lea", "set", "cvt", "pop")) or clears
        sources = [] if clears else parts[:-1] if writes_only and len(parts) > 1 else parts
        # A memory destination reads the registers that form its address.
        if writes_only and len(parts) > 1 and "(" in parts[-1]:
            sources = sources + [parts[-1]]
        for operand in sources:
            for token in re.findall(r"%\w+", operand):
                name = register(token)
                if name in arguments and name not in written:
                    width = operand_width(token, mnemonic) if operand == token else 64
                    read[name] = max(read.get(name, 0), width)
        destination = register(parts[-1])
        if destination and not mnemonic.startswith(("cmp", "test", "push", "j")):
            written.add(destination)
    return tuple(f"{name}:{read[name]}" for name in arguments if name in read)


def operand_width(token: str, mnemonic: str) -> int:
    name = token[1:]
    if name.startswith("xmm"):
        return 32 if mnemonic.endswith("ss") or mnemonic == "movd" else 64
    full = ALIASES.get(name, name)
    if name == full:
        return 64
    if name.startswith("e") or name.endswith("d"):
        return 32
    if name.endswith("w") or name in ("ax", "bx", "cx", "dx", "si", "di", "bp", "sp"):
        return 16
    return 8


def field_accesses(binary: Binary, function: int, argument: str) -> list[tuple[int, int, int]]:
    """(instruction address, offset, width) of every memory access through the pointer that arrives in
    `argument`, followed through register copies and stack spills in address order. A
    `lea` of a field counts with width 0. Accesses through a copy made in a later branch
    are seen in address order only, so compare functions of the same shape."""
    holders = {argument}
    spills: set[str] = set()
    out: list[tuple[int, int, int]] = []
    for address, mnemonic, operands in binary.body(function):
        parts = split_operands(operands)
        if mnemonic.startswith("call"):
            holders -= VOLATILE
            continue
        if not parts or mnemonic.startswith("j"):
            continue
        for index, operand in enumerate(parts):
            memory = re.match(r"(-?0x[0-9a-f]+)?\((%\w+)(?:,[^)]*)?\)\Z", operand)
            if memory and register(memory[2]) in holders:
                out.append((address, int(memory[1] or "0", 16), 0 if mnemonic.startswith("lea") else
                            access_width(mnemonic, parts, index)))
        if len(parts) < 2:
            continue
        source, destination = parts[0], register(parts[-1])
        if destination is None:
            if mnemonic.startswith("mov") and re.match(r"(?:0x[0-9a-f]+)?\(%rsp\)\Z", parts[-1]):
                if register(source) in holders:
                    spills.add(parts[-1])
                else:
                    spills.discard(parts[-1])
            continue
        if mnemonic.startswith(("cmp", "test", "bt")):
            continue
        keeps = mnemonic in ("mov", "movq") and (register(source) in holders or source in spills)
        holders.discard(destination)
        if keeps:
            holders.add(destination)
    return out


def fields_through(binary: Binary, function: int, argument: str) -> set[tuple[int, int]]:
    """The distinct (offset, width) pairs of field_accesses."""
    return {(offset, width) for _address, offset, width in field_accesses(binary, function, argument)}


def access_width(mnemonic: str, parts: list[str], index: int) -> int:
    """Bytes a memory operand touches, from the suffix or the other operand."""
    for prefix, width in (("movdq", 16), ("movap", 16), ("movup", 16), ("movsd", 8), ("movss", 4),
                          ("movq", 8), ("movd", 4), ("movzb", 1), ("movsb", 1), ("movzw", 2),
                          ("movsw", 2), ("movslq", 4)):
        if mnemonic.startswith(prefix):
            return width
    other = parts[1 - index] if len(parts) == 2 else ""
    if other.startswith("%"):
        return operand_width(other, mnemonic) // 8
    return {"b": 1, "w": 2, "l": 4, "q": 8}.get(mnemonic[-1], 0)
