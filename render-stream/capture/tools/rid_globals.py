"""Which object each global of the headless renderer holds, read from the instructions that store it.

RenderingServerDefault::init and the dummy compositor's creator are followed into direct calls
and resolved virtual calls that are handed a new object, keeping what is written into objects and
globals. Each function is followed until the state before every instruction stops changing: where
paths join, and where a function returns, a value that differs between them is unknown (null aside,
where the other is a new object). Then each instruction runs once more and what it writes is kept.
A call's result is a new object, named by the calls that led to it. The dummy compositor's creator
is the one function that returns an object with RasterizerDummy's vtable; the call through the
pointer that RasterizerDummy::make_current stores it in runs it.

A global or field written with two different objects, or with an object and also a value the
trace cannot name (null aside), is left out, so what depends on it stays unresolved. An
instruction the trace does not model leaves unknown what it could write; where that cannot be
told, no construction traced through it can be read. An indexed or string write into a new object
leaves unknown every field it could reach. A write through an address the trace cannot name, and
what a call that is not followed writes, are not seen. A trace that runs out of budget
fails. Nothing here names an address.
"""

from __future__ import annotations

import bisect
import heapq
import re
import struct

from calibrate import CalibrationError
from fork_binary import TARGET, VOLATILE, split_operands
from rid_walk import BAD, MEM, STACK, State, Walk, place, register

COMPOSITOR = "15RasterizerDummy"
OCCLUSION = "26RendererSceneOcclusionCull"
DEPTH = 5
UNNAMED = ("unnamed",)  # a stored value that is neither a new object, a vtable nor null
BUDGET = 1_000_000
# Instructions that write an area the operands do not bound, or write where no operand says.
UNBOUNDED = ("xsave", "fxsave", "fsave", "fnsave", "fstenv", "fnstenv", "maskmov", "vmaskmovdqu",
             "movdir64b", "enqcmd", "clzero")
WIDEST = 64  # bytes, the widest store of one instruction
COUNTED = 0x1000  # elements: a string store with a longer count is taken to have no bound
ELEMENT = {"b": 1, "w": 2, "l": 4, "d": 4, "%al": 1, "%ax": 2, "%eax": 4}
VECTOR_REGISTER = re.compile(r"%[xyz]mm(\d+)\Z")


def is_new(v) -> bool:
    return v is not None and v[0] == "U"


def absent(obj, state: State) -> bool:
    """Whether a path has not made the object: one named by a call it has not come by."""
    return is_new(obj) and isinstance(obj[1], (int, tuple)) and obj not in state.filled


def same(a, b):
    """The value two paths agree on; None where they differ."""
    if a == b:
        return a
    if a == ("C", 0) and is_new(b):
        return b
    if b == ("C", 0) and is_new(a):
        return a
    return None


def differing(old: State, new: State) -> tuple[dict, list]:
    """(the memory of two states with what they do not agree on unknown, those places). Each state's
    entries lie apart from each other. A path that has not made an object says nothing about it."""
    a, b = old.m, new.m
    out, unsure = dict(a), {}
    for key in {key for key, _entry in a.items() ^ b.items()}:
        left, right = a.get(key), b.get(key)
        if left is None and absent(key[0], old):
            out[key] = right
            continue
        if right is None and absent(key[0], new):
            continue
        agreed = same(left[1], right[1]) if left and right and left[0] == right[0] else None
        if agreed is not None:
            out[key] = (left[0], agreed)
            continue
        out.pop(key, None)
        unsure.setdefault(key[0], []).append((key[1], key[1] + max(e[0] for e in (left, right) if e)))
    if not unsure:
        return out, []
    kept: dict = {}
    for key in [key for key in out if key[0] in unsure]:
        kept.setdefault(key[0], []).append(key)
    places = []
    for obj, spans in unsure.items():
        # An agreed entry that overlaps an unsure one is unsure too. It lies in both states, so
        # it can overlap no further entry.
        apart = merged(spans)
        starts = [lo for lo, _hi in apart]
        for key in kept.get(obj, ()):
            lo, hi = key[1], key[1] + out[key][0]
            at = bisect.bisect_left(starts, hi)
            if at and lo < apart[at - 1][1]:
                spans.append((lo, hi))
                del out[key]
        for lo, hi in merged(spans):
            out[obj, lo] = (hi - lo, None)
            places.append((obj, lo, hi - lo))
    return out, places


def merged(spans: list) -> list:
    """The spans in order, overlapping ones as one."""
    out: list = []
    for lo, hi in sorted(spans):
        if out and lo < out[-1][1]:
            out[-1][1] = max(out[-1][1], hi)
        else:
            out.append([lo, hi])
    return out


def join(old: State, new: State) -> tuple[State, list, bool]:
    """(what both states agree on, the places of memory they do not, whether it differs from `old`)."""
    out = old.copy()
    out.r = {}
    for name in old.r.keys() & new.r.keys():
        v = same(old.r[name], new.r[name])
        if v is not None:
            out.r[name] = v
    out.m, places = differing(old, new)
    out.filled = old.filled | new.filled  # in a construction trace: the objects a path has made
    if old.f != new.f:
        out.f = None
    if old.sp != new.sp:
        out.sp = min(old.sp, new.sp)
        out.m = {k: (s, None) if k[0] == STACK else (s, v) for k, (s, v) in out.m.items()}
    return out, places, (out.r, out.m, out.f, out.sp, out.filled) != (old.r, old.m, old.f, old.sp, old.filled)


class Straight(Walk):
    """The walk's reading of instructions, for the pass through constructors: every value stored
    is handed to `kept`, and a write at an address it cannot name changes nothing that is kept.
    `stores`: object -> every (offset, size, value) stored into it, for rid_owners; a size of None
    is every byte from the offset on (None: all of it) overwritten, with why as the value."""

    def __init__(self, binary, kept) -> None:
        super().__init__(binary)
        self.kept = kept
        self.stores: dict = {}
        # Set while a function's states are still changing: nothing is kept then.
        self.quiet = False
        # Instructions that write where the trace cannot tell.
        self.untold: set = set()
        self.unmodelled = False

    def problem(self, pc: int, what: str, detail: str = "") -> None:
        if "does not model" in what:
            self.unmodelled = True
        super().problem(pc, what, detail)

    def write(self, st, obj, offset, size, v) -> None:
        super().write(st, obj, offset, size, v)
        if self.quiet or obj == STACK:
            return
        self.stores.setdefault(obj, []).append((offset, size, v))
        for at, held in ((offset, size), (offset + 8, 8)) if size == 16 else ((offset, size),):
            entry = st.m.get((obj, at))
            if entry and entry[0] == 8:
                self.kept(obj, at, entry[1])

    def overwritten(self, st, obj, offset: int | None, why: str) -> None:
        """Every byte of `obj` from `offset` on (None: all of it) may have been written."""
        for (b, o), (s, _v) in list(st.m.items()):
            if b == obj and (offset is None or o + s > offset):
                self.write(st, b, o, s, None)
        if not self.quiet:
            self.stores.setdefault(obj, []).append((offset, None, why))

    def indexed(self, st, operand: str, why: str) -> bool:
        """A write at an operand the walk cannot place: whether it names the new object written."""
        matched = MEM.match(operand)
        if not matched:
            return False
        _segment, _displacement, base, index, scale = matched.groups()
        for register in (base, index if scale in (None, "1") else None):
            k = place(self.reg(st, register)) if register else None
            if k and is_new(k[0]):
                self.overwritten(st, k[0], None, why)
                return True
        return False

    def store(self, st, pc, operand, v, w) -> None:
        super().store(st, pc, operand, v, w)
        if place(self.address(st, operand)) is None:
            self.indexed(st, operand, f"{pc:#x}: an indexed store {operand}")

    def string_instruction(self, pc, m, st) -> None:
        k = place(st.r.get("rdi")) if m.startswith(("movs", "stos")) else None
        count = st.r.get("rcx")
        super().string_instruction(pc, m, st)
        if not (k and is_new(k[0])):
            return
        if not (count and count[0] == "C" and 0 <= count[1] <= COUNTED):
            self.overwritten(st, k[0], k[1], f"{pc:#x}: {m}")
            return
        # A repeat writes `count` elements; without the prefix the listing drops, one.
        end = k[1] + max(count[1], 1) * self.element
        for at in range(k[1], end, 8):
            self.write(st, k[0], at, min(8, end - at), None)

    def data(self, pc, m, p, st) -> None:
        self.unmodelled = m.startswith(UNBOUNDED)
        # The bytes of one element of a string instruction: its suffix, or the register it stores.
        self.element = ELEMENT.get(p[0] if m == "stos" and p else m[-1:], 8)
        if not self.unmodelled:
            super().data(pc, m, p, st)
        if self.unmodelled:
            self.unread(st, pc, m, p)

    def unread(self, st, pc: int, m: str, p: list) -> None:
        """An instruction the walk does not model: what it could write is unknown."""
        why = f"{pc:#x}: {m} {','.join(p)}".strip()
        operand = p[-1] if p else None
        in_memory = operand is not None and (not operand.startswith("%") or ":" in operand)
        a = self.address(st, operand) if in_memory else None
        st.f = None
        if operand is not None and not m.startswith(UNBOUNDED):
            if not in_memory:
                # The last operand is the destination; every other register keeps what it holds.
                vector = VECTOR_REGISTER.match(operand)
                name = f"xmm{vector[1]}" if vector else register(operand)
                if name:
                    st.r.pop(name, None)
                    return
            k = place(a) if in_memory and a != BAD else None
            if k:
                for at in range(k[1], k[1] + WIDEST, 8):
                    self.write(st, k[0], at, 8, None)
                return
            if in_memory and self.indexed(st, operand, why):
                return
        if not self.quiet:
            self.untold.add(why)

    def forget_constants(self, st: State, obj=None, offset=None, frame=True) -> None:
        return

    def reaches(self, st: State, obj, offset: int, length=None, seen=None) -> bool:
        return False  # no RID is in a construction trace


class Trace:
    def __init__(self, binary, factory: dict[int, int] | None = None) -> None:
        """`factory`: global holding a function pointer -> the creator that pointer is set to."""
        self.walk = Straight(binary, self.record)
        self.b = binary
        self.points: dict[int, bool] = {}
        self.factory = factory or {}
        self.globals: dict[int, set] = {}
        self.fields: dict[tuple, set] = {}
        self.budget = BUDGET
        self.calls: tuple = ()  # the calls that led to the function being followed
        # What a function left and returned from one state, while nothing was being kept.
        self.settled: dict = {}
        self.orders: dict = {}  # entry -> instruction -> its place in reverse postorder

    def vtable_at(self, address: int) -> list:
        """The function pointers from an address point to the first word that is none."""
        out = []
        while len(out) < 1024:
            at = self.b.image.vaddr_to_offset(address + 8 * len(out))
            if at is None:
                break
            word = struct.unpack_from("<Q", self.b.image.data, at)[0]
            if word and word not in self.b.start_set and not self.walk.in_plt(word):
                break
            out.append(word)
        return out

    def record(self, obj, offset: int, v) -> None:
        """A value stored into a global or an object. A null is what stands there before the
        object does."""
        if v == ("C", 0):
            return
        if v is None or not (v[0] == "U" or v[0] == "C" and self.is_vtable(v[1])):
            v = UNNAMED
        if obj == "global":
            self.globals.setdefault(offset, set()).add(v)
        elif v[0] == "C":
            # A base constructor writes its vtable before the derived one: the last wins.
            self.fields[obj, offset] = {v}
        else:
            self.fields.setdefault((obj, offset), set()).add(v)

    def is_vtable(self, address: int) -> bool:
        if address not in self.points:
            at = self.b.image.vaddr_to_offset(address) \
                if self.b.image.section_of(address) in (".data.rel.ro", ".data.rel.ro.local", ".rodata") else None
            self.points[address] = at is not None and \
                struct.unpack_from("<Q", self.b.image.data, at)[0] in self.b.start_set
        return self.points[address]

    def run(self, function: int, st: State, depth: int = 0):
        """Follow `function` from state `st`: its result, and `st` updated by what it leaves
        behind, each only what every path that returns agrees on."""
        quiet = self.walk.quiet
        key = (function, depth, self.calls, st.sp, st.f, st.filled, frozenset(st.r.items()),
               frozenset(st.m.items()))
        if quiet and key in self.settled:
            left, made, result = self.settled[key]
            if left is not None:
                st.m = {**{k: v for k, v in st.m.items() if k[0] == STACK}, **left}
                st.filled |= made
            return result
        self.walk.quiet = True
        order = self.order(function)
        before, exits = {function: st.copy()}, {}
        pending, waiting = [(0, function)], {function}
        differed: set = set()
        while pending:
            _place, pc = heapq.heappop(pending)
            waiting.discard(pc)
            successors, leaves = self.step(before[pc].copy(), pc, depth)
            if leaves is not None:
                exits[pc] = leaves
            for nxt, state in successors:
                if nxt not in before:
                    before[nxt] = state
                else:
                    before[nxt], places, changed = join(before[nxt], state)
                    differed.update(places)
                    if not changed:
                        continue
                if nxt not in waiting:
                    waiting.add(nxt)
                    heapq.heappush(pending, (order.get(nxt, len(order)), nxt))
        self.walk.quiet = quiet
        if not quiet:
            # Once more over the settled states, in the order the paths branch: a base
            # constructor's vtable is written before the derived one.
            seen, work = set(), [function]
            while work:
                pc = work.pop()
                while pc is not None and pc not in seen:
                    seen.add(pc)
                    successors, _leaves = self.step(before[pc].copy(), pc, depth)
                    work += [nxt for nxt, _state in successors[1:]]
                    pc = successors[0][0] if successors else None
        out, result = None, None
        for pc in sorted(exits):
            state = exits[pc]
            returned = state.r.get("rax")
            if out is None:
                out, result = state, returned
                continue
            out, places, _changed = join(out, state)
            differed.update(places)
            if result == returned or returned == ("C", 0):
                continue
            if result == ("C", 0):
                result = returned
            elif any(is_new(v) or v == UNNAMED for v in (result, returned)):
                result = UNNAMED
            else:
                result = None
        if not quiet:
            for obj, offset, size in sorted(differed, key=str):
                if is_new(obj):
                    self.walk.stores.setdefault(obj, []).append((offset, size, None))
        left = None if out is None else {k: v for k, v in out.m.items() if k[0] != STACK}
        made = frozenset() if out is None else out.filled
        if quiet:
            self.settled[key] = left, made, result
        if left is not None:
            st.m = {**{k: v for k, v in st.m.items() if k[0] == STACK}, **left}
            st.filled |= made
        return result

    def order(self, entry: int) -> dict[int, int]:
        """The instructions reached from `entry` in reverse postorder, so that what leads into one
        is mostly settled before it is followed."""
        if entry not in self.orders:
            done, seen, work = [], {entry}, [(entry, iter(self.successors(entry)))]
            while work:
                pc, rest = work[-1]
                for nxt in rest:
                    if nxt not in seen:
                        seen.add(nxt)
                        work.append((nxt, iter(self.successors(nxt))))
                        break
                else:
                    done.append(pc)
                    work.pop()
            self.orders[entry] = {pc: place for place, pc in enumerate(reversed(done))}
        return self.orders[entry]

    def successors(self, pc: int) -> list[int]:
        """Where the instruction at `pc` can go on in its function, going by what it says."""
        ins = self.walk.at(pc)
        if ins is None or ins[0] in ("ret", "retq", "ud2", "hlt"):
            return []
        m, o, nxt = ins
        matched = TARGET.match(o)
        target = int(matched[1], 16) if matched and m.startswith(("j", "loop")) else None
        if m == "jmp":
            return [target] if target is not None and target not in self.b.start_set else []
        return [nxt] if target is None else [nxt, target]

    def step(self, s: State, pc: int, depth: int) -> tuple[list, State | None]:
        """One instruction on state `s`: ([(next, state)], the state it returns with). The
        fall-through comes first."""
        if self.budget <= 0:
            raise CalibrationError(f"the trace ran out of budget at {pc:#x}: not followed to its end")
        self.budget -= 1
        ins = self.walk.at(pc)
        if ins is None:
            return [], None
        m, o, nxt = ins
        if m in ("ret", "retq"):
            return [], s
        if m in ("ud2", "hlt"):
            return [], None
        if m.startswith("call") or m == "jmp":
            target = self.target(s, pc, o)
            if m == "jmp" and TARGET.match(o) and not (target in self.b.start_set):
                return [(target, s)], None
            self.call(s, pc, target, depth)
            return ([], s) if m == "jmp" else ([(nxt, s)], None)
        if m.startswith(("j", "loop")):
            matched = TARGET.match(o)
            taken = [(int(matched[1], 16), s.copy())] if matched else []
            return [(nxt, s), *taken], None
        self.walk.data(pc, m, split_operands(o), s)
        return [(nxt, s)], None

    def target(self, st: State, pc: int, operands: str):
        """The function a call or jump goes to: an address, a creator, or None."""
        direct = TARGET.match(operands)
        if direct:
            return int(direct[1], 16)
        operand = operands[1:]
        memory = "(" in operand or not operand.startswith("%")
        v = self.walk.load(st, pc, operand, 64) if memory else self.walk.reg(st, operand)
        if v and v[0] == "F" and v[1] == "global":
            return self.factory.get(v[2])
        if v and v[0] == "C":
            return v[1] if v[1] in self.b.start_set else None
        # A virtual call on an object whose vtable was written.
        if v and v[0] == "F" and isinstance(v[1], tuple) and v[1][0] == "F" and v[1][2] == 0:
            table = self.fields.get((v[1][1], 0))
            if table and len(table) == 1:
                slots = self.vtable_at(next(iter(table))[1])
                if v[2] % 8 == 0 and v[2] // 8 < len(slots) and slots[v[2] // 8] in self.b.start_set:
                    return slots[v[2] // 8]
        return None

    def call(self, st: State, pc: int, target, depth: int) -> None:
        handed = st.r.get("rdi")
        obj = place(handed)
        follow = target is not None and depth < DEPTH and not self.walk.in_plt(target) and (
            target in self.factory.values() or obj is not None and isinstance(obj[0], tuple) and obj[0][0] == "U")
        result = None
        if follow:
            inner = st.copy()
            inner.sp -= 8
            inner.f = None
            inner.r.pop("rax", None)  # what the caller left there is no result of this function
            self.calls += (pc,)
            result = self.run(target, inner, depth + 1)
            self.calls = self.calls[:-1]
            st.m = {**{k: v for k, v in st.m.items() if k[0] == STACK},
                    **{k: v for k, v in inner.m.items() if k[0] != STACK}}
            st.filled = inner.filled
        for r in list(st.r):
            if r in VOLATILE or r.startswith("xmm"):
                del st.r[r]
        st.f = None
        if result != UNNAMED:  # it returns one of several objects: none is named
            if not is_new(result):
                result = ("U", (*self.calls, pc) if self.calls else pc)
                st.filled |= {result}
            st.r["rax"] = result

    def object_at(self, address: int):
        held = self.globals.get(address)
        v = next(iter(held)) if held and len(held) == 1 else None
        return v if v and v[0] == "U" else None

    def vtable_of(self, obj) -> list | None:
        held = self.fields.get((obj, 0))
        if not held or len(held) != 1:
            return None
        v = next(iter(held))
        return self.vtable_at(v[1]) if v[0] == "C" else None


def address_point(binary, typeinfo_name: str) -> set[int]:
    """The address points of the vtables of a class."""
    out = set()
    for name in binary.image.find_bytes(typeinfo_name.encode() + b"\0"):
        offset = binary.image.vaddr_to_offset(name)
        if binary.image.data[offset - 1:offset] != b"\0":
            continue
        for reference in binary.image.find_pointers_to(name):
            out |= {at + 8 for at in binary.image.find_pointers_to(reference - 8)}
    return out


def creator(binary) -> int:
    """The function that returns a new RasterizerDummy."""
    points = address_point(binary, COMPOSITOR)
    if not points:
        raise CalibrationError(f"no vtable of {COMPOSITOR}")
    found = set()
    for point in points:
        for function in sorted({binary.function_of(a) for a in binary.listing.references(point)}):
            trace = Trace(binary)
            result = trace.run(function, State())
            if result and result[0] == "U" and trace.fields.get((result, 0)) == {("C", point)}:
                found.add(function)
    if len(found) != 1:
        raise CalibrationError(f"{len(found)} functions return a new {COMPOSITOR}")
    return found.pop()


def factory_globals(binary, function: int) -> set[int]:
    """The globals the address of `function` is stored in."""
    out = set()
    stored = re.compile(rf"\${function:#x},0x([0-9a-f]+)\(%rip\)\Z")
    for address in binary.listing.references(function):
        for at, mnemonic, operands in binary.body(binary.function_of(address)):
            matched = stored.match(operands) if at == address and mnemonic.startswith("mov") else None
            if matched:
                out.add(int(matched[1], 16))
    return out


def subclasses(binary, typeinfo_name: str) -> list[tuple[int, list]]:
    """(address point, vtable) of the classes whose single base is this one
    (__si_class_type_info), and of theirs: their typeinfo holds the base's after its own name."""
    frontier, out = [], []
    for name in binary.image.find_bytes(typeinfo_name.encode() + b"\0"):
        offset = binary.image.vaddr_to_offset(name)
        if binary.image.data[offset - 1:offset] != b"\0":
            continue
        frontier += [reference - 8 for reference in binary.image.find_pointers_to(name)]
    while frontier:
        base = frontier.pop()
        for at in binary.image.find_pointers_to(base):
            own = at - 16
            points = binary.image.find_pointers_to(own)
            out += [(point + 8, Trace(binary).vtable_at(point + 8)) for point in points
                    if Trace(binary).is_vtable(point + 8)]
            if points:
                frontier.append(own)
    return out


class Globals:
    """`vtables`: object expression -> vtable, for Walk; `occlusion`: the expression of the
    occlusion culling object and every vtable it may have. `trace` is the pass through init;
    `subclass_points` are the address points of `occlusion_tables` after the first."""

    def __init__(self, vtables: dict, occlusion, occlusion_tables: list, trace: Trace,
                 subclass_points: list[int]) -> None:
        self.vtables, self.occlusion, self.occlusion_tables = vtables, occlusion, occlusion_tables
        self.trace, self.subclass_points = trace, subclass_points


def derive(binary, server_init: int) -> Globals:
    """The objects of the headless renderer's globals, from RenderingServerDefault::init."""
    function = creator(binary)
    holders = factory_globals(binary, function)
    if not holders:
        raise CalibrationError("the dummy compositor's creator is stored in no global")
    trace = Trace(binary, {holder: function for holder in holders})
    st = State()
    st.r["rdi"] = ("U", "server")
    trace.run(server_init, st)

    vtables, occlusion = {}, []
    base = address_point(binary, OCCLUSION)
    for address in sorted(trace.globals):
        obj = trace.object_at(address)
        if obj is None:
            continue
        expression = ("F", "global", address, 64)
        table = trace.vtable_of(obj)
        if table:
            vtables[expression] = table
            if trace.fields[obj, 0] <= {("C", point) for point in base}:
                occlusion.append(expression)
        for (holder, offset), held in trace.fields.items():
            if holder == obj and offset and len(held) == 1:
                member = next(iter(held))
                inner = trace.vtable_of(member) if member[0] == "U" else None
                if inner:
                    vtables["F", expression, offset, 64] = inner
    if len(occlusion) != 1:
        raise CalibrationError(f"{len(occlusion)} globals hold the occlusion culling object")
    derived = subclasses(binary, OCCLUSION)
    tables = [vtables[occlusion[0]], *(table for _point, table in derived)]
    return Globals(vtables, occlusion[0], tables, trace, [point for point, _table in derived])
