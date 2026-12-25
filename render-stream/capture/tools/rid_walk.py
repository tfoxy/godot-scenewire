"""Follow one private RID through an engine function, on the disassembly only (nothing is run).

A private RID is tag<<32 | (2^31 + n): an index no engine owner can have allocated. The walk
explores every path the RID can take and decides a branch only where the RID itself decides it:

  - RID == 0 is false;
  - the index is at or above a constant below 2^31;
  - the index is at or above an owner's max_alloc. A 32-bit field counts as one only where the
    branch that stays in range does an RID_Alloc lookup with it: it divides the index by the
    field 4 bytes before (elements_in_chunk) and reads the pointer 20 bytes before (chunks).
    That max_alloc stays below 2^31 is not shown here;
  - both sides are constants the walked code itself produced.

Every other branch is taken both ways. `problems` collects what the walk cannot follow with the
RID in it: address arithmetic on the RID, an instruction it does not model, a call or jump it
cannot resolve, a place it cannot name. A path ends at its first problem. No problem means the
RID was never used as an index or an address.

A place has one name here: memory reached by two different expressions counts as two places.
So that a RID cannot be stored under one name and read under another unnoticed, `writes` keeps
every write of it, or of a value made from it, outside the walk's own stack frame, for the caller
to judge (`writes()` lists them for a `walk_call`). The frame itself has one name per slot: a
stack address that would be stored outside the frame, or where the walk cannot follow it, is a
problem, and a callee that can reach the RID through pointers it is handed is walked.

A call that is allowed to keep the RID (`keeps`; free_rid is not) may store it where the walk
cannot name the place, a stack one apart. The write is listed, and from there on every load on
the path from a place without a name may be the RID. A load by a name is not: as with a RID
stored under one name and read under another, that is for who judges `writes`. A queued command
starts so only where the path that stored also filled its block: a call's direct path and its
queued one are alternatives.

A skipped callee may keep, or return, a stack address it is handed in a register or as a stack
argument (what a callee the walk reads takes; for one it does not, whatever lies where its
arguments would): putting the RID into such a slot afterwards is a problem too. For the same
reason a write to a place without a name forgets what the frame holds at and above such an
address, and no other slot: no other stack address is anywhere it could have come from.

One stack address may leave the frame: the return slot of a call whose queued command the caller
waits for. It has to be stored at RETURN_FIELD of a command block with its sync flag set, and
every path from there to a return has to pass a condition wait. The command is then walked with
that slot as an object of its own, ("retslot",): what it writes there is listed, and the RID
coming back that way is a problem, since the caller is not walked past the wait with it.

What the model below rests on. GCC may keep a value in a volatile register across a callee it
knows not to write it (-fipa-ra), so a register that may hold the RID before a call to a function
the walk reads still may afterwards, unless that function writes it somewhere (`written_by`); a
callee the walk enters leaves what it left. The type word 23 is `VARIANT_RID`: a write that reaches
it through a place without a name is not seen, and the walk would go on following the RID case of
a type switch alone. The condition wait is CommandQueueMT's, from the engine's source.

The model, which the walk assumes and does not show (one a line; `ASSUMPTIONS` reads them):
  - a callee given neither the RID nor a pointer that leads to within 64 bytes below it does not reach it;
  - a callee's arguments are the six integer argument registers and the stack;
  - a callee handed the address of a local reaches, and returns, no more than the local;
  - a call's stack arguments lie under its caller's return address, a tail call's one frame out;
  - a callee is given only what it can read of an argument register before writing it (`takes`);
  - no value is kept in an argument register across a library or an unresolved call;
  - a library callee is given only what its signature has, and no compiler reads what it leaves;
  - a compiler takes a volatile register that any path of a callee writes as overwritten by it;
  - a Variant's type word 23 outside the stack survives a write to a place without a name;
  - a write to a place without a name reaches the frame only at and above a handed stack address;
  - a queued command's Variant written as 0 and then 23 is read as 23, and its RID() likewise as the RID;
  - in a call that may keep the RID, what the method's other arguments point at are places of their own;
  - the condition wait after a command with its sync flag set ends only once the command has run.
"""

from __future__ import annotations

import copy
import re

from fork_binary import TARGET, VOLATILE, operand_width, register, split_operands

# The RID, its index (low word), its validator (high word), and anything derived from them.
RID, IDX, VAL, T = ("RID",), ("IDX",), ("VAL",), ("T",)
TAINT = {RID, IDX, VAL, T}
VARIANT_RID = ("C", 23)  # Variant::RID, the type word of a Variant that holds a RID
STACK = ("stack",)
# The module docstring's assumptions, as the verifier prints them.
ASSUMPTIONS = tuple(line[4:].rstrip(";.") for line in __doc__.split("`ASSUMPTIONS` reads them):")[1].splitlines()
                    if line.startswith("  - "))
BAD = ("BAD",)  # an address made from the RID
MISSING = ("MISSING",)  # nothing was stored at a place
NEAR = 0x40
TAKES_DEPTH = 4
RETURN_FIELD = 0x28  # where a command that returns a value holds the caller's return slot
WAIT = "pthread_cond_wait"
RETSLOT = ("retslot",)
ARGS = ("rdi", "rsi", "rdx", "rcx", "r8", "r9")
# A scalar float comparison reads one lane of its memory operand, not the register's width.
SCALAR_COMPARE = {"comiss": 32, "ucomiss": 32, "comisd": 64, "ucomisd": 64}
# Every register a call may overwrite.
SCRATCH = frozenset(VOLATILE) | {f"xmm{i}" for i in range(16)}
MEM = re.compile(r"(?:%(fs|gs):)?(-?0x[0-9a-f]+)?(?:\((%\w+)?(?:,(%\w+))?(?:,(\d))?\))?\Z")
JCC = {"je": "e", "jne": "ne", "jb": "b", "jae": "ae", "ja": "a", "jbe": "be"}
PLT = re.compile(r"<([\w@.]+?)(?:@\S*)?>\s*\Z")
NORETURN = {"abort", "exit", "_exit", "__cxa_throw", "__cxa_rethrow", "_Unwind_Resume",
            "__stack_chk_fail", "_ZSt9terminatev", "__cxa_bad_cast", "longjmp", "siglongjmp",
            "__assert_fail"}
# How many register arguments a library function takes; an unlisted one takes all six.
LIBRARY = {"pthread_mutex_lock": 1, "pthread_mutex_unlock": 1, "pthread_mutex_trylock": 1, "malloc": 1,
           "free": 1, "realloc": 2, "calloc": 2, "powf": 0, "pow": 0, "sqrtf": 0, "sincosf": 2,
           "pthread_cond_broadcast": 1, "pthread_cond_signal": 1, "pthread_cond_wait": 2,
           "strlen": 1, "memcpy": 3, "memset": 3, "memmove": 3, "fflush": 1, "fwrite": 4,
           "abort": 0, "exit": 1, "_exit": 1, "__cxa_throw": 3, "__cxa_rethrow": 0, "_Unwind_Resume": 1,
           "__stack_chk_fail": 0, "_ZSt9terminatev": 0, "__cxa_bad_cast": 0, "longjmp": 2,
           "siglongjmp": 2, "__assert_fail": 4}
# Instructions whose register uses are all in their operands, but for the ones `takes` adds. Any
# other one is taken to read every argument register.
EXPLICIT = re.compile(r"(?:mov\w*|cmov\w+|set\w+|lea|push\w?|pop\w?|test[bwlq]?|cmp[bwlq]?|xchg[bwlq]?"
                      r"|mul[bwlq]?|i?div[bwlq]?|cltq|cltd|cqto|cwtl)\Z")

# Integer instructions whose last operand becomes a function of the operands.
ALU = re.compile(r"(?:add|adc|sub|sbb|and|andn|or|xor|not|neg|inc|dec|shl|shr|sar|sal|rol|ror|shld|shrd"
                 r"|shlx|shrx|sarx|rorx|imul|bsf|bsr|lzcnt|tzcnt|popcnt|bswap|blsr|blsi|blsmsk|bextr"
                 r"|bzhi)[bwlq]?\Z")
# The same for vector and floating point instructions.
VECTOR = re.compile(
    r"(?:p(?:add|sub|and|andn|or|xor|sll|srl|sra|shuf|cmp|min|max|mul|madd|avg|abs|sign|alignr|sad|blend)\w*"
    r"|(?:add|sub|mul|div|min|max|sqrt|rcp|rsqrt|round|dp|hadd|hsub)(?:ss|sd|ps|pd)"
    r"|(?:and|andn|or|xor|unpckl|unpckh|shuf|blend|blendv)(?:ps|pd)|cmp\w*(?:ss|sd|ps|pd)|cvt\w+"
    r"|punpck\w+|pack\w+|pmovmskb|movmsk(?:ps|pd)|pextr\w+|pinsr\w+|insertps|extractps|pmov[sz]x\w+)\Z")
WIDE_MOVES = {"movdqa", "movdqu", "movaps", "movups", "movapd", "movupd", "movntdq", "movntps",
              "movntpd", "lddqu"}
LANE_MOVES = {"movq": 64, "movd": 32, "movsd": 64, "movss": 32, "movlps": 64, "movlpd": 64,
              "movhps": 64, "movhpd": 64, "movhlps": 64, "movlhps": 64, "movddup": 64,
              "punpcklqdq": 128, "punpckhqdq": 128}
NO_EFFECT = ("nop", "endbr", "lfence", "mfence", "sfence", "pause", "cld", "fwait")
# What leaves 0 of a register with itself. The scalar and floating subtractions do not: they keep the
# lanes they do not write, and a NaN stays one.
ZEROING = re.compile(r"(?:xor|sub)[bwlq]?|pxor|xorps|xorpd|psub\w+")
# What the time stamp and identification instructions write.
WRITES_IMPLICITLY = {"rdtsc": ("rax", "rdx"), "rdtscp": ("rax", "rcx", "rdx"),
                     "cpuid": ("rax", "rbx", "rcx", "rdx")}
# A printf conversion that takes one argument of the usual size; `%%` takes none.
CONVERSION = re.compile(r"%(?:%|[-+ #0]*\d*(?:\.\d*)?(?:hh|h|ll|l|z|j|t)?([diuxXcspfge]))")
NARROW_LOADS = {"movzbw": 1, "movzbl": 1, "movzbq": 1, "movsbw": 1, "movsbl": 1, "movsbq": 1,
                "movzwl": 2, "movzwq": 2, "movswl": 2, "movswq": 2, "movslq": 4}
SUFFIXES = {"b": 1, "w": 2, "l": 4, "q": 8}
PAIR_EXCHANGES = {"cmpxchg8b": 8, "cmpxchg16b": 16}  # the bytes named, not a suffix; into rdx:rax


def tainted(v) -> bool:
    if v in TAINT:
        return True
    return v is not None and v[0] == "X" and (tainted(v[1]) or tainted(v[2]))


def s64(v: int) -> int:
    v &= (1 << 64) - 1
    return v - (1 << 64) if v >> 63 else v


def narrow(v, w: int):
    """The low `w` bits of a value."""
    if w >= 128 or v is None:
        return v
    if v[0] == "X":
        v = v[1]
    if v is None or w >= 64:
        return v
    if v == RID:
        return IDX if w == 32 else T
    if v in (IDX, VAL):
        return v if w == 32 else T
    if v == T:
        return T
    if v[0] == "C":
        return ("C", v[1] & ((1 << w) - 1))
    if v[0] == "LOW":
        return ("C", v[2] & ((1 << w) - 1)) if w <= v[1] else None
    if v[0] == "F" and w == 32:
        return ("F", v[1], v[2], 32)
    return None


def lanes(v):
    """(low, high) 64-bit halves of a vector value."""
    if v is None:
        return None, None
    if v[0] == "X":
        return v[1], v[2]
    if v in TAINT:
        return T, T
    if v[0] == "C":
        return ("C", v[1] & ((1 << 64) - 1)), ("C", v[1] >> 64)
    return v, None


def pair(low, high):
    return None if low is None and high is None else ("X", low, high)


def piece(v, delta: int, size: int, total: int):
    """Bytes [delta, delta + size) of a `total`-byte value."""
    if delta == 0 and size == total:
        return v
    if v == RID:
        return IDX if (delta, size) == (0, 4) else VAL if (delta, size) == (4, 4) else T
    if v in (IDX, VAL):
        return v if (delta, size) == (0, 4) else T
    if v == T:
        return T
    if v is not None and v[0] == "C":
        return ("C", (v[1] >> (8 * delta)) & ((1 << (8 * size)) - 1))
    return None


def place(a):
    """(object, offset) an address names, or None where the walk cannot name it."""
    if a is None:
        return None
    if a[0] == "SP":
        return STACK, a[1]
    if a[0] == "P":
        return a[1], a[2]
    if a[0] in ("GA", "C"):
        return "global", a[1]
    if a[0] in ("F", "RET", "U"):
        return a, 0
    if a[0] == "TLS":
        return "tls", a[1]
    return None


def plus(v, d: int):
    if v is None:
        return None
    if v[0] == "SP":
        return ("SP", v[1] + d)
    if v[0] == "SPX":
        return v
    if v[0] == "P":
        return ("P", v[1], v[2] + d) if abs(v[2] + d) < 0x100000 else None
    if v[0] in ("C", "GA"):
        return (v[0], (v[1] + d) & ((1 << 64) - 1))
    if v[0] in ("F", "RET", "U"):
        return ("P", v, d)
    return None


def stack_address(v) -> bool:
    """Whether a value is, or holds, the address of a place on the stack."""
    if v is None:
        return False
    if v[0] == "X":
        return stack_address(v[1]) or stack_address(v[2])
    return v[0] in ("SP", "SPX")


def named_pointer(v) -> bool:
    return v is not None and v[0] in ("F", "P", "RET", "U")


class State:
    __slots__ = ("r", "m", "f", "sp", "ret", "entry", "handed", "unwaited", "lost", "filled")

    def __init__(self) -> None:
        # registers; (object, offset) -> (size, value); the compared (a, b); the stack pointer;
        # (return address, caller's entry) per walked call; the stack pointer at function entry;
        # the stack offsets a skipped callee was handed (None: any).
        self.r, self.m, self.f, self.sp, self.ret, self.entry = {}, {}, None, 0, (), 0
        self.handed = frozenset()
        # The queued commands that hold a stack address the caller has not waited for yet.
        self.unwaited = frozenset()
        # The RID has been stored where the walk cannot name the place.
        self.lost = False
        # The new blocks this path has put the RID into: a queued command is one.
        self.filled = frozenset()

    def copy(self) -> "State":
        n = State()
        n.r, n.m, n.f, n.sp, n.ret, n.entry = dict(self.r), dict(self.m), self.f, self.sp, self.ret, self.entry
        n.handed, n.unwaited, n.lost, n.filled = self.handed, self.unwaited, self.lost, self.filled
        return n

    def key(self, address: int):
        return (address, frozenset(self.r.items()), frozenset(self.m.items()), self.f, self.sp, self.ret,
                self.handed, self.unwaited, self.lost, self.filled)


def format_constant(st: State) -> int | None:
    value = st.r.get("rsi")
    return value[1] if value and value[0] == "C" else None


def access_width(m: str, p: list) -> int:
    """The bytes an instruction's memory operand covers; 64, the most, where that is not known."""
    registers = [x for x in p if x.startswith("%") and "(" not in x and ":" not in x]
    if any(x.startswith("%zmm") for x in registers):
        return 64
    if any(x.startswith("%ymm") for x in registers) or m.startswith("v") and m.endswith("y"):
        return 32
    if m.startswith("v"):
        m = m[1:]
    if m in NARROW_LOADS or m in PAIR_EXCHANGES:
        return NARROW_LOADS.get(m) or PAIR_EXCHANGES[m]
    if m in ("call", "jmp", "push", "pushq", "pop", "popq"):
        return 8
    if m.startswith("cvt"):
        if m.startswith("cvtsi2"):
            return SUFFIXES.get(m[-1], 8)
        return 4 if "ss2" in m else 8 if "sd2" in m or m == "cvtps2pd" else 16
    if any(x.startswith("%xmm") for x in registers):
        if m.startswith(("pmax", "pmin", "pabs")):  # packed, though some end in "sd" as scalars do
            return 16
        if m in ("movd", "insertps", "extractps") or m.endswith("ss") or m in ("pinsrd", "pextrd"):
            return 4
        if m in ("movq", "movlps", "movlpd", "movhps", "movhpd", "movddup") or m.endswith("sd"):
            return 8
        if m.startswith(("pinsr", "pextr")):
            return SUFFIXES.get(m[-1], 8)
        return 16
    # A shift's count register says nothing about what it shifts.
    general = [x for x in registers if register(x) and not (x == "%cl" and m.startswith(("sh", "sa", "ro")))]
    if general:
        return max(operand_width(x, "mov") for x in general) // 8
    return SUFFIXES.get(m[-1:], 64)


class Frame:
    """What a callee has made of its stack pointer: the registers, %rsp among them, and the 8-byte
    stack slots that hold it plus a constant, each as an offset from where it was at entry. The
    return address is at 0 and the incoming arguments start at 8.

    `step` says whether an instruction reads any of the bytes from `want` to `end`, or does
    something with a copy that is not followed, which counts as reading them."""

    IGNORED = ("vzeroupper", "vzeroall")

    def __init__(self, want: int, end: int, regs=(), slots=(), text=None, count=None) -> None:
        self.want, self.end = want, end
        self.text = text  # the constant in %rsi, a printf format's address where one is called
        self.count = count  # the constant in %rcx, how often a repeated string instruction runs
        self.regs = dict(regs) or {"rsp": 0}
        self.slots = dict(slots)

    def key(self) -> tuple:
        return tuple(sorted(self.regs.items())), tuple(sorted(self.slots.items())), self.text, self.count

    def copy(self) -> "Frame":
        return Frame(self.want, self.end, self.regs, self.slots, self.text, self.count)

    def place(self, operand: str):
        """(whether a memory operand goes through a copy, its offset): None for an operand that
        is no memory, the offset None where a copy is indexed, scaled or in a form not read."""
        operand = operand.lstrip("*")
        if operand.startswith(("$", "%")) and not operand.startswith(("%fs:", "%gs:", "%es:", "%ds:")):
            return None
        found = MEM.match(operand)
        if not found:
            return (True, None) if {register(x) for x in re.findall(r"%\w+", operand)} & set(self.regs) else (False, 0)
        segment, displacement, base, index, _scale = found.groups()
        base = register(base) if base else None
        index = register(index) if index else None
        if base not in self.regs and index not in self.regs:
            return False, 0
        if index or segment or self.regs[base] is None:
            return True, None
        return True, self.regs[base] + s64(int(displacement or "0", 16))

    def reads(self, at: int, width: int) -> bool:
        return at < self.end and self.want < at + width

    def overlapped(self, at: int, width: int) -> list[int]:
        return [k for k in self.slots if at < k + 8 and k < at + width]

    def written(self, at: int, width: int, value=None) -> bool:
        """A store. A saved copy it overwrites in part is no longer what it was: not followed."""
        for k in self.overlapped(at, width):
            if not (at <= k and k + 8 <= at + width):
                return True
            del self.slots[k]
        if value is not None:
            if width != 8:
                return True
            self.slots[at] = value
        return self.reads(at, width)

    def set(self, token: str, value) -> bool:
        """A register operand overwritten with a copy, or (None) with anything else."""
        r, width = register(token), operand_width(token, "mov")
        if value is None:
            if r == "rsp" or r in self.regs and width < 32:
                return True
            self.regs.pop(r, None)
            return False
        if width != 64 or r is None or r.startswith("xmm"):
            return True
        self.regs[r] = value
        return False

    def push(self, value) -> bool:
        self.regs["rsp"] -= 8
        for k in self.overlapped(self.regs["rsp"], 8):
            del self.slots[k]
        if value is not None:
            self.slots[self.regs["rsp"]] = value
        return False

    def string(self, m: str, p: list) -> bool:
        """A string instruction. Through a copy it covers the count in %rcx times its element,
        once where it is not repeated, which the listing does not say. Where it leaves %rsi and
        %rdi is then not followed: anything made of them counts as a read."""
        through = [r for r in ("rsi", "rdi") if r in self.regs
                   and any(x.startswith(("%ds:", "%es:")) and f"(%{r})" in x for x in p)]
        if "rax" in self.regs and m.startswith(("stos", "scas")):
            return True
        if not through:
            return False
        element = next((operand_width(x, "mov") // 8 for x in p if x.startswith("%") and ":" not in x),
                       SUFFIXES.get(m[-1]))
        if self.count is None or element is None:
            return True
        length = max(self.count, 1) * element
        for r in through:
            at = self.regs[r]
            if at is None or self.reads(at, length) or self.overlapped(at, length):
                return True
            self.regs[r] = None
        return False

    def pop(self, token: str) -> bool:
        at = self.regs["rsp"]
        value = self.slots.get(at)
        if self.reads(at, 8) or value is None and self.overlapped(at, 8):
            return True
        self.regs["rsp"] += 8
        if token.startswith("%"):
            return register(token) == "rsp" or self.set(token, value)
        where = self.place(token)
        return value is not None or where[0] and (where[1] is None or self.written(where[1], 8))

    @staticmethod
    def may_write(m: str, p: list) -> set:
        """Which of the registers that hold a constant an instruction may write, whole or in part:
        both where the instruction is not known."""
        both, name = {"rsi", "rcx"}, m[1:] if m.startswith("v") else m
        if name in WRITES_IMPLICITLY:
            return both & set(WRITES_IMPLICITLY[name])
        if name.startswith(("pcmpistr", "pcmpestr", "loop")):  # they write or count down %rcx
            return both
        if not (name.startswith(("call", "j", "leave", "mov", "cmpxchg", "xadd", "bt"))
                or m in ("cltq", "cwtl", "cbtw", "cqto", "cltd", "cwtd") or m in SCALAR_COMPARE
                or EXPLICIT.match(name) or ALU.match(name) or VECTOR.match(name) or name in LANE_MOVES):
            return both
        return both & (Walk.register_writes(m, p) | {register(x) for x in p[-1:] if x.startswith("%")})

    def step(self, m: str, p: list) -> bool:
        if m.startswith(NO_EFFECT) or m.startswith("prefetch") or m in self.IGNORED:
            return False
        constant = None
        if m in ("mov", "movl") and len(p) == 2 and p[0].startswith("$") and p[1].startswith("%") \
                and operand_width(p[1], "mov") >= 32:
            constant = int(p[0][1:], 16)
        if any(x.startswith(("%es:", "%ds:")) for x in p):  # a string instruction
            hit = self.string(m, p)
            self.text = self.count = None
            return hit
        written = self.may_write(m, p)
        if "rsi" in written:
            self.text = constant
        if "rcx" in written:
            self.count = constant
        if m == "enter":
            return True
        if m == "leave":
            if "rbp" not in self.regs:
                return True
            self.regs["rsp"] = self.regs["rbp"]
            return self.pop("%rbp")
        places = [(i, self.place(x)) for i, x in enumerate(p)]
        places = [(i, x) for i, x in places if x is not None]
        if any(through and at is None for _i, (through, at) in places):
            return True
        stack = next(((i, at) for i, (through, at) in places if through), None)
        copies = [i for i, x in enumerate(p) if x.startswith("%") and register(x) in self.regs]
        if m == "lea":
            return self.set(p[-1], stack[1] if stack else None)
        width = access_width(m, p)
        if m.startswith("push"):
            value = None
            if copies:
                value = self.regs[register(p[0])]
                if operand_width(p[0], "mov") != 64 or value is None:
                    return True
            elif stack:
                value = self.slots.get(stack[1])
                if self.reads(stack[1], 8) or value is None and self.overlapped(stack[1], 8):
                    return True
            return self.push(value)
        if m.startswith("pop") and not m.startswith("popcnt"):
            return self.pop(p[0])
        if m in ("mov", "movq", "movl", "movw", "movb", "movabs") and len(p) == 2:
            source, to = p
            value = None
            if 0 in copies:
                value = self.regs[register(source)]
                if operand_width(source, "mov") != 64 or value is None:
                    return True
            elif stack and stack[0] == 0:
                value = self.slots.get(stack[1]) if width == 8 else None
                if self.reads(stack[1], width) or value is None and self.overlapped(stack[1], width):
                    return True
            if to.startswith("%") and not to.startswith(("%fs:", "%gs:")):
                return self.set(to, value)
            if stack and stack[0] == 1:
                return self.written(stack[1], width, value)
            return value is not None  # a copy stored where it is not followed
        if m.startswith(("call", "j", "loop")):
            return bool(copies) or stack is not None and (self.reads(stack[1], 8) or bool(self.overlapped(stack[1], 8)))
        name = m[1:] if m.startswith("v") else m
        compare = m.startswith(("cmp", "test")) and not m.startswith("cmpxchg") or m in SCALAR_COMPARE
        known = compare or EXPLICIT.match(name) or ALU.match(name) or VECTOR.match(name) or name in LANE_MOVES \
            or name.startswith(("mov", "set", "cmov", "cmpxchg", "xadd", "xchg", "bts", "btr", "btc", "bt"))
        if not known:
            return stack is not None or len(self.regs) > 1
        implicit = m.startswith(("mul", "div", "idiv", "cmpxchg")) or m in ("cltq", "cwtl", "cbtw", "cqto",
                                                                          "cltd", "cwtd") \
            or m.startswith("imul") and len(p) == 1
        if implicit and ("rax" in self.regs or "rdx" in self.regs):
            return True
        if compare:
            # Comparing a pointer makes nothing of it.
            return stack is not None and self.reads(stack[1], width)
        if m.startswith(("xor", "sub")) and len(p) == 2 and p[0] == p[1] and p[0].startswith("%"):
            return self.set(p[1], None)
        if m in ("add", "sub", "addq", "subq") and len(p) == 2 and p[0].startswith("$") and copies == [1] \
                and self.regs[register(p[1])] is not None:
            by = s64(int(p[0][1:], 16))
            return self.set(p[1], self.regs[register(p[1])] + (by if m.startswith("add") else -by))
        # A move, or a result made of the other operands alone: what the last one held is gone.
        replaced = name.startswith(("mov", "set", "cvt", "pmovmskb", "pextr")) or name.startswith("imul") and len(p) == 3
        last = len(p) - 1
        if any(i != last or not replaced for i in copies):
            return True
        if stack:
            i, at = stack
            if m.startswith("bt") and p[0].startswith("%"):
                return True  # a register names a bit anywhere past the operand
            if i == last and replaced:
                return self.written(at, width)
            if self.reads(at, width) or self.overlapped(at, width):
                return True
        for r in Walk.register_writes(m, p):
            self.regs.pop(r, None)
        if p and p[-1].startswith("%") and register(p[-1]) and not m.startswith(("bt ", "push")):
            return self.set(p[-1], None)
        return False

    def handed(self, count: int = len(ARGS)) -> bool:
        """Whether a call is given an address in the argument area or above it: in one of its
        first `count` argument registers, or in a slot at or above the stack pointer."""
        given = [self.regs.get(r, -1) for r in ARGS[:count]]
        return any(at is None or at >= 0 for at in given) \
            or any(k >= self.regs["rsp"] and v >= 0 for k, v in self.slots.items())

    def returned(self, written) -> None:
        """After a call: what the callee writes, and its own frame, are gone."""
        for r in list(self.regs):
            if r in written and r != "rsp":
                del self.regs[r]
        for k in list(self.slots):
            if k < self.regs["rsp"]:
                del self.slots[k]
        self.text = self.count = None


class Walk:
    def __init__(self, binary, vtables=None, assume=None, limit: int = 60000, blind: bool = False,
                 keeps: bool = False, lost: bool = False) -> None:
        """`vtables`: object expression -> vtable (list of functions). `assume`: (object, offset) ->
        (size, value) already in memory. `blind` leaves every comparison of the index undecided:
        the control that shows the walk sees the RID used as an address. `keeps`: a store of the
        RID to a place without a name is listed, not a problem. `lost`: the walk starts after one."""
        self.b = binary
        self.vt = vtables or {}
        self.assume = assume or {}
        self.limit, self.blind = limit, blind
        self.keeps, self.lost = keeps, lost
        self.guards, self.virtuals, self.problems = set(), set(), set()
        # (instruction, object, offset, size) of each write of the RID outside the walk's frame.
        self.writes = set()
        # The blocks given the RID by a path that also stored it at a place without a name.
        self.lost_blocks: set = set()
        # Set by walk_call: the objects it walked as queued commands.
        self.commands: set = set()
        self.returns, self.entered, self.states = set(), set(), 0
        # takes() and clobbers() of the binary's functions, the same for every walk of it.
        self.tk, self.cl, self.wr = binary.__dict__.setdefault("_taken", ({}, {}, {}))
        # Comparisons of the index with a field that is no owner's limit: taken both ways.
        self.untied = set()
        # What was stored into each unnamed new object, to find a queued command.
        self.consts: dict = {}
        self.fields: dict = {}  # block -> {(offset, size, value)}: every store into it, by its width
        self.divides: set = set()
        self.read_places: set = set()
        self.code, self.nr, self.rs = {}, {}, {}
        self.plt = [(s["addr"], s["addr"] + s["size"])
                    for s in binary.image.sections if s["name"].startswith(".plt")]

    def problem(self, pc: int, what: str, detail: str = "") -> None:
        self.problems.add((pc, what, detail))

    def in_plt(self, address: int) -> bool:
        return any(lo <= address < hi for lo, hi in self.plt)

    def at(self, address: int):
        """(mnemonic, operands, next address) at an address; None where there is no function."""
        if address not in self.code and address >= self.b.starts[0]:
            function = self.b.function_of(address)
            body = self.b.body(function)
            end = self.b.function_end(function)
            for i, (x, m, o) in enumerate(body):
                self.code[x] = (m, o, body[i + 1][0] if i + 1 < len(body) else end)
        return self.code.get(address)

    # -- memory --------------------------------------------------------------------------

    @staticmethod
    def overlapping(st: State, obj, offset: int, size: int) -> list:
        return [(o, s, v) for (b, o), (s, v) in st.m.items() if b == obj and o < offset + size and offset < o + s]

    def write(self, st: State, obj, offset: int, size: int, v) -> None:
        for o, s, old in self.overlapping(st, obj, offset, size):
            del st.m[obj, o]
            # What the new value does not cover keeps its share of the RID.
            if tainted(old):
                for lo, hi in ((o, offset), (offset + size, o + s)):
                    if hi > lo:
                        st.m[obj, lo] = (hi - lo, piece(old, lo - o, hi - lo, s))
        if size == 16:
            low, high = lanes(v)
            st.m[obj, offset] = (8, low)
            st.m[obj, offset + 8] = (8, high)
        else:
            st.m[obj, offset] = (size, narrow(v, 64))
        if isinstance(obj, tuple) and obj[0] == "U" and tainted(v):
            st.filled |= {obj}
            if st.lost:
                self.lost_blocks.add(obj)
        if isinstance(obj, tuple) and obj[0] == "U":
            # An unknown value counts too: what was there before it is not what the command reads.
            stores = ((0, 8, lanes(v)[0]), (8, 8, lanes(v)[1])) if size == 16 else ((0, size, v),)
            for delta, width, each in stores:
                self.consts.setdefault(obj, {}).setdefault(offset + delta, set()).add(each)
                self.fields.setdefault(obj, set()).add((offset + delta, width, each))

    def kept_slot(self, st: State, pc: int, offset: int, v) -> None:
        """A value goes into the stack slot at `offset`."""
        if st.handed and (tainted(v) or self.points_at_rid(st, v)) \
                and any(at is None or at <= offset < at + NEAR for at in st.handed):
            self.problem(pc, "the RID is put where a skipped callee was handed the address")

    @staticmethod
    def hand_out(st: State, pointers: list) -> None:
        """A skipped callee is handed these stack addresses, and whatever stack addresses lie behind them."""
        out, work = set(), list(pointers)
        while work:
            v = work.pop()
            at = v[1] if v[0] == "SP" else None
            if at not in out:
                out.add(at)
                work += [x for (b, o), (_s, x) in st.m.items() if b == STACK and x and x[0] in ("SP", "SPX")
                         and (at is None or at <= o < at + NEAR)]
        st.handed |= out

    def read(self, st: State, obj, offset: int, size: int):
        exact = st.m.get((obj, offset))
        if exact and exact[0] == size:
            return exact[1]
        found = self.overlapping(st, obj, offset, size)
        if not found:
            return MISSING
        cover = [(o, s, v) for o, s, v in found if o <= offset and offset + size <= o + s]
        if cover:
            o, s, v = cover[0]
            return piece(v, offset - o, size, s)
        if size == 16:
            halves = [self.read(st, obj, offset + d, 8) for d in (0, 8)]
            return pair(*(None if h == MISSING else h for h in halves))
        return T if any(tainted(v) for _o, _s, v in found) else None

    def reaches(self, st: State, obj, offset: int, length: int | None = None, seen=None) -> bool:
        """Whether the RID lies in the object from `offset` on, within `length` bytes, or behind a
        pointer stored there."""
        seen = set() if seen is None else seen
        seen.add((obj, offset, length))
        return any(b == obj and o + s > offset and (length is None or o < offset + length)
                   and (tainted(v) or self.points_at_rid(st, v, seen))
                   for (b, o), (s, v) in st.m.items())

    def points_at_rid(self, st: State, v, seen=None) -> bool:
        """Whether the RID can be reached from `v` taken as an address."""
        if v is None:
            return False
        if v[0] == "X":
            return self.points_at_rid(st, v[1], seen) or self.points_at_rid(st, v[2], seen)
        if v[0] == "SPX":
            obj, offset, length = STACK, -(1 << 30), None
        elif place(v):
            (obj, offset), length = place(v), NEAR
        else:
            return False
        if seen is not None and (obj, offset, length) in seen:
            return False
        return self.reaches(st, obj, offset, length, seen)

    def forget_constants(self, st: State, obj=None, offset: int | None = None, frame: bool = True) -> None:
        """Memory that may have been written: its constants decide no branch any more. With no
        `obj`, the write is to a place without a name, and the type word of a Variant that holds
        the RID stays where it lies outside the stack, as it does across a call. Without `frame`
        the write is not an indexed one into the stack, and reaches the walk's frame only from an
        address a skipped callee was handed."""
        for (b, o), (s, v) in list(st.m.items()):
            if not frame and b == STACK and o < 0 and all(at is not None and o + s <= at for at in st.handed):
                continue
            if obj is None and b != STACK and v == VARIANT_RID and tainted(st.m.get((b, o + 8), (0, None))[1]):
                continue
            if (obj is None or b == obj) and (offset is None or o + s > offset) \
                    and v is not None and v[0] in ("C", "LOW", "X") and not tainted(v) and not stack_address(v):
                st.m[b, o] = (s, None)

    # -- operands ------------------------------------------------------------------------

    def return_field(self, st: State, obj, offset: int) -> bool:
        """Whether this may be the return field of a command the caller waits for: in a new block
        whose sync flag this path has set."""
        return isinstance(obj, tuple) and obj[0] == "U" and offset == RETURN_FIELD \
            and st.m.get((obj, 8)) == (1, ("C", 1))

    def command(self, obj) -> bool:
        """Whether a block has a command's vtable, server and method, and no other."""
        fields = self.consts.get(obj, {})
        table, method = fields.get(0, set()), fields.get(0x18, set())
        return len(table) == 1 and len(method) == 1 and bool(fields.get(0x10)) \
            and all(v and v[0] == "C" and is_vtable(self.b, v[1]) for v in table) \
            and all(v and v[0] == "C" and (v[1] % 8 == 1 or v[1] in self.b.start_set) for v in method)

    def wait(self, st: State, pc: int, waiting: bool) -> None:
        """A call that is, or is not, the condition wait."""
        if not waiting or not st.unwaited:
            return
        if not all(self.command(obj) for obj in st.unwaited):
            self.problem(pc, "a stack address is stored outside the frame or where the walk cannot name it",
                         "not in a command")
        st.unwaited = frozenset()

    def waits(self, f: int) -> bool:
        """Whether f is a plain wrapper of the condition wait: straight to it, with no branch."""
        for _ in range(16):
            ins = self.at(f)
            if ins is None:
                return False
            m, o, f = ins
            if m.startswith(("call", "jmp")):
                name = PLT.search(o)
                return bool(name) and name[1] == WAIT
            if m.startswith(("j", "ret", "loop", "ud2", "hlt")):
                return False
        return False

    def reg(self, st: State, token: str):
        name = register(token)
        if name is None:
            return None
        v = ("SP", st.sp) if name == "rsp" else st.r.get(name)
        if name.startswith("xmm"):
            return v
        if token in ("%ah", "%bh", "%ch", "%dh"):
            return T if tainted(v) else ("C", (v[1] >> 8) & 0xFF) if v and v[0] == "C" else None
        return narrow(v, operand_width(token, "mov"))

    def put_register(self, st: State, pc: int, token: str, v) -> None:
        name = register(token)
        if name is None:
            self.problem(pc, "a register the walk does not model", token)
            return
        if name.startswith("xmm"):
            width = 128
        else:
            width = operand_width(token, "mov")
        if name == "rsp":
            if v and v[0] == "SP":
                st.sp = v[1]
            else:
                self.problem(pc, "lost the stack pointer")
            return
        if width == 32:
            v = narrow(v, 32)
        elif width < 32:
            old = st.r.get(name)
            if tainted(old) or tainted(v):
                v = T
            elif v and v[0] == "C" and token not in ("%ah", "%bh", "%ch", "%dh"):
                mask = (1 << width) - 1
                if old and old[0] == "C":
                    v = ("C", (old[1] & ~mask) | (v[1] & mask))
                else:
                    v = ("LOW", width, v[1] & mask)
            else:
                v = None
        if v is None:
            st.r.pop(name, None)
        else:
            st.r[name] = v

    def address(self, st: State, operand: str):
        """What a memory operand's address is: BAD when made from the RID, None when unknown,
        ("IX", base) when indexed by an unknown value."""
        if "(%rip)" in operand:
            return ("GA", int(operand.split("(")[0], 16))
        m = MEM.match(operand)
        if not m:
            return BAD
        segment, displacement, base, index, scale = m.groups()
        d = s64(int(displacement or "0", 16))
        vb = self.reg(st, base) if base else None
        vi = self.reg(st, index) if index else None
        if tainted(vb) or tainted(vi):
            return BAD
        if segment:
            if index or base and not (vb and vb[0] == "C"):
                return None
            return ("TLS", d + (s64(vb[1]) if base else 0))
        if index:
            if vi and vi[0] == "C":
                offset = d + s64(vi[1]) * int(scale or 1)
                return plus(vb, offset) if base else ("GA", offset)
            if base and vb and vb[0] == "C" and scale in (None, "1"):
                return plus(vi, d + s64(vb[1]))
            if stack_address(vb) or stack_address(vi):
                return ("SPX",)
            return ("IX", plus(vb, d) if base else ("GA", d))
        if not base:
            return ("GA", d)
        return plus(vb, d)

    def load(self, st: State, pc: int, operand: str, w: int):
        a = self.address(st, operand)
        if a == BAD:
            self.problem(pc, "address made from the RID", operand)
            return None
        if a is not None and a[0] in ("IX", "SPX"):
            base = place(a[1]) if a[0] == "IX" else (STACK, 0)
            if base and self.reaches(st, base[0], -(1 << 30)):
                self.problem(pc, "indexed read of memory that holds the RID", operand)
            if base and base[0] == STACK and w >= 64 \
                    and any(b == STACK and stack_address(x) for (b, _o), (_s, x) in st.m.items()):
                return ("SPX",) if w == 64 else pair(("SPX",), ("SPX",))
            return T if st.lost and a[0] == "IX" else None
        k = place(a)
        if k is None:
            return T if st.lost else None
        self.read_places.add(k)
        v = self.read(st, k[0], k[1], w // 8)
        if v != MISSING:
            return narrow(v, w)
        if k[0] == "global" and self.b.image.section_of(k[1]) in (".rodata", ".data.rel.ro", ".data.rel.ro.local"):
            at = self.b.image.vaddr_to_offset(k[1])
            return ("C", int.from_bytes(self.b.image.data[at:at + w // 8], "little"))
        if k[0] == STACK or w > 64:
            return None
        depth, v = 0, k[0]
        while isinstance(v, tuple) and v[0] in ("F", "P"):
            depth, v = depth + 1, v[1]
        return ("F", k[0], k[1], w) if depth < 6 else None  # a chain of loads: a list walk

    def store(self, st: State, pc: int, operand: str, v, w: int) -> None:
        a = self.address(st, operand)
        if a == BAD:
            self.problem(pc, "address made from the RID", operand)
            return
        k = place(a)
        # The walk's own frame lies below the stack pointer it started with.
        outside = k is None or k[0] != STACK or k[1] >= 0
        if stack_address(v) and outside:
            if k and v[0] == "SP" and w == 64 and self.return_field(st, *k):
                st.unwaited |= {k[0]}
            else:
                self.problem(pc, "a stack address is stored outside the frame or where the walk cannot name it",
                             operand)
        if k is None:
            if tainted(v):
                if self.keeps and a != ("SPX",):
                    st.lost = True
                    self.lost_blocks |= st.filled
                    self.writes.add((pc, ("unnamed", operand), 0, w // 8))
                else:
                    self.problem(pc, "the RID is stored where the walk cannot name it", operand)
            self.forget_constants(st, frame=a == ("SPX",))
            return
        if tainted(v) and outside:
            self.writes.add((pc, k[0], k[1], w // 8))
        if k[0] == STACK:
            self.kept_slot(st, pc, k[1], v)
        self.write(st, k[0], k[1], w // 8, v)

    # -- branches ------------------------------------------------------------------------

    def compare(self, st: State, pc: int, cc: str):
        """(decision, field) of condition `cc` on the flags; `field` is set when the decision
        takes it for an owner's max_alloc, which the caller still has to show."""
        if not st.f:
            return None, None
        a, b = st.f  # the flags of a - b
        if tainted(a) or tainted(b):
            if tainted(a) and tainted(b):
                return None, None
            mine, other, flip = (a, b, False) if tainted(a) else (b, a, True)
            field = bool(other) and other[0] == "F" and other[3] == 32
            if mine == IDX and (field or other and other[0] == "C" and other[1] < 1 << 31):
                if self.blind:
                    return None, None
                big = {"e": False, "ne": True, "b": False, "ae": True, "a": True, "be": False}
                small = {"e": False, "ne": True, "b": True, "ae": False, "a": False, "be": True}
                return (small if flip else big).get(cc), other if field else None
            if cc in ("e", "ne"):
                return (cc == "ne" if mine == RID and other == ("C", 0) else None), None
            if not self.blind:
                self.problem(pc, "undecided order comparison of the RID", str(st.f))
            return None, None
        if a and b and a[0] == b[0] == "C":
            x, y = a[1], b[1]
            return {"e": x == y, "ne": x != y, "b": x < y, "ae": x >= y, "a": x > y, "be": x <= y}.get(cc), None
        return None, None

    def owner_lookup(self, start: int, st: State, field) -> bool:
        """Whether the code from `start` does an RID_Alloc lookup of the index in the owner whose
        max_alloc `field` is: a division of the index by elements_in_chunk, 4 bytes before it,
        and a read of the chunks pointer, 20 bytes before it."""
        _kind, obj, limit, _width = field
        per_chunk = ("F", obj, limit - 4, 32)
        chunks = (obj, limit - 20)
        probe = Walk(self.b, self.vt)
        probe.code = self.code
        held = ("F", obj, limit - 20, 64)
        had = held in st.r.values() or any(v == held for _s, v in st.m.values())
        work, seen, steps = [(start, st.copy())], set(), 0
        while work and steps < 400:
            pc, s = work.pop()
            while pc not in seen and steps < 400:
                seen.add(pc)
                steps += 1
                ins = probe.at(pc)
                if ins is None:
                    break
                m, o, nxt = ins
                if m.startswith(("ret", "call", "ud2", "hlt")):
                    break
                if m == "jmp":
                    target = TARGET.match(o)
                    if not target:
                        break
                    pc = int(target[1], 16)
                    continue
                if m.startswith("j"):
                    target = int(TARGET.match(o)[1], 16)
                    d, again = probe.compare(s, pc, JCC[m]) if m in JCC else (None, None)
                    if d is not None:
                        # The same limit again (a thread-safe lookup reads it twice): stay in range.
                        pc = (nxt if d else target) if again == field else (target if d else nxt)
                        continue
                    work.append((target, s.copy()))
                    pc = nxt
                    continue
                probe.data(pc, m, split_operands(o), s)
                if (IDX, per_chunk) in probe.divides and (had or chunks in probe.read_places):
                    return True
                pc = nxt
        return False

    # -- instructions --------------------------------------------------------------------

    def data(self, pc: int, m: str, p: list, st: State) -> None:
        """One instruction that does not move the program counter."""

        def isreg(x):
            return x.startswith("%") and ":" not in x

        def width(x, other=None):
            if isreg(x):
                return 128 if x.startswith("%xmm") else operand_width(x, "mov")
            if other and isreg(other):
                return 128 if other.startswith("%xmm") else operand_width(other, "mov")
            return {"b": 8, "w": 16, "l": 32, "q": 64}.get(m[-1], 64)

        def value(x, w):
            if x.startswith("$"):
                return ("C", int(x[1:], 16) & ((1 << min(w, 64)) - 1))
            if isreg(x):
                return self.reg(st, x)
            return self.load(st, pc, x, w)

        def put(x, v, w):
            if isreg(x):
                self.put_register(st, pc, x, v)
            else:
                self.store(st, pc, x, v, w)

        def unmodelled():
            self.problem(pc, "instruction the walk does not model", f"{m} {','.join(p)}".strip())

        if m.startswith(NO_EFFECT):
            return
        if m.startswith("prefetch"):  # it reads nothing back, but its address is one
            if self.address(st, p[0]) == BAD:
                self.problem(pc, "address made from the RID", p[0])
            return
        if m == "leave":
            v = st.r.get("rbp")
            if not (v and v[0] == "SP"):
                unmodelled()
                return
            st.sp = v[1]
            saved = self.read(st, STACK, st.sp, 8)
            self.put_register(st, pc, "%rbp", None if saved == MISSING else saved)
            st.sp += 8
            return
        if m.startswith("push"):
            v = value(p[0], 64)
            st.sp -= 8
            self.kept_slot(st, pc, st.sp, v)
            self.write(st, STACK, st.sp, 8, v)
            return
        if m.startswith("pop") and not m.startswith("popcnt"):
            v = self.read(st, STACK, st.sp, 8)
            st.sp += 8
            put(p[0], None if v == MISSING else v, 64)
            return
        if m in ("cltq", "cwtl", "cbtw"):
            v = st.r.get("rax")
            if tainted(v):
                st.r["rax"] = T
            elif v and v[0] == "C" and m == "cltq":
                low = v[1] & 0xFFFFFFFF
                st.r["rax"] = ("C", s64(low - (1 << 32) if low >> 31 else low) & ((1 << 64) - 1))
            else:
                st.r.pop("rax", None)
            return
        if m in ("cqto", "cltd", "cwtd"):
            if tainted(st.r.get("rax")):
                st.r["rdx"] = T
            else:
                st.r.pop("rdx", None)
            return
        if m in WRITES_IMPLICITLY:
            for r in WRITES_IMPLICITLY[m]:
                st.r.pop(r, None)
            return
        if m in ("stc", "clc", "cmc"):
            st.f = None
            return
        if m.startswith("f"):  # x87: the RID never becomes a float
            for x in p:
                if not isreg(x):
                    if m.startswith(("fst", "fist")):
                        self.store(st, pc, x, None, 64)
                    elif tainted(self.load(st, pc, x, 64)):
                        unmodelled()
            return
        if p and ("%es:" in p[-1] or "%es:" in p[0] or "%ds:" in p[0]):
            self.string_instruction(pc, m, st)
            return
        if not p:
            unmodelled()
            return
        if m in LANE_MOVES:
            self.lane_move(pc, m, p, st, value, put)
            return
        if m in WIDE_MOVES:
            put(p[-1], value(p[0], 128), 128)
            return
        if m == "pinsrq" and len(p) == 3 and p[0] in ("$0x0", "$0x1"):
            half = list(lanes(value(p[2], 128)))
            half[int(p[0][-1])] = value(p[1], 64)
            put(p[2], pair(*half), 128)
            return
        if m == "ptest":
            if any(tainted(value(x, 128)) for x in p):
                unmodelled()
            st.f = None
            return
        vector = any(x.startswith("%xmm") for x in p)
        w = width(p[-1], p[0] if len(p) > 1 else None)
        if m.startswith(("cmp", "test", "ucomi", "comi", "bt")) and not m.startswith(("cmpxchg", "btr", "bts", "btc")) \
                and not (vector and VECTOR.match(m) and m.startswith("cmp")):
            if isreg(p[-1]):
                w = width(p[-1], p[0])
            elif isreg(p[0]):
                w = width(p[0], p[-1])
            w = SCALAR_COMPARE.get(m, w)
            a, b = value(p[-1], w), value(p[0], w)
            if b and b[0] == "C" and w < 64:
                b = ("C", b[1] & ((1 << w) - 1))
            if m.startswith("test"):
                if p[0] == p[-1]:
                    st.f = (a, ("C", 0)) if a else None
                elif tainted(a) or tainted(b):
                    self.problem(pc, "bit test of the RID", f"{m} {','.join(p)}")
                    st.f = None
                elif a and b and a[0] == b[0] == "C":
                    st.f = (("C", a[1] & b[1]), ("C", 0))
                else:
                    st.f = None
            elif m.startswith("cmp"):
                st.f = (a, b) if (a or b) else None
            else:
                if tainted(a) or tainted(b):
                    unmodelled()
                st.f = None
            return
        if m.startswith("set"):
            d, field = self.compare(st, pc, m[3:])
            if field is not None:
                d = None  # no branch to show that the field is an owner's limit
            if d is None and st.f and (tainted(st.f[0]) or tainted(st.f[1])) and m[3:] not in ("e", "ne"):
                unmodelled()
            put(p[0], ("C", int(d)) if d is not None else None, 8)
            return
        if m.startswith("cmov"):
            d, field = self.compare(st, pc, m[4:])
            if field is not None:
                d = None
            a, b = value(p[0], w), value(p[1], w)
            if d is None:
                v = a if a == b else T if tainted(a) or tainted(b) else \
                    ("SPX",) if stack_address(a) or stack_address(b) else None
            else:
                v = a if d else b
            put(p[1], v, w)
            return
        if m == "lea":
            a = self.address(st, p[0])
            if a == BAD:
                v = T
            elif a is not None and a[0] == "IX":
                # A new name for a place inside a known object; nothing else can be named.
                v = ("SPX",) if a[1] and a[1][0] in ("SP", "SPX") else ("U", pc) if named_pointer(a[1]) else None
            else:
                v = a
            put(p[1], narrow(v, w), w)
            return
        if m in ("mov", "movb", "movw", "movl", "movabs", "movnti"):
            if not isreg(p[-1]) and isreg(p[0]):
                w = width(p[0])
            put(p[-1], value(p[0], w), w)
            return
        if re.match(r"mov[sz]([bwl][wlq]|x\w*)\Z", m):
            sw = {"b": 8, "w": 16, "l": 32}.get(m[4], 32)
            v = value(p[0], sw)
            if tainted(v):
                v = T
            elif not (v and v[0] == "C"):
                v = None
            elif m[3] == "s" and v[1] >> (sw - 1):
                v = ("C", (v[1] - (1 << sw)) & ((1 << width(p[-1])) - 1))
            put(p[-1], v, width(p[-1]))
            return
        if m.startswith("xchg"):
            a, b = value(p[0], w), value(p[1], w)
            put(p[0], b, w)
            put(p[1], a, w)
            return
        if m.startswith(("cmpxchg", "xadd", "bts", "btr", "btc")):
            w = 8 * PAIR_EXCHANGES.get(m, 0) or w
            operands = [value(x, w) for x in p] + ([st.r.get("rax")] if m.startswith("cmpxchg") else [])
            if m in PAIR_EXCHANGES:
                operands += [st.r.pop("rdx", None), st.r.get("rbx"), st.r.get("rcx")]
            if any(tainted(v) or stack_address(v) for v in operands):
                unmodelled()
            put(p[-1], None, w)
            if m.startswith("cmpxchg"):
                st.r.pop("rax", None)
            if m.startswith("xadd"):
                put(p[0], None, w)
            st.f = None
            return
        if ZEROING.fullmatch(m) and len(p) == 2 and p[0] == p[1] and isreg(p[0]):
            put(p[1], ("C", 0), w)
            if not vector:
                st.f = (("C", 0), ("C", 0))
            return
        if m.startswith(("div", "idiv", "mul")) and not vector or m.startswith("imul") and len(p) == 1:
            operand = value(p[0], w)
            values = [operand, st.r.get("rax"), st.r.get("rdx")]
            self.divides.add((narrow(values[1], w), operand))
            for r in ("rax", "rdx"):
                if any(tainted(x) for x in values):
                    st.r[r] = T
                elif any(stack_address(x) for x in values):
                    st.r[r] = ("SPX",)
                else:
                    st.r.pop(r, None)
            st.f = None
            return
        if not (ALU.match(m) or VECTOR.match(m)):
            unmodelled()
            return
        if m.startswith(("adc", "sbb")) and st.f and (tainted(st.f[0]) or tainted(st.f[1])):
            unmodelled()  # a comparison of the RID carried into data
            return
        values = [value(x, w) for x in p]
        destination = p[-1]
        if m.startswith("shr") and values[-1] == RID and p[0] == "$0x20":
            put(destination, VAL, w)
            st.f = None
            return
        if any(tainted(v) for v in values):
            put(destination, T, w)
            if not VECTOR.match(m):
                st.f = (T, None)
            return
        result, flags = None, None
        if len(p) == 2 and isreg(destination) and not vector:
            left, right = values[1], values[0]
            if m.startswith(("add", "sub")):
                if right and right[0] == "C":
                    result = plus(left, s64(right[1]) if m.startswith("add") else -s64(right[1]))
                elif m.startswith("add") and left and left[0] == "C":
                    result = plus(right, s64(left[1]))
                if result is None and w == 64 and m.startswith("add") and (named_pointer(left) or named_pointer(right)):
                    result = ("U", pc)  # a new name for a place past a known pointer
                if w != 64:
                    result = None
            elif m.startswith(("and", "or")) and all(v and v[0] == "C" for v in values):
                number = right[1] & left[1] if m.startswith("and") else right[1] | left[1]
                result, flags = ("C", number), (("C", number), ("C", 0))
        if result is None and any(stack_address(v) for v in values):
            result = ("SPX",)  # still an address on the stack, at an unknown place
        put(destination, result, w)
        # A vector instruction leaves the flags as the last comparison set them.
        if not VECTOR.match(m):
            st.f = flags

    def lane_move(self, pc: int, m: str, p: list, st: State, value, put) -> None:
        """Moves of 64 or 32 bits of a vector register, and the two that join halves."""
        source, destination = p[0], p[-1]
        from_vector, to_vector = source.startswith("%xmm"), destination.startswith("%xmm")
        w = LANE_MOVES[m]
        if not from_vector and not to_vector:
            if m not in ("movq", "movd"):
                self.problem(pc, "instruction the walk does not model", f"{m} {','.join(p)}")
                return
            put(destination, value(source, w), w)
            return
        old = lanes(st.r.get(register(destination))) if to_vector else (None, None)
        if m in ("punpcklqdq", "punpckhqdq"):
            half = 0 if m == "punpcklqdq" else 1
            v = pair(old[half], lanes(value(source, 128))[half])
        elif m == "movhlps":
            v = pair(lanes(value(source, 128))[1], old[1])
        elif m == "movlhps":
            v = pair(old[0], lanes(value(source, 128))[0])
        elif m in ("movhps", "movhpd"):
            if not to_vector:
                put(destination, lanes(st.r.get(register(source)))[1], 64)
                return
            v = pair(old[0], value(source, 64))
        elif not to_vector:
            put(destination, narrow(value(source, 128), w), w)
            return
        else:
            low = narrow(value(source, 128 if from_vector else w), w)
            if m == "movddup":
                v = pair(low, low)
            elif m in ("movlps", "movlpd"):
                v = pair(low, old[1])
            elif from_vector and m == "movsd":
                v = pair(low, old[1])
            elif from_vector and m == "movss":
                v = pair(T if tainted(low) or tainted(old[0]) else None, old[1])
            else:
                v = pair(low, ("C", 0))
        put(destination, v, 128)

    def string_instruction(self, pc: int, m: str, st: State) -> None:
        """movs, cmps, scas, stos, lods. The listing drops a rep prefix, so every one is taken to
        repeat an unknown number of times."""
        reads = ["rsi"] if m.startswith(("movs", "lods", "cmps")) else []
        reads += ["rdi"] if m.startswith(("cmps", "scas")) else []
        used = ["rdi", "rsi", "rcx"] + (["rax"] if m.startswith(("stos", "scas")) else [])
        if any(tainted(st.r.get(r)) for r in used):
            self.problem(pc, "string instruction on the RID", m)
            return
        if m.startswith("stos") and stack_address(st.r.get("rax")):
            self.problem(pc, "a string instruction copies a stack address", m)
            return
        for r in reads:
            v = st.r.get(r)
            k = place(v)
            if v and v[0] == "SPX":
                k = (STACK, -(1 << 30))
            if k and m.startswith("movs") and any(
                    b == k[0] and o + s > k[1] and stack_address(x) for (b, o), (s, x) in st.m.items()):
                self.problem(pc, "a string instruction copies a stack address", m)
                return
            if k:
                hit = self.reaches(st, k[0], k[1])
            else:  # an unnamed source may be any place outside the stack
                hit = st.lost or any(b != STACK and tainted(x) for (b, _o), (_s, x) in st.m.items())
            if hit:
                self.problem(pc, "string instruction reads memory that holds the RID", m)
                return
        if m.startswith(("movs", "stos")):
            self.forget_constants(st, *(place(st.r.get("rdi")) or (None, None)))
        if m.startswith(("cmps", "scas")):
            st.f = None
        for r in ("rdi", "rsi", "rcx") + (("rax",) if m.startswith("lods") else ()):
            st.r.pop(r, None)

    # -- calls ---------------------------------------------------------------------------

    @staticmethod
    def argument_area(st: State, tail: bool) -> tuple[int, int | None]:
        """Where a call's stack arguments can lie, from and below. They are in the caller's own frame,
        under its return address. A tail call has them where its caller's own arguments came in:
        above the return address, in the frame one further out, unbounded past the walk's start."""
        if not tail:
            return st.sp, st.entry
        return st.sp + 8, st.ret[-1][1] if st.ret else None

    def tainted_args(self, st: State, base: int, top: int | None) -> tuple[list[str], list[tuple[int, int]]]:
        """(the argument registers that are or lead to the RID, the (offset, size) of each stack slot
        that does, from `base`, where the callee's stack arguments start, to `top`)."""
        out, onstack = [], []
        for r in ARGS:
            v = st.r.get(r)
            if tainted(v):
                out.append(r)
            elif self.points_at_rid(st, v):
                out.append("*" + r)
        # A spilled RID in the frame looks like a stack argument, so the callee is asked whether it
        # reads that far above its own frame.
        for (obj, o), (size, x) in st.m.items():
            if obj == STACK and o + size > base and (top is None or o < top) \
                    and (tainted(x) or self.points_at_rid(st, x)):
                onstack.append((o - base, size))
        return out, sorted(onstack)

    def reads_stack(self, f: int, offset: int, size: int = 8) -> bool:
        """Whether f reads any of the `size` bytes at `offset` in its incoming stack arguments. The
        stack pointer and every exact copy of it are followed along every path (`Frame`), and an
        access through one is judged by its own offset and width. A copy that is not followed
        counts as a read, and so does one of an address at or above the return address handed to a
        call, and a tail call to a library function whose arguments are not known (`signature`)."""
        if (f, offset, size) in self.rs:
            return self.rs[f, offset, size]
        self.rs[f, offset, size] = True
        seen, work, hit = set(), [(f, Frame(8 + offset, 8 + offset + size))], False
        while work and not hit:
            pc, frame = work.pop()
            while (pc, frame.key()) not in seen:
                seen.add((pc, frame.key()))
                ins = self.at(pc)
                if ins is None or len(seen) > 20000:
                    hit = True
                    break
                m, o, nxt = ins
                p = split_operands(o)
                if m.startswith("ret"):
                    hit = frame.regs.get("rax", -1) >= 0 or frame.regs.get("rdx", -1) >= 0
                    break
                if m in ("ud2", "hlt"):
                    break
                t = TARGET.match(o) if m.startswith(("j", "loop", "call")) else None
                t = int(t[1], 16) if t else None
                if frame.step(m, p):
                    hit = True
                    break
                if m == "jmp":
                    if t is None:
                        cases = self.cases(pc, o)
                        if cases:
                            work += [(c, frame.copy()) for c in cases]
                        else:
                            hit = True  # a tail call: the callee may read it
                        break
                    if self.in_plt(t):
                        name = PLT.search(o)
                        takes = self.signature(name[1], frame.text) if name else None
                        # A tail call's stack arguments are where this function's came in.
                        hit = takes is None or frame.handed(takes[0]) \
                            or frame.reads(frame.regs["rsp"] + 8, takes[2])
                        break
                    pc = t
                    continue
                if m.startswith(("j", "loop")):
                    work.append((t, frame.copy()))
                elif m.startswith("call"):
                    library = t is not None and self.in_plt(t)
                    name = PLT.search(o) if library else None
                    name = name[1] if name else None
                    takes = self.signature(name, frame.text) if name else None
                    count, stacked = (takes[0], takes[2]) if takes else (len(ARGS), 0)
                    if frame.handed(count) or frame.reads(frame.regs["rsp"], stacked):
                        hit = True
                        break
                    if name in NORETURN or t is not None and not library and self.noreturn(t):
                        break
                    frame.returned(self.written_by(t) if t is not None and not library else SCRATCH)
                pc = nxt
        self.rs[f, offset, size] = hit
        return hit

    def signature(self, name: str, format_at: int | None) -> tuple[int, int, int] | None:
        """(the integer argument registers, the vector ones and the bytes of stack arguments a
        library function takes), None where it is not known. fprintf's are read off its format,
        where that is a constant in a read-only section with only plain conversions."""
        if name in LIBRARY:
            return LIBRARY[name], 0, 0
        if name != "fprintf" or format_at is None or self.b.image.section_of(format_at) != ".rodata":
            return None
        text = self.b.image.read_cstring(format_at, 512)
        if text is None or "%" in CONVERSION.sub("", text):
            return None
        kinds = [c for c in CONVERSION.findall(text) if c]
        floats = sum(c in "fge" for c in kinds)
        integers = len(kinds) - floats
        stacked = max(0, integers - 4) + max(0, floats - 8)
        return 2 + min(integers, 4), min(floats, 8), 8 * stacked

    def may_hold(self, st: State, v) -> bool:
        return tainted(v) or self.points_at_rid(st, v)

    def after_call(self, st: State, pc: int, value=None, callee: int | None = None,
                   entered: bool = False, args: tuple = ARGS, stack: tuple | None = None) -> None:
        """The state a call returns to. callee: the direct function of one the walk skipped,
        None where it is not read. entered: the walk followed it, and the registers are its.
        args: the argument registers it is given. stack: its argument_area, None
        where it takes none (it was entered, or is a library function)."""
        held = {r: v for r, v in st.r.items() if r in SCRATCH and self.may_hold(st, v)}
        if not entered:
            written = self.written_by(callee) if callee is not None and held else SCRATCH
            held = {r: v for r, v in held.items() if r not in written}
        # A callee may write what it was handed a stack address of.
        pointers = [st.r[r] for r in args if st.r.get(r) and st.r[r][0] in ("SP", "SPX")]
        if stack is not None:
            # On the stack as in a register: what a callee the walk reads takes, or, for one it
            # does not, whatever lies where its arguments would.
            base, top = stack
            pointers += [x for (b, o), (size, x) in st.m.items()
                         if b == STACK and o + size > base and (top is None or o < top)
                         and x and x[0] in ("SP", "SPX")
                         and (callee is None or self.reads_stack(callee, o - base, size))]
        if pointers:
            low = None if any(v[0] == "SPX" for v in pointers) else min(v[1] for v in pointers)
            self.forget_constants(st, STACK, low)
            self.hand_out(st, pointers)
        for key, (_size, v) in list(st.m.items()):
            if key[0] != STACK and not tainted(v) and v != VARIANT_RID:
                del st.m[key]
        for r in list(st.r):
            if r in SCRATCH:
                del st.r[r]
        st.r.update(held)
        st.r["rax"] = value or held.get("rax") or ("RET", pc)
        st.f = None

    def ret(self, st: State):
        if st.unwaited:
            self.problem(0, "a queued command holds a stack address and the caller does not wait for it")
            return None
        rax = st.r.get("rax")
        if not st.ret:
            self.returns.add(str(rax) if rax and (rax[0] == "C" or tainted(rax)) else "other")
            return None
        st.sp += 8
        for key, (size, _v) in list(st.m.items()):
            if key[0] == STACK and key[1] + size <= st.sp:
                del st.m[key]
        st.handed = frozenset(at for at in st.handed if at is None or at >= st.sp)
        back, entry = st.ret[-1]
        st.ret = st.ret[:-1]
        st.entry = entry
        # The callee's argument registers say nothing about what it was handed, but for what it
        # left of the RID.
        for r in ARGS:
            if not self.may_hold(st, st.r.get(r)):
                st.r.pop(r, None)
        value = rax if rax and (rax[0] == "C" or stack_address(rax) or self.may_hold(st, rax)) else None
        self.after_call(st, back, value, entered=True)
        return back

    def call(self, st: State, pc: int, nxt: int, target, tail: bool):
        """Continue after, or into, a call. target: address, ("V", object, offset) or None."""
        if st.unwaited and isinstance(target, int):
            name = PLT.search(self.at(pc)[1]) if self.in_plt(target) else None
            found = len(self.problems)
            self.wait(st, pc, bool(name) and name[1] == WAIT if self.in_plt(target) else self.waits(target))
            if len(self.problems) != found:
                return None
        # At a tail call the stack pointer is still at the return address.
        area = self.argument_area(st, tail)
        holds, onstack = self.tainted_args(st, *area)

        def read_by(f: int) -> list[str]:
            return ["stack%+d" % o for o, size in onstack if self.reads_stack(f, o, size)]

        read = target if isinstance(target, int) and not self.in_plt(target) else None
        given = ARGS
        if isinstance(target, int) and not self.in_plt(target) and self.noreturn(target):
            # A failed assertion or a std::__throw_* helper: the path ends. It is given what it
            # takes of the registers and what it reads of the stack.
            if any(x.strip("*") in self.takes(target) for x in holds) or read_by(target):
                self.problem(pc, "a call that does not return receives the RID", hex(target))
            return None
        if onstack:
            f = target
            if isinstance(target, tuple):
                table = self.vt.get(target[1])
                f = table[target[2] // 8] if table and target[2] % 8 == 0 and target[2] // 8 < len(table) else None
            if f is None:
                self.problem(pc, "unresolved call with the RID near its stack arguments",
                             str(["stack%+d" % o for o, _size in onstack]))
                return None
            if not self.in_plt(f):
                holds += read_by(f)
            else:
                name = PLT.search(self.at(pc)[1]) if f == target else None
                takes = self.signature(name[1], format_constant(st)) if name else None
                if takes is None or any(o < takes[2] for o, _size in onstack):
                    self.problem(pc, "library call receives the RID", name[1] if name else "?")
                    return None
        if isinstance(target, tuple):
            _v, obj, offset = target
            f = None
            if holds:
                self.virtuals.add((pc, obj, offset, ",".join(holds)))
                table = self.vt.get(obj)
                f = table[offset // 8] if table and offset % 8 == 0 and offset // 8 < len(table) else None
                if f is None:
                    self.problem(pc, "unresolved virtual call receives the RID", f"{obj}+{offset:#x} {holds}")
                    return None
            target = f
        elif target is None and holds:
            self.problem(pc, "unresolved call receives the RID", str(holds))
            return None
        library = target is not None and self.in_plt(target)
        if library:
            name = PLT.search(self.at(pc)[1])
            name = name[1] if name else "?"
            count, vectors, _stacked = self.signature(name, format_constant(st)) or (len(ARGS), 0, 0)
            if any(x.strip("*") in ARGS[:count] for x in holds) \
                    or any(tainted(st.r.get(f"xmm{i}")) for i in range(vectors)):
                self.problem(pc, "library call receives the RID", name)
                return None
            if name in NORETURN:
                return None
            holds, target, given = [], None, ARGS[:count]
        if target is not None:
            # A dead register that still holds the RID is no argument.
            holds = [x for x in holds if x.startswith("stack") or x.strip("*") in self.takes(target)]
        if target is not None and self.noreturn(target):  # a virtual one
            if holds:
                self.problem(pc, "a call that does not return receives the RID", hex(target))
            return None
        if target is not None and holds:
            back = [r for r, _entry in st.ret]
            if len(back) > 12 or back.count(nxt) > 1:
                self.problem(pc, "recursion", hex(target))
                return None
            self.entered.add(target)
            if not tail:
                st.sp -= 8
                st.ret = st.ret + ((nxt, st.entry),)
                st.entry = st.sp
            return target
        self.after_call(st, pc, callee=read, args=given,
                        stack=None if library else area)
        if tail:
            return self.ret(st)
        return nxt

    def cases(self, pc: int, operands: str):
        """Targets of `jmp *table(,%reg,8)`, bounded by the comparison that precedes it."""
        table = re.match(r"\*0x([0-9a-f]+)\(,(%\w+),8\)\Z", operands)
        if not table:
            return None
        before = [x for x in self.b.body(self.b.function_of(pc)) if x[0] < pc][-8:]
        bound = None
        for i, (_a, m, o) in enumerate(before):
            if m.startswith("cmp"):
                found = re.match(r"\$0x([0-9a-f]+),(.+)\Z", o)
                guarded = i + 1 < len(before) and before[i + 1][1] in ("ja", "jae", "jbe", "jb")
                bound = found if found and guarded else None
        if not bound:
            return None
        # The bounded value is the index register, or the memory word the index is then loaded from.
        same = register(bound[2]) == register(table[2]) if bound[2].startswith("%") else any(
            split_operands(o)[:1] == [bound[2]] and register(split_operands(o)[-1]) == register(table[2])
            for _a, _m, o in before)
        if not same:
            return None
        at = self.b.image.vaddr_to_offset(int(table[1], 16))
        out = {int.from_bytes(self.b.image.data[at + 8 * i:at + 8 * i + 8], "little")
               for i in range(int(bound[1], 16) + 1)}
        return sorted(out) if all(self.at(t) for t in out) else None

    def noreturn(self, f: int, depth: int = 0) -> bool:
        """Whether no path of f reaches a return: std::__throw_* and the like."""
        if f in self.nr:
            return self.nr[f]
        self.nr[f] = False
        if depth > 6:
            return False
        seen, work, returns = set(), [f], False
        while work and not returns:
            pc = work.pop()
            while pc not in seen:
                seen.add(pc)
                ins = self.at(pc)
                if ins is None or len(seen) > 400:
                    returns = True
                    break
                m, o, nxt = ins
                if m.startswith("ret"):
                    returns = True
                    break
                if m in ("ud2", "hlt"):
                    break
                t = TARGET.match(o) if m.startswith(("call", "j")) else None
                t = int(t[1], 16) if t else None
                if m.startswith("call") or m == "jmp":
                    if t is None:
                        if m == "jmp":
                            returns = True
                            break
                    elif self.in_plt(t):
                        name = PLT.search(o)
                        if name and name[1] in NORETURN:
                            break
                        if m == "jmp":
                            returns = True
                            break
                    elif m == "jmp":
                        pc = t
                        continue
                    elif self.noreturn(t, depth + 1):
                        break
                elif m.startswith("j"):
                    work.append(t)
                pc = nxt
        self.nr[f] = not returns
        return not returns

    def takes(self, f: int, depth: int = TAKES_DEPTH) -> frozenset:
        """The argument registers f may read before it writes them: in its own instructions, or as
        arguments of what it calls. An unresolved call or jump, an instruction not known here, and
        a call deeper than TAKES_DEPTH take every one still unwritten. A branch is decided only
        where it tests a register the path loaded with a constant, as the walk decides it."""
        every = frozenset(ARGS)
        if depth <= 0:
            return every
        if (f, depth) in self.tk:
            return self.tk[f, depth]
        # A path: where it is, the registers not yet written, those holding a constant.
        taken, seen, work = set(), set(), [(f, every, frozenset())]
        while work:
            pc, live, known = work.pop()
            live, zero = live - taken, None  # zero: what the last instruction's test found
            while live and (pc, live, known, zero) not in seen:
                seen.add((pc, live, known, zero))
                ins = self.at(pc)
                if ins is None or len(seen) > 2000:
                    taken |= live
                    break
                m, o, nxt = ins
                p = split_operands(o)
                if m.startswith("ret") or m in ("ud2", "hlt"):
                    break
                t = TARGET.match(o) if m.startswith(("call", "j", "loop")) else None
                t = int(t[1], 16) if t else None
                if m.startswith("call") or m == "jmp":
                    if t is not None and self.in_plt(t):
                        name = PLT.search(o)
                        taken |= live & set(ARGS[:LIBRARY.get(name[1] if name else "?", 6)])
                    elif t is not None and m == "jmp":
                        pc = t
                        continue
                    elif t is not None:
                        taken |= live & self.takes(t, depth - 1)
                        if not self.noreturn(t):
                            # GCC may keep a value across a call to a function that never writes
                            # its register (-fipa-ra).
                            live = live - self.clobbers(t) - taken
                            known = frozenset(each for each in known if each[0] not in VOLATILE)
                            pc, zero = nxt, None
                            continue
                    else:
                        cases = self.cases(pc, o) if m == "jmp" else None
                        if cases:
                            work += [(c, live, known) for c in cases[1:]]
                            pc = cases[0]
                            continue
                        taken |= live
                    break
                if m.startswith(("j", "loop")):
                    if t is None or m in ("jrcxz", "jecxz") or m.startswith("loop"):
                        taken |= live
                        break
                    if zero is not None and m in ("je", "jne"):
                        pc = t if zero == (m == "je") else nxt
                    else:
                        work.append((t, live, known))
                        pc = nxt
                    continue
                used, written = self.uses(m, p)
                taken |= live & used
                live = live - written
                known, zero = self.constants(m, p, known)
                pc = nxt
        self.tk[f, depth] = frozenset(taken)
        return self.tk[f, depth]

    def written_by(self, f: int, depth: int = TAKES_DEPTH) -> frozenset:
        """The volatile registers f surely writes somewhere, itself or in what it calls: those a
        compiler keeps no value in across a call to it. A library or an unresolved call or jump
        may write any. What is not known here (an instruction, a call deeper than TAKES_DEPTH)
        writes none: the safe side, a value is then taken to survive."""
        if depth <= 0:
            return frozenset()
        if (f, depth) in self.wr:
            return self.wr[f, depth]
        self.wr[f, depth] = frozenset()  # what a recursive call adds
        written, seen, work = set(), set(), [f]
        while work and len(seen) <= 4000:
            pc = work.pop()
            while pc not in seen and len(seen) <= 4000:
                seen.add(pc)
                ins = self.at(pc)
                if ins is None:
                    break
                m, o, nxt = ins
                if m.startswith("ret") or m in ("ud2", "hlt"):
                    break
                if m.startswith(("call", "j", "loop")):
                    t = TARGET.match(o)
                    t = int(t[1], 16) if t else None
                    if m.startswith("call") or m == "jmp":
                        cases = self.cases(pc, o) if t is None and m == "jmp" else None
                        if cases:
                            work += cases
                        elif t is not None and self.in_plt(t):
                            name = PLT.search(o)
                            if name and name[1] in NORETURN:
                                break
                            written |= SCRATCH
                        elif t is None:
                            written |= SCRATCH
                        elif m == "jmp":
                            work.append(t)
                        elif self.noreturn(t):
                            break  # nothing comes back from this path
                        else:
                            written |= self.written_by(t, depth - 1)
                        if m == "jmp":
                            break
                    else:
                        if m.startswith("loop"):
                            written.add("rcx")
                        if t is not None:
                            work.append(t)
                else:
                    written |= self.register_writes(m, split_operands(o))
                pc = nxt
        self.wr[f, depth] = frozenset(written)
        return self.wr[f, depth]

    @staticmethod
    def register_writes(m: str, p: list) -> set:
        """The volatile registers an instruction writes, whole or in part; none where it is not
        known."""
        if m.startswith(NO_EFFECT) or m.startswith(("push", "prefetch")):
            return set()
        if "%es:" in "".join(p) or "%ds:" in "".join(p):  # a string instruction
            return {"rdi"} if m.startswith(("stos", "scas")) else {"rsi", "rdi"}
        if m in ("cltq", "cwtl", "cbtw"):
            return {"rax"}
        if m in ("cqto", "cltd", "cwtd"):
            return {"rdx"}
        if m.startswith(("mul", "div", "idiv", "imul")) and len(p) == 1 and not VECTOR.match(m):
            return {"rax", "rdx"}
        vector = bool(VECTOR.match(m))
        if not vector and m.startswith(("cmp", "test", "ucomi", "comi", "bt", "ptest")) \
                and not m.startswith(("cmpxchg", "btr", "bts", "btc")):
            return set()
        known = vector or EXPLICIT.match(m) or ALU.match(m) or m in WIDE_MOVES or m in LANE_MOVES \
            or m.startswith(("set", "cmpxchg", "xadd", "bts", "btr", "btc"))
        if not known or not p:
            return set()
        to = [p[-1]] + (p[:-1] if m.startswith(("xchg", "xadd")) else [])
        some = {register(x) for x in to if x.startswith("%") and ":" not in x}
        if m.startswith("cmpxchg"):
            some |= {"rax", "rdx"} if m in PAIR_EXCHANGES else {"rax"}
        return some & SCRATCH

    @staticmethod
    def constants(m: str, p: list, known: frozenset) -> tuple:
        """(the registers holding a constant after an instruction, whether it tested a zero)."""
        if m.startswith("test") and len(p) == 2 and p[0] == p[1]:
            value, width = dict(known).get(register(p[0])), operand_width(p[0], "mov")
            return known, None if value is None or width < 32 else value & ((1 << width) - 1) == 0
        if m.startswith(("cmp", "test", "push", "prefetch")) or m.startswith(NO_EFFECT):
            return known, None
        if not (m.startswith(("mov", "lea", "pop")) or ALU.match(m) or VECTOR.match(m)) or m.startswith("movs") \
                and "%es:" in "".join(p):
            return frozenset(), None  # an instruction that may write what its operands do not name
        out = dict(known)
        if m.startswith("imul") and len(p) == 1:  # it writes rdx:rax, not its operand
            out.pop("rax", None)
            out.pop("rdx", None)
        else:
            out.pop(register(p[-1]) if p else None, None)
        if m in ("mov", "movl", "movabs") and p[0].startswith("$") and register(p[-1]) \
                and operand_width(p[-1], "mov") >= 32:
            out[register(p[-1])] = int(p[0][1:], 16)
        return frozenset(out.items()), None

    def clobbers(self, f: int) -> frozenset:
        """Argument registers f surely writes somewhere: in its own instructions, or because it
        calls what is not known (which may write any). What a direct callee writes is left out:
        missing one is the safe side, a value is then taken to survive the call. A call that
        never returns ends its path: nothing comes back with a register it wrote."""
        if f in self.cl:
            return self.cl[f]
        written, seen, work = set(), set(), [f]
        while work and len(seen) <= 2000:
            pc = work.pop()
            while pc not in seen and len(seen) <= 2000:
                seen.add(pc)
                ins = self.at(pc)
                if ins is None:
                    break
                m, o, nxt = ins
                if m.startswith("ret") or m in ("ud2", "hlt"):
                    break
                t = TARGET.match(o) if m.startswith(("call", "j", "loop")) else None
                t = int(t[1], 16) if t else None
                if m.startswith("call") or m == "jmp":
                    if t is None:
                        cases = self.cases(pc, o) if m == "jmp" else None
                        if cases:
                            work += cases
                        else:
                            written.update(ARGS)
                    elif self.in_plt(t):
                        name = PLT.search(o)
                        if name and name[1] in NORETURN:
                            break
                        written.update(ARGS)
                    elif m == "jmp":
                        work.append(t)
                    elif self.noreturn(t):
                        break
                    if m == "jmp":
                        break
                elif m.startswith(("j", "loop")):
                    if t is not None:
                        work.append(t)
                else:
                    written |= self.uses(m, split_operands(o))[1]
                pc = nxt
        self.cl[f] = frozenset(written)
        return self.cl[f]

    @staticmethod
    def uses(m: str, p: list) -> tuple[set, set]:
        """(argument registers an instruction reads, those it overwrites whole)."""
        if m.startswith(NO_EFFECT):
            return set(), set()
        if "%es:" in "".join(p) or "%ds:" in "".join(p):  # a string instruction
            return {"rdi", "rsi", "rcx"}, set()
        if m.startswith("prefetch"):
            return {register(r) for r in re.findall(r"%\w+", ",".join(p))} & set(ARGS), set()
        if not (EXPLICIT.match(m) or ALU.match(m) or VECTOR.match(m) or m in WIDE_MOVES or m in LANE_MOVES):
            return set(ARGS), set()

        def named(x):
            return {register(r) for r in re.findall(r"%\w+", x)} & set(ARGS)

        written = set()
        sources = list(p)
        last = p[-1] if p else ""
        whole = last.startswith("%") and register(last) in ARGS and operand_width(last, "mov") >= 32
        if whole and (m.startswith(("mov", "pop")) or m == "lea"):
            written, sources = {register(last)}, p[:-1]
        elif whole and len(p) == 2 and p[0] == p[1] and m.startswith(("xor", "sub")):
            return set(), {register(last)}
        used = set().union(*(named(x) for x in sources)) if sources else set()
        if m.startswith(("div", "idiv")):
            used.add("rdx")
        return used, written

    # -- the walk ------------------------------------------------------------------------

    def step(self, pc: int, st: State, work: list):
        ins = self.at(pc)
        if ins is None:
            self.problem(pc, "no instruction")
            return None
        m, o, nxt = ins
        if m in ("ret", "retq"):
            return self.ret(st)
        if m in ("ud2", "hlt"):
            return None
        if m.startswith("call") or m == "jmp":
            return self.transfer(pc, m, o, nxt, st, work)
        if m.startswith(("j", "loop")):
            return self.branch(pc, m, o, nxt, st, work)
        self.data(pc, m, split_operands(o), st)
        return nxt

    def transfer(self, pc: int, m: str, o: str, nxt: int, st: State, work: list):
        tail = m == "jmp"
        direct = TARGET.match(o)
        if direct:
            t = int(direct[1], 16)
            if tail and not self.in_plt(t):
                return t  # a tail call is walked in place
            return self.call(st, pc, nxt, t, tail)
        operand = o[1:]
        v = self.reg(st, operand) if operand.startswith("%") and "(" not in operand else \
            self.load(st, pc, operand, 64)
        if tainted(v) or "(" in operand and self.address(st, operand) == BAD:
            self.problem(pc, "calls through the RID", o)
            return None
        target = None
        if v and v[0] == "F" and isinstance(v[1], tuple) and v[1][0] == "F" and v[1][2] == 0:
            target = ("V", v[1][1], v[2])
        elif v and v[0] == "C" and v[1] in self.b.start_set:
            target = v[1]
        elif tail and v and v[0] == "C" and "," in o:
            return v[1]
        elif tail and "," in o:
            cases = self.cases(pc, o)
            if cases:
                work += [(c, st.copy()) for c in cases[1:]]
                return cases[0]
        if tail and target is None and not (v and v[0] == "F" and st.sp == st.entry):
            self.problem(pc, "jump the walk cannot follow", o)
            return None
        return self.call(st, pc, nxt, target, tail)

    def branch(self, pc: int, m: str, o: str, nxt: int, st: State, work: list):
        t = int(TARGET.match(o)[1], 16)
        cc = JCC.get(m)
        compared = st.f and (tainted(st.f[0]) or tainted(st.f[1]))
        if m in ("jrcxz", "jecxz") or m.startswith("loop"):
            if tainted(st.r.get("rcx")):
                self.problem(pc, "counts with the RID", m)
                return None
        elif compared and cc is None:
            self.problem(pc, "signed or sign test of the RID", m)
            return None
        d, field = self.compare(st, pc, cc) if cc else (None, None)
        if field is not None:
            if self.owner_lookup(nxt if d else t, st, field):
                self.guards.add((pc, field[1], field[2]))
            else:
                self.untied.add((pc, field[1], field[2]))
                d = None
        if d is True:
            return t
        if d is None:
            work.append((t, st.copy()))
        return nxt

    def widen(self, st: State) -> None:
        """Forget what is known of values without the RID (they become unknown, so more paths are
        taken, never fewer). Stack addresses and what hangs off globals or `this` stay."""

        def keep(v):
            return tainted(v) or v is not None and (
                stack_address(v) or v == VARIANT_RID
                or v[0] in ("F", "P") and any(x in str(v) for x in ("global", "this", "variant", "server"))
                # A method's argument itself: an advanced one is dropped, so that a loop ends.
                or v[0] == "P" and v[1][0] == "arg" and v[2] == 0)

        for k in [k for k, v in st.r.items() if not keep(v)]:
            del st.r[k]
        for k in [k for k, (_s, v) in st.m.items() if not keep(v)]:
            del st.m[k]
        if st.f and not (tainted(st.f[0]) or tainted(st.f[1])):
            st.f = None

    def run(self, start: int, seed: dict) -> "Walk":
        """seed: register -> value, or ("stack", offset past the return address) -> value."""
        st = State()
        st.lost = self.lost
        for (obj, offset), entry in self.assume.items():
            st.m[obj, offset] = entry
        for k, v in seed.items():
            if isinstance(k, tuple):
                st.m[STACK, 8 + k[1]] = (8, v)
            else:
                st.r[k] = v
        st.r.setdefault("rdi", ("P", ("this",), 0))
        work, seen, visits = [(start, st)], set(), {}
        self.entered.add(start)
        while work:
            pc, st = work.pop()
            while True:
                visits[pc] = visits.get(pc, 0) + 1
                if visits[pc] > 24:
                    self.widen(st)
                k = st.key(pc)
                if k in seen:
                    break
                seen.add(k)
                if len(seen) > self.limit:
                    self.problem(pc, "too many states")
                    self.states = len(seen)
                    return self
                found = len(self.problems)
                nxt = self.step(pc, st, work)
                if nxt is None or len(self.problems) != found:
                    break
                pc = nxt
        self.states = len(seen)
        return self


def word(binary, address: int) -> int:
    at = binary.image.vaddr_to_offset(address)
    return int.from_bytes(binary.image.data[at:at + 8], "little")


def is_vtable(binary, address: int) -> bool:
    if binary.image.section_of(address) not in (".data.rel.ro", ".data.rel.ro.local", ".rodata"):
        return False
    return word(binary, address) in binary.start_set


def stored_width(stores: set, offset: int, value) -> int | None:
    """The width a command's field at `offset` holds `value` in: None where another store overlaps
    it, so that what the command reads there is not known. A RID() and a Variant() are written as 0
    first, which their RID and its type replace."""
    widths = {size for at, size, each in stores if at == offset and each == value}
    if len(widths) != 1:
        return None
    size = widths.pop()
    for at, other, each in stores:
        if at < offset + size and offset < at + other and (at, other, each) != (offset, size, value) \
                and not (each == ("C", 0) and value in (RID, VARIANT_RID)):
            return None
    return size


def walk_call(binary, vtables: dict, function: int, seed: dict, assume=None,
              blind: bool = False, keeps: bool = False) -> list[tuple[str, Walk]]:
    """Walk a server method, then the command it queues with the RID in it: [(kind, walk)],
    kind "call", "queued" or "destroyed". A missing command is a problem of the call. With
    `keeps`, what the method's other arguments point at are places of their own."""
    if keeps:
        seed = {**{r: ("P", ("arg", r), 0) for r in ARGS[1:]}, **seed}
    first = Walk(binary, vtables, assume=assume, blind=blind, keeps=keeps).run(function, seed)
    walks = [("call", first)]
    for base, fields in sorted(first.consts.items(), key=str):
        if not any(tainted(v) for values in fields.values() for v in values):
            # A command holds a vtable at 0 and the method to call at 0x18.
            if any(v and v[0] == "C" and is_vtable(binary, v[1]) for v in fields.get(0, ())) and any(
                    v and v[0] == "C" and (v[1] % 8 == 1 or v[1] in binary.start_set)
                    for v in fields.get(0x18, ())):
                first.problem(function, "a queued command in which the RID was not found", str(sorted(fields)))
            continue
        tables = [v[1] for v in fields.get(0, ()) if v and v[0] == "C" and is_vtable(binary, v[1])]
        if not tables:
            continue  # an engine object that keeps the RID: listed in `stores`
        if len(tables) != 1:
            first.problem(function, "one place, several vtables", str(fields)[:200])
            continue
        members = {}
        for offset, values in fields.items():
            if RID in values and values <= {RID, ("C", 0)}:
                values = {RID}  # the command's RID() before it is assigned
            if values == {VARIANT_RID, ("C", 0)} and RID in fields.get(offset + 8, ()):
                values = {VARIANT_RID}  # likewise its Variant(), which the RID's type replaces
            width = None
            if len(values) == 1 and None not in values:
                width = stored_width(first.fields[base], offset, next(iter(values)))
            if width:
                v = next(iter(values))
                # The caller's return slot is an object of its own to the command.
                if v[0] == "SP":
                    v = ("P", RETSLOT, 0)
                # The command keeps the server pointer; `this` of its method is the command.
                if v[0] == "P" and v[1] == ("this",):
                    v = ("P", ("server",), v[2])
                members[("this",), offset] = (width, v)
            elif any(tainted(v) for v in values):
                first.problem(function, "ambiguous command field", f"{offset:#x} {values}")
        queued = Walk(binary, vtables, assume=members, blind=blind, keeps=keeps,
                      lost=base in first.lost_blocks).run(word(binary, tables[0]), {})
        kind = "queued" if 0x18 in fields and 0x10 in fields else "destroyed"
        if kind == "queued":
            first.commands.add(base)
        walks.append((kind, queued))
        if any(obj == RETSLOT for _pc, obj, _offset, _size in queued.writes):
            first.problem(function, "the RID comes back in the return slot, which the caller is not walked with")
    if not any(kind == "queued" for kind, _walk in walks):
        first.problem(function, "no queued command found")
    return walks


def writes(walks: list[tuple[str, Walk]]) -> list[tuple]:
    """Every write of the RID, or of a value made from it, outside a frame, in a walk_call:
    (kind of walk, instruction, object, offset, size, into the queued command)."""
    commands = walks[0][1].commands
    return sorted(((kind, pc, obj, offset, size, kind == "call" and obj in commands)
                   for kind, walk in walks for pc, obj, offset, size in walk.writes), key=str)
