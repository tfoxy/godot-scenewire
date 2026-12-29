#!/usr/bin/env python3
"""The private-RID walk (capture/tools/rid_walk.py), the globals it starts from
(capture/tools/rid_globals.py) and the owner limits its comparisons rest on
(capture/tools/rid_owners.py) on hand-made instruction listings. No engine.

Each listing is one way the walk could miss a use of the RID. The index reaches `INDEX_USE` in
a listing whose RID is used as an index, so the walk must report it there.
"""

from __future__ import annotations

import os
import re
import sys
import types
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))

import rid_entries  # noqa: E402
import rid_globals  # noqa: E402
import rid_owners  # noqa: E402
import rid_walk  # noqa: E402
from calibrate import CalibrationError  # noqa: E402

START = 0x1000
# The RID arrives in %rsi. %rdi is an object, %rdx an array.
INDEX_USE = "mov (%rdx,%rax,8),%r8"
ADDRESS = "address made from the RID"


class Image:
    sections: list = []

    def section_of(self, _address):
        return None


class PltImage(Image):
    """Everything from PLT up is the procedure linkage table."""

    PLT = 0x900000
    sections = [{"name": ".plt", "addr": PLT, "size": 0x1000}]


class Listing:
    """A binary of functions written as "mnemonic operands" lines. "name:" defines a label and
    "@name" is its address; a new function starts at a label that begins with "fn_"."""

    def __init__(self, text: str) -> None:
        lines = [line.strip() for line in text.strip().splitlines() if line.strip()]
        labels, at = {}, START
        for line in lines:
            if line.endswith(":"):
                labels[line[:-1]] = at
            else:
                at += 4
        self.image = Image()
        self.starts, self.functions, at = [START], {START: []}, START
        for line in lines:
            if line.endswith(":"):
                if line.startswith("fn_") and at != START:
                    self.starts.append(at)
                    self.functions[at] = []
                continue
            line = re.sub(r"@(\w+)", lambda m: f"{labels[m[1]]:x}", line)
            mnemonic, _, operands = line.partition(" ")
            self.functions[self.starts[-1]].append((at, mnemonic, operands.strip()))
            at += 4
        self.start_set, self.end = set(self.starts), at

    def body(self, start):
        return self.functions[start]

    def function_of(self, address):
        return max(s for s in self.starts if s <= address)

    def function_end(self, start):
        return min([s for s in self.starts if s > start], default=self.end)


def walk(text: str, **options) -> rid_walk.Walk:
    return rid_walk.Walk(Listing(text), **options).run(START, {"rsi": rid_walk.RID})


def reasons(found: rid_walk.Walk) -> set[str]:
    return {what for _pc, what, _detail in found.problems}


class Case(unittest.TestCase):
    def assert_index_used(self, text: str) -> None:
        self.assertIn(ADDRESS, reasons(walk(text + "\n" + INDEX_USE + "\nret")))

    def assert_clean(self, text: str) -> None:
        self.assertEqual(walk(text).problems, set())


class Wide(Case):
    """16-byte loads and stores, and writes over part of a stored RID."""

    def test_a_wide_load_keeps_the_high_half(self):
        self.assert_index_used("""
            mov %rsi,0x8(%rsp)
            movdqa (%rsp),%xmm0
            movups %xmm0,0x20(%rsp)
            mov 0x28(%rsp),%rax""")

    def test_a_wide_store_marks_both_halves(self):
        self.assert_index_used("""
            movq %rsi,%xmm0
            punpcklqdq %xmm0,%xmm0
            movups %xmm0,(%rsp)
            mov 0x8(%rsp),%rax""")

    def test_a_wide_value_reaches_a_register_again(self):
        self.assert_index_used("""
            movq %rsi,%xmm1
            pxor %xmm0,%xmm0
            punpcklqdq %xmm1,%xmm0
            movhps %xmm0,(%rsp)
            mov (%rsp),%rax""")

    def test_a_write_over_the_index_leaves_the_validator(self):
        self.assert_index_used("""
            mov %rsi,(%rsp)
            movl $0x0,(%rsp)
            mov 0x4(%rsp),%eax""")

    def test_a_write_over_one_byte_leaves_the_rest(self):
        self.assert_index_used("""
            mov %rsi,(%rsp)
            movb $0x0,0x7(%rsp)
            mov (%rsp),%rax""")

    def test_a_partial_register_write_keeps_the_taint(self):
        self.assert_index_used("""
            mov %rsi,%rax
            mov $0x0,%al""")

    def test_a_whole_overwrite_forgets_the_rid(self):
        self.assert_clean("""
            mov %rsi,(%rsp)
            movq $0x0,(%rsp)
            mov (%rsp),%rax
            mov (%rdx,%rax,8),%r8
            ret""")


class Strings(Case):
    """Flags after a string instruction, and repeated string copies."""

    def test_flags_of_a_compare_are_gone_after_cmps(self):
        # The test says the RID is not zero; cmpsb compares other bytes, so both ways are open.
        found = walk("""
            mov %rsi,%rax
            test %rsi,%rsi
            mov %rdx,%rsi
            mov %rcx,%rdi
            cmpsb %es:(%rdi),%ds:(%rsi)
            je @use
            ret
            use:
            mov (%rdx,%rax,8),%r8
            ret""")
        # The one use after the branch, and nothing at the compare itself.
        self.assertEqual({(pc, what) for pc, what, _detail in found.problems}, {(START + 4 * 7, ADDRESS)})

    def test_a_copy_from_an_object_that_holds_the_rid_fails(self):
        found = walk("""
            mov %rsi,0x20(%rdi)
            mov %rdi,%rsi
            mov %rdx,%rdi
            movsq %ds:(%rsi),%es:(%rdi)
            ret""")
        self.assertIn("string instruction reads memory that holds the RID", reasons(found))

    def test_a_copy_from_an_unnamed_place_fails_while_an_object_holds_the_rid(self):
        found = walk("""
            mov %rsi,0x20(%rdi)
            mov (%rdx,%rcx,8),%rsi
            mov %rsp,%rdi
            movsq %ds:(%rsi),%es:(%rdi)
            ret""")
        self.assertIn("string instruction reads memory that holds the RID", reasons(found))

    def test_a_copy_that_cannot_reach_the_rid_passes(self):
        self.assert_clean("""
            mov %rsi,(%rsp)
            lea 0x40(%rsp),%rsi
            mov %rdx,%rdi
            movsq %ds:(%rsi),%es:(%rdi)
            ret""")


class Unnamed(Case):
    """A RID stored to, or read from, an address the walk cannot name."""

    def test_a_store_at_an_unknown_index_fails(self):
        found = walk("""
            mov %rsi,(%rdi,%rcx,8)
            ret""")
        self.assertIn("the RID is stored where the walk cannot name it", reasons(found))

    def test_a_store_through_an_unknown_pointer_fails(self):
        found = walk("""
            and %rcx,%rdx
            mov %rsi,(%rdx)
            ret""")
        self.assertIn("the RID is stored where the walk cannot name it", reasons(found))

    def test_an_indexed_read_of_a_stack_that_holds_it_fails(self):
        found = walk("""
            mov %rsi,(%rsp)
            mov (%rsp,%rcx,8),%rax
            ret""")
        self.assertIn("indexed read of memory that holds the RID", reasons(found))


# The RID's index compared with a field, then a lookup by the field's neighbours.
LOOKUP = """
    mov %esi,%eax
    cmp {limit}(%rdi),%eax
    jae @out
    xor %edx,%edx
    divl {per_chunk}(%rdi)
    mov {chunks}(%rdi),%rcx
    mov (%rcx,%rax,8),%rcx
    out:
    ret"""


def lookup(limit=0x1C, per_chunk=0x18, chunks=0x8) -> str:
    return LOOKUP.format(limit=hex(limit), per_chunk=hex(per_chunk), chunks=hex(chunks))


FRAME = "a stack address is stored outside the frame or where the walk cannot name it"


class Aliases(Case):
    """One name is one place: every other way to the RID has to show."""

    def test_a_write_outside_the_frame_is_listed(self):
        found = walk("""
            mov %rsi,0x10(%rsp)
            sub $0x20,%rsp
            mov %rsi,(%rsp)
            mov %rsi,0x8(%rdi)
            mov %esi,0x5000
            ret""")
        self.assertEqual(found.writes, {(START, rid_walk.STACK, 0x10, 8), (START + 12, ("this",), 8, 8),
                                        (START + 16, "global", 0x5000, 4)})

    def test_a_stored_stack_address_fails(self):
        for order in ("mov %rsi,(%rsp)\n mov %rsp,0x8(%rdi)", "mov %rsp,0x8(%rdi)\n mov %rsi,(%rsp)"):
            with self.subTest(order=order):
                self.assertIn(FRAME, reasons(walk("sub $0x20,%rsp\n" + order + "\nret")))

    def test_a_stack_address_at_an_unknown_place_stays_one(self):
        for how in ("add %rcx,%rax", "cmp %rcx,%rdx\n cmove %rbx,%rax", "lea (%rcx,%rax),%rax",
                    "mov %rax,0x8(%rsp)\n mov (%rsp,%rcx,8),%rax", "mul %rcx"):
            with self.subTest(how=how):
                found = walk("sub $0x20,%rsp\n mov %rsp,%rax\n" + how + "\n mov %rax,0x5000\n ret")
                self.assertIn(FRAME, reasons(found))

    def test_an_exchange_of_a_stack_address_fails(self):
        found = walk("""
            mov %rsp,%rcx
            cmpxchg %rcx,0x8(%rdi)
            ret""")
        self.assertIn("instruction the walk does not model", reasons(found))

    def test_a_string_copy_of_a_stack_address_fails(self):
        found = walk("""
            sub $0x20,%rsp
            mov %rsp,0x8(%rsp)
            lea 0x8(%rsp),%rsi
            movsq %ds:(%rsi),%es:(%rdi)
            ret""")
        self.assertIn("a string instruction copies a stack address", reasons(found))

    def test_a_callee_that_reaches_the_slot_through_a_pointer_is_walked(self):
        found = walk("""
            sub $0x200,%rsp
            mov %rsi,0x100(%rsp)
            xor %esi,%esi
            lea 0x100(%rsp),%rax
            mov %rax,(%rsp)
            mov %rsp,%rdi
            call @fn_read
            ret
            fn_read:
            mov (%rdi),%rax
            mov (%rax),%eax
            mov (%rdx,%rax,8),%r8
            ret""")
        self.assertIn(ADDRESS, reasons(found))

    def test_an_address_a_walked_callee_returns_is_still_one(self):
        found = walk("""
            sub $0x20,%rsp
            mov %rsi,(%rsp)
            xor %esi,%esi
            mov %rsp,%rdi
            call @fn_same
            mov %rax,0x5000
            ret
            fn_same:
            mov %rdi,%rax
            ret""")
        self.assertIn(FRAME, reasons(found))

    def test_a_slot_a_skipped_callee_was_handed_may_not_take_the_rid(self):
        # Directly, and behind a pointer in the frame.
        for hand in ("mov %rsp,%rdi", "mov %rsp,0x100(%rsp)\n lea 0x100(%rsp),%rdi"):
            with self.subTest(hand=hand):
                found = walk("mov %rsi,%rbx\n xor %esi,%esi\n sub $0x200,%rsp\n" + hand
                             + "\n call @fn_keep\n mov %rbx,(%rsp)\n ret\n fn_keep:\n ret")
                self.assertIn("the RID is put where a skipped callee was handed the address", reasons(found))


class Tables(Image):
    """One vtable, at TABLE, with one function."""

    TABLE = 0x9000

    def __init__(self, first: int) -> None:
        self.data = first.to_bytes(8, "little")

    def section_of(self, address):
        return ".data.rel.ro" if address == self.TABLE else None

    def vaddr_to_offset(self, address):
        return address - self.TABLE


class Queued(Case):
    def test_writes_beside_the_queued_command_are_listed_as_such(self):
        binary = Listing("""
            add %rcx,%rdi
            movq $0x9000,(%rdi)
            movq $0x1,0x10(%rdi)
            movq $0x1,0x18(%rdi)
            mov %rsi,0x28(%rdi)
            mov %rsi,0x5000
            ret
            fn_run:
            mov 0x28(%rdi),%rax
            mov %rax,0x6000
            ret""")
        binary.image = Tables(binary.starts[1])
        walks = rid_walk.walk_call(binary, {}, START, {"rsi": rid_walk.RID})
        self.assertEqual([kind for kind, _walk in walks], ["call", "queued"])
        self.assertEqual([reasons(found) for _kind, found in walks], [set(), set()])
        listed = sorted((kind, obj if obj == "global" else obj[0], offset, command)
                        for kind, _pc, obj, offset, _size, command in rid_walk.writes(walks))
        self.assertEqual(listed, [("call", "U", 0x28, True), ("call", "global", 0x5000, False),
                                  ("queued", "global", 0x6000, False)])


class PltTables(Tables):
    """Tables, with a procedure linkage table for the condition wait."""

    sections = PltImage.sections


class Returned(Case):
    """A call that returns a value: its queued command holds the address of the caller's return
    slot, 0xc above the stack pointer, and the caller waits for it."""

    NOT_WAITED = "a queued command holds a stack address and the caller does not wait for it"
    BACK = "the RID comes back in the return slot, which the caller is not walked with"

    def call(self, wait="call @fn_wait", sync="movb $0x1,0x8(%rdi)", at=0x28, table="$0x9000",
             run="movl $0x1,(%rax)", waiter="jmp 900000 <pthread_cond_wait>", late="") -> tuple:
        binary = Listing(f"""
            sub $0x20,%rsp
            add %rcx,%rdi
            {sync}
            {"" if table is None else f"movq {table},(%rdi)"}
            movq $0x1,0x10(%rdi)
            movq $0x1,0x18(%rdi)
            lea 0xc(%rsp),%rax
            mov %rax,{at:#x}(%rdi)
            {late}
            mov %rsi,0x30(%rdi)
            lea 0x10(%rsp),%rsi
            lea 0x18(%rsp),%rdi
            {wait}
            add $0x20,%rsp
            ret
            fn_run:
            mov 0x28(%rdi),%rax
            mov 0x30(%rdi),%rdx
            {run}
            ret
            fn_wait:
            {waiter}
            ret""")
        binary.image = PltTables(binary.starts[1])
        walks = rid_walk.walk_call(binary, {}, START, {"rsi": rid_walk.RID})
        return walks, set().union(*(reasons(found) for _kind, found in walks))

    def test_the_return_slot_of_a_command_the_caller_waits_for(self):
        for wait in ("call @fn_wait", "call 900000 <pthread_cond_wait>"):
            walks, found = self.call(wait=wait)
            with self.subTest(wait):
                self.assertEqual(found, set())
                self.assertEqual([kind for kind, _walk in walks], ["call", "queued"])

    def test_any_other_stack_address_still_fails(self):
        cases = {
            "not at the return field": {"at": 0x38},
            "no sync flag": {"sync": "movb $0x0,0x8(%rdi)"},
            "an unread sync flag": {"sync": "mov %cl,0x8(%rdi)"},
            "no command's vtable": {"table": "$0x1234"},
        }
        for name, shape in cases.items():
            with self.subTest(name):
                self.assertIn(FRAME, self.call(**shape)[1])

    def test_the_rest_of_the_command_may_follow_the_slot(self):
        # The vtable comes after the slot, with a call in between.
        walks, found = self.call(table="$0x1234", late="movq $0x9000,(%rdi)")
        self.assertIn(FRAME, found)  # two vtables
        walks, found = self.call(table=None, late="movq $0x9000,(%rdi)")
        self.assertEqual(found, set())

    def test_returning_without_a_wait_fails(self):
        cases = {
            "no wait": {"wait": "nop"},
            "a wait on one path only": {"wait": "test %rdi,%rdi\nje @out\ncall @fn_wait\nout:"},
            "another function": {"waiter": "nop"},
            "a wrapper that may not wait": {"waiter": "test %rdi,%rdi\nje @no\njmp 900000 <pthread_cond_wait>\nno:"},
        }
        for name, shape in cases.items():
            with self.subTest(name):
                self.assertIn(self.NOT_WAITED, self.call(**shape)[1])

    def test_what_the_command_writes_there_is_listed_and_the_rid_fails(self):
        walks, found = self.call(run="mov %rdx,(%rax)")
        self.assertEqual(found, {self.BACK})
        self.assertIn(("queued", ("retslot",), 0, False),
                      [(kind, obj, offset, command)
                       for kind, _pc, obj, offset, _size, command in rid_walk.writes(walks)])


class Kept(Case):
    """A call that may keep the RID stores it where the walk cannot name the place."""

    STORE = "mov 0x8(%rdi),%rax\nadd %rcx,%rax\nmov %rsi,(%rax,%rcx,8)\n"
    UNNAMED = "mov %rsi,0x10(%rcx)\n"
    CANNOT = "the RID is stored where the walk cannot name it"

    def kept(self, text: str) -> rid_walk.Walk:
        return walk(text + "\nret", keeps=True)

    def test_the_store_is_listed_and_no_problem(self):
        for name, store in {"indexed": self.STORE, "unknown pointer": self.UNNAMED}.items():
            with self.subTest(name):
                found = self.kept(store)
                self.assertEqual(found.problems, set())
                self.assertEqual([obj[0] for _pc, obj, _offset, _size in found.writes], ["unnamed"])

    def test_free_is_not_let_off(self):
        for store in (self.STORE, self.UNNAMED):
            self.assertIn(self.CANNOT, reasons(walk(store + "ret")))

    def test_a_load_from_a_place_without_a_name_may_be_the_rid(self):
        for load in ("mov 0x20(%rbx),%rax", "mov (%rdi,%rbx,8),%rax", "movdqu 0x20(%rbx),%xmm0\nmovq %xmm0,%rax"):
            with self.subTest(load):
                self.assertIn(ADDRESS, reasons(self.kept(self.UNNAMED + load + "\n" + INDEX_USE)))
                # Before the store it is just unknown.
                self.assertNotIn(ADDRESS, reasons(self.kept(load + "\n" + INDEX_USE + "\n" + self.UNNAMED)))

    def test_an_indexed_store_into_the_stack_still_fails(self):
        self.assertIn(self.CANNOT, reasons(self.kept("sub $0x20,%rsp\nmov %rsi,(%rsp,%rcx,8)\nadd $0x20,%rsp")))

    def test_a_copy_from_an_unnamed_place_fails_after_the_store(self):
        found = self.kept(self.UNNAMED + "mov %rbx,%rsi\nmovsq %ds:(%rsi),%es:(%rdi)")
        self.assertIn("string instruction reads memory that holds the RID", reasons(found))


class KeptAndQueued(Case):
    """A command starts after an unnamed store only where that path filled it."""

    def walks(self, call: str) -> set[str]:
        binary = Listing(f"""
            add %rcx,%rdi
            movq $0x9000,(%rdi)
            movq $0x1,0x10(%rdi)
            movq $0x1,0x18(%rdi)
            {call}
            ret
            fn_run:
            mov 0x20(%rbx),%rax
            mov %rax,%rsi
            {INDEX_USE}
            ret""")
        binary.image = Tables(binary.starts[1])
        walks = rid_walk.walk_call(binary, {}, START, {"rsi": rid_walk.RID}, keeps=True)
        self.assertEqual([kind for kind, _walk in walks], ["call", "queued"])
        return reasons(walks[1][1])

    def test_another_path_s_store_says_nothing_of_the_command(self):
        self.assertEqual(self.walks("""test %r8,%r8
            je @direct
            mov %rsi,0x28(%rdi)
            ret
            direct:
            mov %rsi,0x10(%r11)"""), set())

    def test_a_path_that_stores_and_queues_carries_it_over(self):
        for name, call in {"store first": "mov %rsi,0x10(%r11)\nmov %rsi,0x28(%rdi)",
                           "queue first": "mov %rsi,0x28(%rdi)\nmov %rsi,0x10(%r11)"}.items():
            with self.subTest(name):
                self.assertIn(ADDRESS, self.walks(call))


class Arguments(Case):
    """What a method's arguments point at has a name: it is not where a stored RID may be."""

    def walked(self, load: str, **options) -> set[str]:
        binary = Listing(f"""
            add %rcx,%rdi
            movq $0x9000,(%rdi)
            movq $0x1,0x10(%rdi)
            movq $0x1,0x18(%rdi)
            mov %rsi,0x28(%rdi)
            mov %rsi,0x10(%r10)
            {load}
            {INDEX_USE}
            ret
            fn_run:
            ret""")
        binary.image = Tables(binary.starts[1])
        return reasons(rid_walk.walk_call(binary, {}, START, {"rsi": rid_walk.RID}, **options)[0][1])

    def test_a_load_through_an_argument_is_not_the_rid(self):
        self.assertEqual(self.walked("mov 0x8(%r8),%rax", keeps=True), set())

    def test_a_load_through_anything_else_may_be(self):
        for load in ("mov 0x8(%r11),%rax", "mov 0x8(%r8,%r11,8),%rax"):
            with self.subTest(load):
                self.assertIn(ADDRESS, self.walked(load, keeps=True))


class VariantType(Case):
    """A write to a place without a name leaves the type word of a RID Variant, as a skipped call
    does: with it forgotten, the walk follows the branches of every other type."""

    UNNAMED = {"indexed": "mov %rcx,(%r9,%r10,1)", "unknown pointer": "mov %rcx,0x10(%r8)",
               "string store": "mov %r9,%rdi\nstos %rax,%es:(%rdi)"}

    def walked(self, write: str, kind: int = 0x17) -> set[str]:
        """The argument is a Variant; its value is used as an index unless it is of `kind`."""
        assume = {(("variant",), 0): (4, ("C", kind)), (("variant",), 8): (8, rid_walk.RID)}
        # A string instruction leaves %rsi unknown, so the pointer is read from %rbx.
        text = (f"mov %rsi,%rbx\n{write}\ncmpl ${kind:#x},(%rbx)\nje @done\n"
                f"mov 0x8(%rbx),%rax\n{INDEX_USE}\ndone:\nret")
        found = rid_walk.Walk(Listing(text), assume=assume, keeps=True)
        return reasons(found.run(START, {"rsi": ("P", ("variant",), 0)}))

    def test_a_write_without_a_name_leaves_it(self):
        for name, write in self.UNNAMED.items():
            with self.subTest(name):
                self.assertEqual(self.walked(write), set())

    def test_a_write_to_it_by_name_does_not(self):
        for name, write in {"all of it": "mov %ecx,(%rsi)", "one byte": "movb %cl,0x1(%rsi)"}.items():
            with self.subTest(name):
                self.assertIn(ADDRESS, self.walked(write))

    def test_any_other_constant_is_still_forgotten(self):
        for name, write in self.UNNAMED.items():
            with self.subTest(name):
                self.assertIn(ADDRESS, self.walked(write, kind=0x18))

    def test_the_same_constant_without_the_rid_beside_it_is_still_forgotten(self):
        for name, write in self.UNNAMED.items():
            with self.subTest(name):
                self.assert_index_used(f"""
                    mov %rsi,%rbx
                    mov %r9,%rsi
                    mov %rdi,%r12
                    movl $0x17,0x40(%r12)
                    {write}
                    cmpl $0x17,0x40(%r12)
                    je @done
                    mov %rbx,%rax
                    {INDEX_USE}
                    done:""")


class Frame(Case):
    """A write to a place without a name reaches the frame only where its address was handed out."""

    def walked(self, before: str, write: str) -> set[str]:
        """The frame holds 1; a frame that still holds it leads away from the use of the RID."""
        return reasons(walk(f"""
            mov %rsi,%rbx
            mov $0x0,%rsi
            sub $0x20,%rsp
            {before}
            movq $0x1,0x10(%rsp)
            {write}
            cmpq $0x1,0x10(%rsp)
            je @done
            mov %rbx,%rax
            {INDEX_USE}
            done:
            add $0x20,%rsp
            ret
            fn_skip:
            mov %rdi,%rax
            ret""", keeps=True))

    UNNAMED = ("mov %rcx,(%r9,%r10,1)", "mov %rcx,0x10(%r8)")

    def test_a_slot_no_callee_was_handed_is_kept(self):
        for before in ("", "lea 0x18(%rsp),%rdi\ncall @fn_skip"):
            for write in self.UNNAMED:
                with self.subTest(before=before, write=write):
                    self.assertEqual(self.walked(before, write), set())

    def test_a_slot_at_or_above_a_handed_address_is_forgotten(self):
        for before in ("lea 0x10(%rsp),%rdi\ncall @fn_skip", "mov %rsp,%rdi\ncall @fn_skip"):
            for write in self.UNNAMED:
                with self.subTest(before=before, write=write):
                    self.assertIn(ADDRESS, self.walked(before, write))

    def test_an_indexed_write_into_the_stack_forgets_it(self):
        self.assertIn(ADDRESS, self.walked("", "mov %rcx,(%rsp,%r9,1)"))



class StackArguments(Case):
    """A stack address handed to a skipped callee on the stack is handed out as one in a register is."""

    # The address of the slot at 0x60 goes out as the first stack argument, to a callee that
    # receives no RID and no pointer that leads to it.
    HANDS = """
        mov %rsi,%rbx
        mov $0x0,%esi
        sub $0x100,%rsp
        lea 0x60(%rsp),%rax
        mov %rax,(%rsp)
        mov $0x0,%eax
        {call}
        {after}
        ret
        fn_reads:
        mov 0x8(%rsp),%rax
        ret
        fn_ignores:
        mov $0x0,%eax
        ret"""

    def put(self, call: str, after: str = "mov %rbx,0x60(%rsp)") -> set[str]:
        return reasons(walk(self.HANDS.replace("{call}", call).replace("{after}", after), keeps=True))

    def test_the_slot_may_not_take_the_rid(self):
        for name, call in (("read", "call @fn_reads"), ("unresolved", "call *%r9"),
                           ("through an object", "call *0x10(%r9)")):
            with self.subTest(name):
                self.assertIn("the RID is put where a skipped callee was handed the address", self.put(call))

    def test_a_slot_the_callee_takes_no_argument_from_stays_private(self):
        self.assertEqual(self.put("call @fn_ignores"), set())

    def test_an_address_far_up_the_stack_arguments_is_handed_out_too(self):
        text = self.HANDS.replace("mov %rax,(%rsp)", "mov %rax,0x40(%rsp)").replace(
            "mov 0x8(%rsp),%rax", "mov 0x48(%rsp),%rax")
        for name, call in (("read", "call @fn_reads"), ("unresolved", "call *%r9")):
            with self.subTest(name):
                found = walk(text.replace("{call}", call).replace("{after}", "mov %rbx,0x60(%rsp)"), keeps=True)
                self.assertIn("the RID is put where a skipped callee was handed the address", reasons(found))

    def test_a_write_without_a_name_forgets_what_lies_there(self):
        after = """
            movq $0x1,0x70(%rsp)
            mov %rcx,(%r9,%r10,1)
            cmpq $0x1,0x70(%rsp)
            je @done
            mov %rbx,%rax
            """ + INDEX_USE + """
            done:"""
        self.assertIn(ADDRESS, self.put("call @fn_reads", after))
        self.assertNotIn(ADDRESS, self.put("call @fn_ignores", after))

class ScalarCompare(Case):
    """A scalar float comparison reads 4 or 8 bytes of memory, whatever the register holds."""

    def compared(self, mnemonic: str, offset: int) -> set:
        return walk(f"mov %rsi,0x10(%rdi)\n{mnemonic} {offset:#x}(%rdi),%xmm0\nret").problems

    def test_the_bytes_before_the_rid_are_not_it(self):
        for mnemonic, offset in (("comiss", 0xC), ("ucomiss", 0xC), ("comisd", 0x8), ("ucomisd", 0x8),
                                 ("comiss", 0x18), ("comisd", 0x18)):
            with self.subTest(mnemonic=mnemonic, offset=offset):
                self.assertEqual(self.compared(mnemonic, offset), set())

    def test_a_comparison_that_reads_into_the_rid_fails(self):
        for mnemonic, offset in (("comiss", 0x10), ("ucomiss", 0x14), ("comisd", 0xC), ("ucomisd", 0x10)):
            with self.subTest(mnemonic=mnemonic, offset=offset):
                self.assertNotEqual(self.compared(mnemonic, offset), set())


class VectorFlags(Case):
    """A vector instruction leaves the flags of the comparison before it."""

    ORDER = "undecided order comparison of the RID"

    def reasons_of(self, compare: str, between: str) -> set[str]:
        return reasons(walk(f"movd %esi,%xmm3\n{compare}\n{between}\njbe @done\ndone:\nret"))

    def test_the_rid_in_a_vector_register_is_no_comparison(self):
        for between in ("xorps %xmm4,%xmm3", "por %xmm4,%xmm3"):
            with self.subTest(between):
                self.assertEqual(self.reasons_of("cmp %rcx,%rdx", between), set())

    def test_an_order_comparison_of_the_rid_is_still_reported_after_one(self):
        for between in ("xorps %xmm4,%xmm5", "addss %xmm4,%xmm5", "xorps %xmm4,%xmm3"):
            with self.subTest(between):
                self.assertIn(self.ORDER, self.reasons_of("cmp %rdx,%rsi", between))

    def test_an_integer_instruction_still_sets_them(self):
        self.assertIn(self.ORDER, self.reasons_of("cmp %rcx,%rdx", "xor %ecx,%esi"))


class Widened(Case):
    """A long loop forgets values without the RID, not what a method's argument points at."""

    def walked(self, move: str) -> set[str]:
        """%rbx takes the argument's pointer, or `move` gives it another; the load after a loop
        that is widened is used as an index."""
        binary = Listing(f"""
            mov %rsi,0x10(%r10)
            {move}
            mov $0x0,%rcx
            loop:
            add $0x1,%rcx
            cmp $0x40,%rcx
            jne @loop
            mov 0x8(%rbx),%rax
            {INDEX_USE}
            ret""")
        seed = {"rsi": rid_walk.RID, "rdx": ("P", ("arg", "rdx"), 0)}
        return reasons(rid_walk.Walk(binary, keeps=True).run(START, seed))

    def test_an_argument_pointer_is_kept(self):
        self.assertEqual(self.walked("mov %rdx,%rbx"), set())

    def test_any_other_pointer_may_still_be_the_rid_s_place(self):
        self.assertIn(ADDRESS, self.walked("mov %r11,%rbx"))


class LibraryArguments(Case):
    """A library function is given the registers of its signature, and writes through no other."""

    def walked(self, register: str, name: str) -> set[str]:
        """The frame holds 1; a stack address is left in `register` across a call of `name`; a
        frame that still holds 1 leads away from the use of the RID as an index."""
        listing = Listing(f"""
            mov %rsi,%rbx
            mov $0x0,%rsi
            sub $0x20,%rsp
            movq $0x1,(%rsp)
            mov %rsp,{register}
            call 900000 <{name}>
            cmpq $0x1,(%rsp)
            je @done
            mov %rbx,%rax
            {INDEX_USE}
            done:
            add $0x20,%rsp
            ret""")
        listing.image = PltImage()
        return reasons(rid_walk.Walk(listing).run(START, {"rsi": rid_walk.RID}))

    def test_a_register_the_function_does_not_take_hands_nothing_out(self):
        for register, name in (("%rsi", "pthread_mutex_lock"), ("%r9", "pthread_mutex_unlock"),
                               ("%rdx", "pthread_cond_wait")):
            with self.subTest(name=name, register=register):
                self.assertEqual(self.walked(register, name), set())

    def test_one_it_takes_does(self):
        for register, name in (("%rdi", "pthread_mutex_lock"), ("%rsi", "pthread_cond_wait"),
                               ("%r9", "some_function")):
            with self.subTest(name=name, register=register):
                self.assertIn(ADDRESS, self.walked(register, name))


class QueuedVariant(Case):
    """A command's Variant is built NIL and then given the RID: the command reads it as a RID."""

    def walks(self, types: str, value: int = 0x30) -> set[str]:
        """The command uses the value at `value` as an index unless the type word at 0x28 is 23."""
        binary = Listing(f"""
            add %rcx,%rdi
            movq $0x9000,(%rdi)
            movq $0x1,0x10(%rdi)
            movq $0x1,0x18(%rdi)
            movl $0x0,0x28(%rdi)
            movq $0x0,0x30(%rdi)
            {types}
            mov %rsi,{value:#x}(%rdi)
            ret
            fn_run:
            cmpl $0x17,0x28(%rdi)
            je @done
            mov {value:#x}(%rdi),%rax
            {INDEX_USE}
            done:
            ret""")
        binary.image = Tables(binary.starts[1])
        walks = rid_walk.walk_call(binary, {}, START, {"rsi": rid_walk.RID}, keeps=True)
        self.assertEqual([kind for kind, _walk in walks], ["call", "queued"])
        return reasons(walks[1][1])

    def test_the_type_it_was_given_is_the_commands(self):
        self.assertEqual(self.walks("movl $0x17,0x28(%rdi)"), set())

    def test_any_other_pair_of_types_stays_unknown(self):
        for types in ("movl $0x4,0x28(%rdi)", "movl $0x17,0x28(%rdi)\nmovl $0x4,0x28(%rdi)"):
            with self.subTest(types):
                self.assertIn(ADDRESS, self.walks(types))

    def test_a_23_without_the_rid_beside_it_stays_unknown(self):
        self.assertIn(ADDRESS, self.walks("movl $0x17,0x28(%rdi)", value=0x40))


class QueuedFields(Case):
    """A command reads a field of its block as the constant the call stored there only where no
    other store overlaps it."""

    def walks(self, stores: str, tested: str) -> set[str]:
        """The command uses the RID at 0x28 as an index unless `tested` is 0."""
        binary = Listing(f"""
            add %rcx,%rdi
            movq $0x9000,(%rdi)
            movq $0x1,0x10(%rdi)
            movq $0x1,0x18(%rdi)
            mov %rsi,0x28(%rdi)
            {stores}
            ret
            fn_run:
            {tested}
            je @done
            mov 0x28(%rdi),%rax
            {INDEX_USE}
            done:
            ret""")
        binary.image = Tables(binary.starts[1])
        walks = rid_walk.walk_call(binary, {}, START, {"rsi": rid_walk.RID}, keeps=True)
        self.assertEqual([kind for kind, _walk in walks], ["call", "queued"])
        return reasons(walks[1][1])

    def test_a_constant_stored_once_is_read(self):
        self.assertEqual(self.walks("movq $0x0,0x30(%rdi)", "cmpq $0x0,0x30(%rdi)"), set())
        self.assertEqual(self.walks("movl $0x0,0x30(%rdi)", "cmpl $0x0,0x30(%rdi)"), set())

    def test_an_unknown_value_stored_over_it_leaves_it_unknown(self):
        unknown = "movq $0x0,0x30(%rdi)\nmov (%r11),%rax\nmov %rax,0x30(%rdi)"
        self.assertIn(ADDRESS, self.walks(unknown, "cmpq $0x0,0x30(%rdi)"))
        half = "movq $0x0,0x30(%rdi)\nmov (%r11),%eax\nmov %eax,0x34(%rdi)"
        self.assertIn(ADDRESS, self.walks(half, "cmpl $0x0,0x34(%rdi)"))

    def test_the_order_of_stores_is_not_kept_across_paths(self):
        # One path may store the constant and another the unknown value, so this is refused too.
        first = "mov (%r11),%rax\nmov %rax,0x30(%rdi)\nmovq $0x0,0x30(%rdi)"
        self.assertIn(ADDRESS, self.walks(first, "cmpq $0x0,0x30(%rdi)"))

    def test_a_narrow_constant_is_not_widened_over_what_follows_it(self):
        pair = "movl $0x1,0x30(%rdi)\nmov (%r8),%eax\nmov %eax,0x34(%rdi)"
        self.assertIn(ADDRESS, self.walks(pair, "cmpl $0x0,0x34(%rdi)"))
        self.assertIn(ADDRESS, self.walks("movl $0x0,0x30(%rdi)", "cmpq $0x0,0x30(%rdi)"))


class Limits(Case):
    """Only a comparison tied to an RID owner's lookup is taken for the owner's limit."""

    def test_an_owner_lookup_is_left_at_its_limit(self):
        found = walk(lookup())
        self.assertEqual(found.problems, set())
        self.assertEqual({offset for _pc, _obj, offset in found.guards}, {0x1C})

    def test_a_field_that_is_no_limit_is_taken_both_ways(self):
        found = walk("""
            mov %esi,%eax
            cmp 0x10(%rdi),%eax
            jae @out
            mov (%rdx,%rax,8),%r8
            out:
            ret""")
        self.assertIn(ADDRESS, reasons(found))
        self.assertEqual(found.guards, set())
        self.assertTrue(found.untied)

    def test_a_lookup_with_another_divisor_does_not_tie_it(self):
        self.assertIn(ADDRESS, reasons(walk(lookup(per_chunk=0x20))))

    def test_a_lookup_without_the_chunks_does_not_tie_it(self):
        self.assertIn(ADDRESS, reasons(walk(lookup(chunks=0x10))))

    def test_control_an_undecided_comparison_uses_the_rid_as_an_address(self):
        found = walk(lookup(), blind=True)
        self.assertEqual(reasons(found), {ADDRESS})


class Fails(Case):
    """What the walk does not model is a failure, not a pass."""

    def test_an_unmodelled_instruction(self):
        found = walk("""
            vpbroadcastq %xmm0,%ymm1
            ret""")
        self.assertIn("instruction the walk does not model", reasons(found))

    def test_an_indirect_jump_it_cannot_follow(self):
        found = walk("""
            sub $0x8,%rsp
            jmp *%rcx""")
        self.assertIn("jump the walk cannot follow", reasons(found))

    def test_a_flag_a_callee_may_write_decides_nothing(self):
        # The callee gets the address of a zero flag on the stack; after it the flag is unknown.
        found = walk("""
            mov %rsi,%rbx
            movq $0x0,(%rsp)
            mov %rsp,%rdi
            xor %esi,%esi
            call @fn_write
            cmpq $0x0,(%rsp)
            jne @use
            ret
            use:
            mov %rbx,%rax
            mov (%rdx,%rax,8),%r8
            ret
            fn_write:
            ret""")
        self.assertIn(ADDRESS, reasons(found))


# A function that stores a new object in the global at 0x5000, or on its other path does `other`.
INIT = """
    call @fn_new
    test %edi,%edi
    je @other
    mov %rax,0x5000
    ret
    other:
    {other}
    ret
    fn_new:
    ret"""


class GlobalObjects(unittest.TestCase):
    """A global the trace cannot name is left out, never guessed."""

    def held(self, other: str, before: str = ""):
        trace = rid_globals.Trace(Listing(before + INIT.format(other=other)))
        trace.run(START, rid_walk.State())
        return trace.object_at(0x5000)

    def test_one_new_object_is_named(self):
        self.assertEqual(self.held("mov %rax,0x5000")[0], "U")
        self.assertEqual(self.held("nop", before="movq $0x0,0x5000\n")[0], "U")

    def test_two_objects_are_none(self):
        self.assertIsNone(self.held("call @fn_new\n mov %rax,0x5000"))

    def test_an_object_on_one_path_only_and_an_unnamed_value_on_another(self):
        for other in ("mov %rdx,0x5000", "mov 0x6000,%rax\n mov %rax,0x5000", "movq $0x1,0x5000"):
            with self.subTest(other=other):
                self.assertIsNone(self.held(other))

    def test_a_field_takes_the_same_rule(self):
        trace = rid_globals.Trace(Listing("""
            mov %rax,0x8(%rdi)
            ret"""))
        state = rid_walk.State()
        state.r = {"rdi": ("U", "holder"), "rax": ("U", "member")}
        trace.run(START, state)
        self.assertEqual(trace.fields[("U", "holder"), 8], {("U", "member")})
        state.r["rax"] = None
        trace.run(START, state)
        self.assertEqual(len(trace.fields[("U", "holder"), 8]), 2)


# Where the made-up constructors keep max_alloc, and an owner of that shape which may not
# go without a limit and one which may.
MAX_ALLOC = 0x2C
TEXTURES = "N13RendererDummy14TextureStorageE"
OCCLUDERS = "20RaycastOcclusionCull"


def stores(elements="$0x1000", max_alloc="$0x0", count="$0x0", chunks="$0x41", after: str = "",
           at: int = MAX_ALLOC) -> list:
    """What a constructor stores into its object, given each field's source (None: not stored)."""
    lines = [f"movl {source},{at - 4 + 4 * index:#x}(%rdi)"
             for index, source in enumerate((elements, max_alloc, count, chunks)) if source]
    trace = rid_globals.Trace(Listing("\n".join([*lines, after, "ret"])))
    state = rid_walk.State()
    state.r["rdi"] = ("U", "holder")
    trace.run(START, state)
    return trace.walk.stores.get(("U", "holder"), [])


FIELDS = "\n".join(f"movl {source},{MAX_ALLOC - 4 + 4 * index:#x}(%rdi)"
                   for index, source in enumerate(("$0x1000", "$0x0", "$0x0", "$0x41")))
THREE = "\n".join(FIELDS.splitlines()[:3])
CHUNKS = f"{MAX_ALLOC + 8:#x}(%rdi)"


def traced(text: str) -> tuple:
    """(trace, stores into the holder) after `text` runs with the holder in %rdi."""
    trace = rid_globals.Trace(Listing(text))
    state = rid_walk.State()
    state.r["rdi"] = ("U", "holder")
    trace.run(START, state)
    return trace, trace.walk.stores.get(("U", "holder"), [])


class Constructed(unittest.TestCase):
    def assert_fails(self, why: str, text: str) -> None:
        with self.assertRaisesRegex(CalibrationError, "cannot be read.*" + why):
            rid_owners.judge([(TEXTURES, "", MAX_ALLOC, [traced(text)[1]])])

    def assert_limited(self, text: str) -> None:
        self.assertEqual(rid_owners.judge([(TEXTURES, "", MAX_ALLOC, [traced(text)[1]])]), (1, []))


class Joins(Constructed):
    """Where paths meet, only what they agree on is kept."""

    # chunk_limit is what %eax holds where the paths meet again.
    SHARED = """
        {three}
        mov $0x41,%eax
        test %esi,%esi
        je @other
        jmp @common
        other:
        {other}
        common:
        mov %eax,{chunks}
        ret"""

    def shared(self, other: str) -> str:
        return self.SHARED.format(three=THREE, other=other, chunks=CHUNKS)

    def test_two_values_at_one_store(self):
        self.assert_fails("a value not read", self.shared("xor %eax,%eax"))
        self.assert_limited(self.shared("mov $0x41,%eax"))
        self.assert_limited(self.shared("nop"))

    def test_a_field_stored_on_one_path_only(self):
        self.assert_fails("a value not read", f"""
            {THREE}
            test %esi,%esi
            je @done
            movl $0x41,{CHUNKS}
            done:
            ret""")

    def test_what_a_function_leaves_on_each_return(self):
        self.assert_fails("a value not read|or with two", f"""
            {THREE}
            test %esi,%esi
            je @other
            movl $0x41,{CHUNKS}
            ret
            other:
            movl $0x0,{CHUNKS}
            ret""")

    def test_a_path_that_never_made_the_object_says_nothing_about_it(self):
        made = """
            mov %rdi,%rbx
            test %esi,%esi
            je @done
            call @fn_new
            mov %rax,0x5000
            mov %rax,%rdi
            {store}
            done:
            ret
            fn_new:
            ret"""

        def stores_of(store: str) -> list:
            trace = rid_globals.Trace(Listing(made.format(store=store)))
            state = rid_walk.State()
            state.r["rdi"] = ("U", "server")
            trace.run(START, state)
            return trace.walk.stores.get(trace.object_at(0x5000), [])

        self.assertEqual(rid_owners.judge([(TEXTURES, "", MAX_ALLOC, [stores_of(FIELDS)])]), (1, []))
        # Once made, the two ways through it have to agree.
        maybe = f"{THREE}\ntest %edx,%edx\nje @done\nmovl $0x41,{CHUNKS}"
        with self.assertRaisesRegex(CalibrationError, "a value not read"):
            rid_owners.judge([(TEXTURES, "", MAX_ALLOC, [stores_of(maybe)])])

    def test_a_string_store_of_a_counted_length(self):
        def filled(count: int) -> str:
            return f"{FIELDS}\nmov %rdi,%rbx\nxor %eax,%eax\nmov ${count:#x},%ecx\nlea 0x0(%rbx),%rdi\n" \
                "stos %eax,%es:(%rdi)\nret"

        # Ten elements of four bytes end at 0x28, where the owner starts; an eleventh reaches it.
        self.assert_limited(filled((MAX_ALLOC - 4) // 4))
        self.assert_fails("a value not read", filled((MAX_ALLOC - 4) // 4 + 1))

    # fn_two returns one new object or another; fn_one returns the same one on both paths.
    CALLERS = """
        call @{callee}
        mov %rax,0x5000
        ret
        fn_two:
        test %esi,%esi
        je @second
        call @fn_new
        ret
        second:
        call @fn_new
        ret
        fn_one:
        call @fn_new
        test %esi,%esi
        je @null
        ret
        null:
        xor %eax,%eax
        ret
        fn_new:
        ret"""

    def held(self, text: str):
        trace = rid_globals.Trace(Listing(text))
        state = rid_walk.State()
        state.r["rdi"] = ("U", "server")
        trace.run(START, state)
        return trace.object_at(0x5000)

    def test_two_objects_at_one_store(self):
        self.assertIsNone(self.held("""
            test %esi,%esi
            je @other
            call @fn_new
            jmp @common
            other:
            call @fn_new
            common:
            mov %rax,0x5000
            ret
            fn_new:
            ret"""))

    def test_two_objects_from_two_returns(self):
        self.assertIsNone(self.held(self.CALLERS.format(callee="fn_two")))
        # One object and null is that object.
        self.assertEqual(self.held(self.CALLERS.format(callee="fn_one"))[0], "U")

    def test_an_object_made_in_a_helper_is_named_by_each_call(self):
        trace = rid_globals.Trace(Listing("""
            mov %rdi,%rbx
            call @fn_make
            mov %rax,0x5000
            mov %rbx,%rdi
            call @fn_make
            mov %rax,0x6000
            ret
            fn_make:
            call @fn_new
            ret
            fn_new:
            ret"""))
        state = rid_walk.State()
        state.r["rdi"] = ("U", "server")
        trace.run(START, state)
        self.assertEqual({trace.object_at(at)[0] for at in (0x5000, 0x6000)}, {"U"})
        self.assertNotEqual(trace.object_at(0x5000), trace.object_at(0x6000))

    def test_a_loop_settles(self):
        self.assert_limited(f"""
            {FIELDS}
            xor %eax,%eax
            again:
            add $0x1,%rax
            cmp $0x8,%rax
            jne @again
            ret""")

    def test_a_trace_out_of_budget_fails(self):
        with mock.patch.object(rid_globals, "BUDGET", 3), \
                self.assertRaisesRegex(CalibrationError, "ran out of budget"):
            traced(FIELDS + "\nret")


class Unread(Constructed):
    """An instruction the trace does not model leaves unknown what it could write."""

    def after(self, instruction: str) -> str:
        return f"{FIELDS}\n{instruction}\nret"

    def test_an_unmodelled_store_over_the_fields(self):
        self.assert_fails("a value not read", self.after(f"vmovdqu %xmm1,{MAX_ALLOC - 4:#x}(%rdi)"))

    def test_an_unmodelled_instruction_leaves_no_register(self):
        self.assert_fails("a value not read", f"""
            {THREE}
            mov $0x41,%eax
            crc32 %edx,%eax
            mov %eax,{CHUNKS}
            ret""")

    def test_an_indexed_store_into_the_object(self):
        self.assert_fails("may be overwritten", self.after("movl %eax,(%rdi,%rcx,4)"))

    def test_a_string_store_into_the_object(self):
        self.assert_fails("may be overwritten", self.after(f"stos %rax,%es:(%rdi)"))

    def test_a_destination_that_cannot_be_told(self):
        for instruction in ("vmovdqu %xmm1,(%rax)", "xsave 0x40(%rdi)", "fxsave 0x40(%rdi)", "vzeroupper"):
            with self.subTest(instruction):
                trace, _stores = traced(self.after(instruction))
                self.assertEqual(len(trace.walk.untold), 1, trace.walk.untold)

    def test_no_owner_of_an_init_with_one_can_be_read(self):
        trace, _stores = traced(self.after("vmovdqu %xmm1,(%rax)"))
        trace.fields["U", "server"] = set()
        trace.globals[0x5000] = {("U", "holder")}
        derived = rid_globals.Globals({}, None, [], trace, [])
        with self.assertRaisesRegex(CalibrationError, "cannot be read.*may be overwritten"):
            rid_owners.judge(rid_owners.find(None, derived, {(0, ("F", "global", 0x5000, 64), MAX_ALLOC)}))

    def constructed(self, instruction: str) -> list:
        """rid_owners.constructed() of a constructor that stores the fields, then `instruction`."""
        point = 0x77000
        binary = Listing(f"movq ${point:#x},(%rdi)\n{self.after(instruction)}")
        binary.listing = types.SimpleNamespace(references=lambda _address: [START])
        with mock.patch.object(rid_globals.Trace, "is_vtable", lambda _self, address: address == point):
            return rid_owners.constructed(binary, point)

    def test_a_subclass_constructor_takes_the_same_rule(self):
        owner = lambda objects: [(TEXTURES, "", MAX_ALLOC, rid_owners.touching(objects, MAX_ALLOC))]
        self.assertEqual(rid_owners.judge(owner(self.constructed("nop"))), (1, []))
        with self.assertRaisesRegex(CalibrationError, "a value not read"):
            rid_owners.judge(owner(self.constructed(f"vmovdqu %xmm1,{MAX_ALLOC - 4:#x}(%rdi)")))
        with self.assertRaisesRegex(CalibrationError, "cannot tell"):
            self.constructed("vmovdqu %xmm1,(%rax)")


class Holders(unittest.TestCase):
    """Each object that holds an owner is judged by itself."""

    def judge(self, *chunks: str | None) -> tuple:
        """Objects of one class in globals 0x5000, 0x6000, ...: each with its chunk_limit (None: it
        is not constructed)."""
        lines = []
        for index, limit in enumerate(chunks):
            lines += ["mov %rbx,%rdi", "call @fn_new", f"mov %rax,{0x5000 + 0x1000 * index:#x}"]
            if limit:
                lines += ["mov %rax,%rdi", *FIELDS.replace("$0x41", limit).splitlines()]
        trace = rid_globals.Trace(Listing("\n".join([*lines, "ret", "fn_new:", "ret"])))
        state = rid_walk.State()
        state.r["rbx"] = ("U", "server")
        trace.run(START, state)
        derived = rid_globals.Globals({}, None, [], trace, [])
        compared = {(0, ("F", "global", 0x5000 + 0x1000 * index, 64), MAX_ALLOC) for index in range(len(chunks))}
        with mock.patch.object(rid_owners, "class_name", return_value=TEXTURES):
            return rid_owners.judge(rid_owners.find(Listing("ret"), derived, compared))

    def test_two_objects_of_one_class(self):
        self.assertEqual(self.judge("$0x41", "$0x41"), (2, []))
        for pair in (("$0x0", "$0x41"), ("$0x41", "$0x0")):
            with self.subTest(pair), self.assertRaisesRegex(CalibrationError, "no coded limit"):
                self.judge(*pair)

    def test_one_with_no_construction(self):
        for pair in ((None, "$0x41"), ("$0x41", None)):
            with self.subTest(pair), self.assertRaisesRegex(CalibrationError, "no construction found"):
                self.judge(*pair)


class StackRid(Case):
    """The RID itself as a stack argument. Every byte of it counts, at any distance from the stack
    pointer."""

    def found(self, caller: str, callee: str, end: str = "ret", **options) -> set[str]:
        return reasons(walk(f"""
            {caller}
            xor %esi,%esi
            call @fn_cal
            ret
        fn_cal:
            {callee}
            {INDEX_USE}
            {end}
        """, **options))

    def test_the_high_word_is_read(self):
        self.assertEqual(self.found("push %rsi", "mov 0xc(%rsp),%eax"), {ADDRESS})

    def test_a_call_that_does_not_return_reads_it(self):
        self.assertEqual(self.found("push %rsi", "mov 0x8(%rsp),%eax", "ud2"),
                         {"a call that does not return receives the RID"})

    def test_far_above_the_stack_pointer_it_is_read(self):
        caller = "sub $0x48,%rsp\nmov %rsi,0x40(%rsp)"
        self.assertEqual(self.found(caller, "mov 0x48(%rsp),%eax"), {ADDRESS})

    def test_an_address_in_the_argument_area_reads_what_is_above_it(self):
        cases = {
            "a lea of an argument": "lea 0x8(%rsp),%rcx\nmov 0x18(%rcx),%eax",
            "a lea of the return address": "lea (%rsp),%rcx\nmov 0x20(%rcx),%eax",
            "a copy of the stack pointer before a call": "mov %rsp,%rdi\ncall @fn_free",
            "the stack pointer added to": "mov $0x0,%ecx\nadd %rsp,%rcx\nmov 0x20(%rcx),%eax",
        }
        for name, callee in cases.items():
            with self.subTest(name):
                found = walk(f"""
                    sub $0x28,%rsp
                    mov %rsi,0x18(%rsp)
                    xor %esi,%esi
                    call @fn_cal
                    ret
                fn_cal:
                    {callee}
                    ret
                fn_free:
                    ret
                """)
                self.assertEqual(len(found.entered), 2)

    def test_the_address_of_an_argument_is_followed_to_it(self):
        caller = "sub $0x28,%rsp\nmov %rsi,0x18(%rsp)"
        self.assertEqual(self.found(caller, "lea 0x8(%rsp),%rcx\nmov 0x18(%rcx),%eax"), {ADDRESS})

    def test_a_virtual_tail_call_reads_it_where_it_is(self):
        # At a jump the stack pointer is still at the return address: the first stack argument is 8
        # above it. The callee reads 16 bytes from the return address up.
        binary = Listing(f"""
            mov %rsi,0x8(%rsp)
            xor %esi,%esi
            mov (%rdi),%rax
            jmp *(%rax)
        fn_cal:
            movups (%rsp),%xmm0
            movhlps %xmm0,%xmm1
            movq %xmm1,%rax
            {INDEX_USE}
            ret
        """)
        found = rid_walk.Walk(binary, vtables={("this",): [binary.starts[1]]}).run(START, {"rsi": rid_walk.RID})
        self.assertEqual(reasons(found), {ADDRESS})

    def test_a_frame_further_out_holds_no_argument(self):
        # The arguments of a call are in its caller's frame: the outer one's spill is not among them.
        found = walk("""
            sub $0x48,%rsp
            mov %rsi,0x40(%rsp)
            call @fn_mid
            ret
        fn_mid:
            mov %rsi,%rbx
            xor %esi,%esi
            sub $0x8,%rsp
            call *%r9
            add $0x8,%rsp
            ret
        """)
        self.assertEqual((len(found.entered), reasons(found)), (2, set()))

    def test_a_tail_call_has_its_arguments_one_frame_further_out(self):
        binary = Listing(f"""
            sub $0x18,%rsp
            mov %rsi,(%rsp)
            xor %esi,%esi
            call @fn_mid
            ret
        fn_mid:
            mov (%rdi),%rax
            jmp *(%rax)
        fn_cal:
            mov 0x8(%rsp),%rax
            {INDEX_USE}
            ret
        """)
        found = rid_walk.Walk(binary, vtables={("this",): [binary.starts[2]]}).run(START, {"rsi": rid_walk.RID})
        self.assertEqual(reasons(found), {ADDRESS})

    def test_a_library_function_that_is_not_listed_is_given_it(self):
        def call(line: str) -> set[str]:
            listing = Listing(f"push %rsi\nxor %esi,%esi\n{line}\nret")
            listing.image = PltImage()
            return reasons(rid_walk.Walk(listing).run(START, {"rsi": rid_walk.RID}))

        given = {"library call receives the RID"}
        self.assertEqual(call(f"call {PltImage.PLT:x} <not_listed>"), given)
        self.assertEqual(call(f"jmp {PltImage.PLT:x} <not_listed>"), set())  # the return address is the push
        self.assertEqual(call(f"call {PltImage.PLT:x} <free>"), set())

    def test_a_callee_that_passes_it_on_to_an_unlisted_library_function_reads_it(self):
        listing = Listing(f"""
            push %rsi
            xor %esi,%esi
            call @fn_cal
            ret
        fn_cal:
            jmp {PltImage.PLT:x} <not_listed>
        """)
        listing.image = PltImage()
        found = rid_walk.Walk(listing).run(START, {"rsi": rid_walk.RID})
        self.assertEqual(reasons(found), {"library call receives the RID"})


class NoReturn(Case):
    """A helper that never returns takes only the registers it can still read. The RID stays in
    %rsi across the call."""

    CALLED = "a call that does not return receives the RID"

    def helper(self, body: str, rest: str = "") -> set[str]:
        return reasons(walk(f"""
            test %rdi,%rdi
            je @out
            call @fn_throw
        out:
            ret
        fn_throw:
            {body}
            ud2
            {rest}
        """))

    def test_a_leftover_register_is_no_argument(self):
        cases = {
            "it reads another one": "mov %edi,%ebx",
            "it writes the register first": "mov $0x1,%esi\ncall *%rax",
            "it zeroes the register first": "xor %esi,%esi\ncall *%rax",
            "a callee writes it before the use": "call @fn_new\nmov %rsi,(%rdi)\ncall *%rax",
        }
        for name, body in cases.items():
            with self.subTest(name):
                self.assertEqual(self.helper(body, "fn_new:\nmov %edi,%esi\nret"), set())

    def test_a_register_the_helper_can_read_still_counts(self):
        cases = {
            "read": ("mov %rsi,%rbx", ""),
            "address": ("mov (%rax,%rsi,8),%rbx", ""),
            "partial write": ("mov $0x1,%sil\ncall *%rax", ""),
            "unresolved call": ("mov %edi,%ebx\ncall *%rax", ""),
            "read by a callee": ("call @fn_log", "fn_log:\nmov %rsi,%rax\nret"),
            # GCC keeps a value across a call to a function that never writes its register.
            "kept over a call": ("call @fn_new\nmov %rsi,%rbx", "fn_new:\nmov %edi,%eax\nret"),
            "one branch": ("test %edi,%edi\nje @skip\nmov $0x1,%esi\nskip:\nmov %rsi,%rbx", ""),
            "string instruction": ("movsb %ds:(%rsi),%es:(%rdi)", ""),
            "unknown instruction": ("syscall", ""),
        }
        for name, (body, rest) in cases.items():
            with self.subTest(name):
                self.assertEqual(self.helper(body, rest), {self.CALLED})

    def test_a_library_function_takes_its_signature(self):
        def call(name: str, moves: str = "") -> set[str]:
            listing = Listing(f"{moves}\ncall {PltImage.PLT:x} <{name}>\nret")
            listing.image = PltImage()
            return reasons(rid_walk.Walk(listing).run(START, {"rsi": rid_walk.RID}))

        for name in ("abort", "exit", "__cxa_rethrow"):
            with self.subTest(name):
                self.assertEqual(call(name), set())
        for name, moves in (("__cxa_throw", ""), ("__assert_fail", ""), ("not_listed", ""),
                            ("exit", "mov %rsi,%rdi")):
            with self.subTest(name):
                self.assertEqual(call(name, moves), {"library call receives the RID"})


class ScannedConstants(Case):
    """A branch of the argument scan is decided only from a constant the tested register holds."""

    def found(self, setup: str, tested: str, jump: str = "jne") -> set[str]:
        return reasons(walk(f"""
            mov %rsi,%rbx
            call @fn_use
            ret
        fn_use:
            {setup}
            test {tested},{tested}
            {jump} @use
            ret
        use:
            mov %esi,%eax
            {INDEX_USE}
            ret
        """))

    def test_the_constant_is_cut_to_the_width_tested(self):
        # The low half of this is 0, the whole is not.
        self.assertEqual(self.found("movabs $0x100000000,%rax", "%eax", "je"), {ADDRESS})
        self.assertEqual(self.found("movabs $0x100000000,%rax", "%rax", "je"), set())

    def test_one_operand_imul_writes_rax_and_rdx(self):
        for name, setup, tested in (("rax", "mov $0x0,%eax\nimul %ecx", "%eax"),
                                    ("rdx", "mov $0x0,%edx\nimul %ecx", "%edx")):
            with self.subTest(name):
                self.assertEqual(self.found(setup, tested), {ADDRESS})


class ColdCalls(unittest.TestCase):
    """A helper's failed assertion, on a path that never returns, overwrites nothing its caller
    can see afterwards."""

    def reasons_after(self, cold: str) -> set[str]:
        listing = Listing(f"""
            mov %rsi,%rbx
            xor %esi,%esi
            mov %rbx,%rsi
            call @fn_outer
            ret
        fn_outer:
            call @fn_assert
            mov %esi,%eax
            {INDEX_USE}
            ret
        fn_assert:
            test %edi,%edi
            jne @ok
            {cold}
        ok:
            ret
        fn_fails:
            ud2
        """)
        listing.image = PltImage()
        return reasons(rid_walk.Walk(listing).run(START, {"rsi": rid_walk.RID}))

    def test_a_call_that_never_returns_overwrites_nothing(self):
        for name, cold in (("a library one", f"call {PltImage.PLT:x} <abort>"),
                           ("a jump to it", f"jmp {PltImage.PLT:x} <__stack_chk_fail>"),
                           # What lies behind a call that never returns is not reached.
                           ("the engine's own", "call @fn_fails\nmov $0x1,%esi\nret")):
            with self.subTest(name):
                self.assertEqual(self.reasons_after(cold), {ADDRESS})


class LiveRid(Case):
    """Instructions that leave a RID where it was, or make an address of it."""

    def used(self, body: str, at: str = "%eax") -> set[str]:
        return reasons(walk(f"""
            {body}
            mov {at},%eax
            {INDEX_USE}
            ret
        """))

    def test_the_time_stamp_and_identification_instructions_write_only_their_registers(self):
        for name, at in (("rdtsc", "%ecx"), ("rdtsc", "%ebx"), ("rdtscp", "%ebx")):
            with self.subTest(name, at=at):
                register = "%rcx" if at == "%ecx" else "%rbx"
                self.assertEqual(self.used(f"mov %rsi,{register}\n{name}", at), {ADDRESS})
        for name, at in (("rdtsc", "%edx"), ("rdtscp", "%ecx"), ("cpuid", "%ebx"), ("cpuid", "%ecx")):
            with self.subTest(name, written=at):
                register = {"%edx": "%rdx", "%ecx": "%rcx", "%ebx": "%rbx"}[at]
                self.assertEqual(self.used(f"mov %rsi,{register}\n{name}", at), set())

    def test_a_scalar_or_floating_subtraction_from_itself_keeps_the_rid(self):
        high = "movq %rsi,%xmm1\nmovlhps %xmm1,%xmm0\n{}\nmovhlps %xmm0,%xmm2\nmovq %xmm2,%rcx"
        for name in ("subsd", "subss", "subps", "subpd"):
            with self.subTest(name):
                self.assertTrue(self.used(high.format(f"{name} %xmm0,%xmm0"), "%ecx"))
        for name in ("pxor", "xorps", "psubq"):
            with self.subTest(name):
                self.assertEqual(self.used(high.format(f"{name} %xmm0,%xmm0"), "%ecx"), set())

    def test_a_pair_exchange_reads_both_halves(self):
        for at in ("0x0", "0x8"):
            with self.subTest(at):
                self.assertTrue(self.used(f"sub $0x18,%rsp\nmov %rsi,{at}(%rsp)\ncmpxchg16b (%rsp)\n"
                                          "add $0x18,%rsp"))

    def test_a_prefetch_from_an_address_made_from_the_rid_fails(self):
        self.assertEqual(reasons(walk("mov %esi,%eax\nprefetcht0 (%rdx,%rax,8)\nret")), {ADDRESS})
        self.assertEqual(reasons(walk("prefetcht0 (%rdi)\nret")), set())

    def test_a_callee_that_starts_with_a_prefetch_of_it_is_given_it(self):
        found = walk("""
            mov %rsi,%rbx
            call @fn_use
            ret
        fn_use:
            prefetcht0 (%rsi)
            ret
        """)
        self.assertEqual(reasons(found), {ADDRESS})


class DeadRegisters(Case):
    """A callee that returns is given only what it can read, too. The RID stays in %rsi."""

    def entered(self, body: str, nested: str = "") -> tuple:
        found = walk(f"""
            mov %rdi,%rbx
            call @fn_flush
            ret
        fn_flush:
            {body}
            ret
        {nested}
        """)
        return len(found.entered) - 1, reasons(found)

    def test_a_callee_that_cannot_read_it_is_not_walked(self):
        # The command the callee queues is its own: the RID was never its argument.
        self.assertEqual(self.entered("mov %edi,%esi\nmov (%rdx,%rax,8),%r8"), (0, set()))

    def test_a_callee_that_reads_it_is_walked(self):
        self.assertEqual(self.entered("mov %esi,%eax\n" + INDEX_USE), (1, {ADDRESS}))

    def test_a_use_behind_a_branch_a_constant_closes_is_none(self):
        body = "mov $0x900,%r12d\ntest %r12,%r12\nje @fn_use\nmov $0x0,%esi"
        self.assertEqual(self.entered(body, f"fn_use:\nmov %esi,%eax\n{INDEX_USE}\nret"), (0, set()))

    def test_a_branch_that_is_not_decided_is_taken_both_ways(self):
        for name, before in {"no constant": "mov %rdi,%r12", "written since": "mov $0x900,%r12d\nmov (%rdi),%r12",
                             "another test": "mov $0x900,%r12d\ntest %rbx,%rbx"}.items():
            body = before + ("" if name == "another test" else "\ntest %r12,%r12") + "\nje @fn_use\nmov $0x0,%esi"
            with self.subTest(name):
                self.assertEqual(self.entered(body, f"fn_use:\nmov %esi,%eax\n{INDEX_USE}\nret")[1], {ADDRESS})

    def test_a_callee_that_hands_it_on_is_walked(self):
        count, found = self.entered("call @fn_use", f"fn_use:\nmov %esi,%eax\n{INDEX_USE}\nret")
        self.assertEqual((count, found), (2, {ADDRESS}))


class Survives(Case):
    """A compiler may keep a value in a volatile register across a callee it knows not to write it
    (-fipa-ra). A register that holds the RID still counts after a call to such a callee."""

    def after(self, before: str, callee: str, use: str = "mov %rsi,%rax\n" + INDEX_USE) -> set[str]:
        return reasons(walk(f"""
            {before}
            call @fn_leaf
            {use}
            ret
        fn_leaf:
            {callee}
        """))

    def test_a_callee_that_never_writes_it_leaves_it(self):
        cases = {
            "argument register": ("", "mov %rsi,%rax\n" + INDEX_USE),
            "xmm register": ("movq %rsi,%xmm3\nxor %esi,%esi", "movq %xmm3,%rax\n" + INDEX_USE),
            "pointer to it": ("mov %rsi,(%rsp)\nlea (%rsp),%r10\nxor %esi,%esi", "mov (%r10),%rax\n" + INDEX_USE),
            "return register": ("mov %rsi,%rax\nxor %esi,%esi", INDEX_USE),
        }
        for name, (before, use) in cases.items():
            with self.subTest(name):
                self.assertEqual(self.after(before, "mov %edi,%ecx\nret", use), {ADDRESS})

    def test_a_walked_callee_leaves_what_it_did_not_write(self):
        # The callee reads %rsi, so it is walked; %rcx it does not touch.
        self.assertEqual(self.after("mov %rsi,%rcx", "mov %esi,%edi\nxor %esi,%esi\nret",
                                    "mov %rcx,%rax\n" + INDEX_USE), {ADDRESS})

    def test_an_instruction_it_does_not_know_is_taken_to_write_nothing(self):
        self.assertEqual(self.after("mov %rsi,%r10\nxor %esi,%esi", "frobnicate %r10\nret",
                                    "mov %r10,%rax\n" + INDEX_USE), {ADDRESS})

    def test_a_callee_that_writes_it_anywhere_ends_it(self):
        # A compiler that knows the callee writes it keeps nothing there.
        cases = {
            "a constant": ("", "mov $0x0,%esi\nret", "mov %rsi,%rax\n" + INDEX_USE),
            "on one path": ("", "test %edi,%edi\nje @skip\nmov $0x0,%esi\nskip:\nret", "mov %rsi,%rax\n" + INDEX_USE),
            "by its callee": ("", "call @fn_zero\nret\nfn_zero:\nxor %esi,%esi\nret", "mov %rsi,%rax\n" + INDEX_USE),
            "it calls what is not known": ("mov %rsi,%r10\nxor %esi,%esi", "call *%rax\nret",
                                           "mov %r10,%rax\n" + INDEX_USE),
            "an xmm register": ("movq %rsi,%xmm3\nxor %esi,%esi", "pxor %xmm3,%xmm3\nret",
                                "movq %xmm3,%rax\n" + INDEX_USE),
            "the return register": ("mov %rsi,%rax\nxor %esi,%esi", "mov %edi,%eax\nret", INDEX_USE),
        }
        for name, (before, callee, use) in cases.items():
            with self.subTest(name):
                self.assertEqual(self.after(before, callee, use), set())

    def test_a_call_that_is_not_read_ends_it(self):
        # No compiler knows what it writes, so none reads the register afterwards.
        self.assertEqual(reasons(walk("""
            mov %rsi,%r10
            xor %esi,%esi
            call *%rax
            mov %r10,%rax
            mov (%rdx,%rax,8),%r8
            ret
        """)), set())


class StackCopies(Case):
    """What a callee makes of its stack pointer, asked directly: does it read its first stack
    argument, the 8 bytes above the return address?"""

    def reads(self, body: str, end: str = "ret") -> bool:
        listing = Listing(f"{body}\n{end}\nfn_free:\nret")
        listing.image = PltImage()
        return rid_walk.Walk(listing).reads_stack(START, 0)

    def check(self, expected: bool, cases: dict) -> None:
        for name, body in cases.items():
            with self.subTest(name):
                self.assertEqual(self.reads(body), expected)

    def test_a_copy_in_a_register_is_followed_to_the_argument(self):
        self.check(True, {
            "lea": "lea 0x8(%rsp),%rcx\nmov (%rcx),%eax",
            "mov and add": "mov %rsp,%rcx\nadd $0x10,%rcx\nmov -0x8(%rcx),%eax",
            "a copy of a copy": "sub $0x20,%rsp\nmov %rsp,%rbx\nmov %rbx,%r12\nmov 0x28(%r12),%rax",
            "a frame pointer": "push %rbp\nmov %rsp,%rbp\nsub $0x20,%rsp\nmov 0x10(%rbp),%rax",
            "a frame pointer made by enter": "enter $0x20,$0x0",
            "back from a frame pointer": "push %rbp\nmov %rsp,%rbp\nsub $0x20,%rsp\nleave\nmov 0x8(%rsp),%rax",
            "kept over a call": "mov %rsp,%r12\ncall *%rax\nmov 0x8(%r12),%rax",
            "the second argument, not the first": "lea 0x10(%rsp),%rcx\nmov -0x8(%rcx),%eax",
        })
        self.check(False, {
            "a local": "sub $0x20,%rsp\nmov %rsp,%rbx\nmov 0x8(%rbx),%rax\nadd $0x20,%rsp",
            "the next argument": "lea 0x10(%rsp),%rcx\nmov (%rcx),%rax",
            "a frame pointer restored": "push %rbp\nmov %rsp,%rbp\nsub $0x20,%rsp\nmov -0x8(%rbp),%rax\n"
                                        "leave",
        })

    def test_a_copy_saved_on_the_stack_is_followed(self):
        saved = "lea 0x8(%rsp),%rcx\nmov %rcx,-0x10(%rsp)\nxor %ecx,%ecx\n"
        self.check(True, {
            "loaded back": saved + "mov -0x10(%rsp),%rdx\nmov (%rdx),%eax",
            "pushed and popped": "lea 0x8(%rsp),%rcx\npush %rcx\nxor %ecx,%ecx\npop %rdx\nmov (%rdx),%eax",
            "read in part": saved + "mov -0x10(%rsp),%edx",
            "read as a vector": saved + "movq -0x10(%rsp),%xmm0",
            "overwritten in part": saved + "movl $0x0,-0x10(%rsp)",
        })
        self.check(False, {
            "a local's": "sub $0x20,%rsp\nmov %rsp,%rcx\nmov %rcx,0x10(%rsp)\nmov 0x10(%rsp),%rdx\n"
                         "mov 0x8(%rdx),%rax\nadd $0x20,%rsp",
            "overwritten": saved + "movq $0x0,-0x10(%rsp)\nmov -0x10(%rsp),%rdx\nmov (%rdx),%eax",
        })

    def test_a_copy_that_meets_another_value_is_followed_or_a_read(self):
        sometimes = "test %rax,%rax\nje @other\nlea 0x8(%rsp),%rcx\njmp @use\nother:\nmov %rbx,%rcx\nuse:\n"
        self.check(True, {
            "one of two paths": sometimes + "mov (%rcx),%eax",
            "a conditional move from it": "mov %rsp,%rax\ncmove %rax,%rcx\nmov 0x8(%rcx),%eax",
            "a conditional move onto it": "mov %rsp,%rcx\ncmove %rbx,%rcx",
            "added to": "add %rsp,%rcx",
            "subtracted from": "sub %rsp,%rcx",
            "scaled": "mov %rsp,%rcx\nmov (%rdx,%rcx,2),%rax",
            "indexed from": "mov %rsp,%rcx\nmov (%rcx,%rdx,8),%rax",
            "scaled into an address": "lea (%rsp,%rcx,8),%rax",
            "aligned": "and $-0x20,%rsp",
            "cut to 32 bits": "mov %esp,%eax",
            "into a vector register": "mov %rsp,%rax\nmovq %rax,%xmm0",
            "a string instruction": "mov %rsp,%rsi\nmovsq %ds:(%rsi),%es:(%rdi)",
            "stored outside the frame": "mov %rsp,%rax\nmov %rax,(%rdi)",
            "stored by a push of memory": "lea 0x8(%rsp),%rax\nmov %rax,-0x8(%rsp)\npush -0x8(%rsp)\n"
                                          "pop (%rdi)",
            "returned": "lea 0x8(%rsp),%rax",
        })

    def test_a_wide_read_that_starts_below_reaches_it(self):
        self.check(True, {
            "16 bytes": "movups -0x1(%rsp),%xmm0",
            "32 bytes": "vmovdqu -0x10(%rsp),%ymm0",
            "64 bytes": "vmovdqu64 -0x30(%rsp),%zmm0",
            "through a copy": "lea -0x30(%rsp),%rcx\nvmovdqu64 (%rcx),%zmm0",
            **{f"{name}, packed": f"{name} (%rsp),%xmm0" for name in ("pmaxsd", "pminsd", "pabsd", "vpabsd")},
            "32 bytes named by a suffix": "vcvtpd2psy -0x10(%rsp),%xmm0",
            "a pair exchanged": "cmpxchg16b (%rsp)",
            "a bit named by a register": "bt %rcx,-0x8(%rsp)",
        })
        self.check(False, {
            "8 bytes that end below": "mov (%rsp),%rax",
            "32 bytes that end below": "vmovdqu -0x18(%rsp),%ymm0",
            "4 bytes that start above": "movd 0x10(%rsp),%xmm0",
            "a pair of 4 bytes that ends below": "cmpxchg8b (%rsp)",
            "a bit named by a constant": "btl $0x3,(%rsp)",
            "8 bytes of a scalar that end below": "maxsd (%rsp),%xmm0",
        })

    def test_a_string_instruction_covers_its_count(self):
        def fill(count: str, at: str = "0x30", then: str = "") -> str:
            return (f"sub $0x48,%rsp\n{count}\nlea {at}(%rsp),%rdi\nstos %rax,%es:(%rdi)\n{then}\n"
                    "add $0x48,%rsp")

        ending_below = "mov $0x3,%ecx"  # 24 bytes from 0x30 end at the return address
        self.check(False, {
            "a local": fill(ending_below),
            "given another value": fill(ending_below, then="mov %rbx,%rdi\ncall @fn_free"),
            "a count kept over others": fill(f"{ending_below}\nmovd %xmm0,%edx\ncmp %rax,%rbx\nrdtsc"),
        })
        self.check(True, {
            "reaching the argument": fill("mov $0x5,%ecx"),
            "a count that is not constant": fill("mov %edx,%ecx"),
            "a count a callee may have changed": fill("mov $0x1,%ecx\ncall *%rax"),
            "a constant into a part of the count": fill("mov $0x100,%ecx\nmov $0x3,%cl"),
            **{f"a count overwritten by {name}": fill(f"{ending_below}\n{name}") for name in (
                "pcmpistri $0x0,%xmm1,%xmm0", "vpcmpestri $0x0,%xmm1,%xmm0", "vmovd %xmm0,%ecx", "cpuid",
                "rdtscp", "xchg %rcx,%rbx", "an_unknown_one")},
            "used where it was left": fill(ending_below, then="movq $0x0,(%rdi)"),
            "handed on where it was left": fill(ending_below, then="call @fn_free"),
            "copied on where it was left": fill(ending_below, then="mov %rdi,%rax"),
            "read from": "lea 0x8(%rsp),%rsi\nmov $0x1,%ecx\nmovsq %ds:(%rsi),%es:(%rdi)",
            "a copy stored": "mov %rsp,%rax\nmov $0x1,%ecx\nstos %rax,%es:(%rdi)",
        })

    def test_an_address_handed_to_a_call(self):
        local = "sub $0x28,%rsp\n"
        self.check(False, {
            "a local in an argument register": local + "mov %rsp,%r12\nmov %r12,%rdi\ncall *%rax\n"
                                               "lea 0x10(%rsp),%rsi\ncall @fn_free\nadd $0x28,%rsp",
            "a branch beside a copy": local + "mov %rsp,%r12\ntest %rax,%rax\nje @on\nmov (%r12),%rax\non:\n"
                                      "add $0x28,%rsp",
            "an argument's address the callee is not given": "lea 0x8(%rsp),%rbx\ncall @fn_free",
            "a library function that takes less": f"mov %rsp,%rsi\ncall {PltImage.PLT:x} <free>",
        })
        self.check(True, {
            "the return address": "mov %rsp,%rdi\ncall *%rax",
            "an argument": local + "lea 0x30(%rsp),%rsi\ncall @fn_free\nadd $0x28,%rsp",
            "above the arguments": local + "lea 0x80(%rsp),%rdi\ncall @fn_free\nadd $0x28,%rsp",
            "saved where a stack argument goes": local + "lea 0x30(%rsp),%rax\nmov %rax,(%rsp)\n"
                                                 "xor %eax,%eax\ncall @fn_free\nadd $0x28,%rsp",
            "at a jump out": "lea 0x8(%rsp),%rdi\nmov (%rsi),%rax\njmp *(%rax)",
        })


class Formats(unittest.TestCase):
    """fprintf takes what its format names."""

    FORMAT = 0x800000

    def call(self, text: str | None, moves: str, section: str = ".rodata") -> set[str]:
        format_at = self.FORMAT

        class Strings(PltImage):
            def section_of(self, address):
                return section if address == format_at else None

            def read_cstring(self, address, _limit):
                return text

        listing = Listing(f"mov $0x{self.FORMAT:x},%esi\n{moves}\ncall {PltImage.PLT:x} <fprintf>\nret")
        listing.image = Strings()
        return reasons(rid_walk.Walk(listing).run(START, {"rbx": rid_walk.RID}))

    SPILL = "push %rbx\nxor %ebx,%ebx"
    GIVEN = {"library call receives the RID"}

    def test_six_conversions_reach_the_stack_and_three_do_not(self):
        self.assertEqual(self.call("%d %d %d %d %d %d", self.SPILL), self.GIVEN)
        self.assertEqual(self.call("%5.2lu 100%% %-s %d", self.SPILL), set())

    def test_a_callee_s_own_call_of_it_is_counted_the_same_way(self):
        def reads(text: str, end: str, moves: str = "") -> bool:
            format_at = self.FORMAT

            class Strings(PltImage):
                def section_of(self, address):
                    return ".rodata" if address == format_at else None

                def read_cstring(self, _address, _limit):
                    return text

            listing = Listing(f"mov $0x{format_at:x},%esi\n{moves}\n{end} {PltImage.PLT:x} <fprintf>\nret")
            listing.image = Strings()
            return rid_walk.Walk(listing).reads_stack(START, 0)

        # A jump out has its stack arguments where this function's came in.
        self.assertTrue(reads("%d %d %d %d %d", "jmp"))
        self.assertFalse(reads("%d %d %d %d", "jmp"))
        self.assertFalse(reads("%d %d %d", "jmp"))
        self.assertFalse(reads("%d %d %d %d %d", "call"))  # they are under its stack pointer
        self.assertTrue(reads("%n", "jmp"))
        self.assertTrue(reads("%d", "jmp", "vmovq %xmm0,%rsi"))

    def test_the_registers_it_names_are_given(self):
        move = "mov %rbx,%{}\nxor %ebx,%ebx"
        for text, register, expected in (("%d", "rdx", self.GIVEN), ("%d", "rcx", set()),
                                         ("%d %f", "rcx", set()), ("%d %d", "rcx", self.GIVEN)):
            with self.subTest(text=text, register=register):
                self.assertEqual(self.call(text, move.format(register)), expected)

    def test_a_format_it_cannot_count_keeps_the_finding(self):
        for name, text, section in (("a star", "%*d", ".rodata"), ("a position", "%1$d", ".rodata"),
                                    ("a count store", "%n", ".rodata"), ("long double", "%Lf", ".rodata"),
                                    ("not ended", "%", ".rodata"), ("too long", None, ".rodata"),
                                    ("writable", "%d", ".data")):
            with self.subTest(name):
                self.assertEqual(self.call(text, self.SPILL, section), self.GIVEN)


class SpilledNearACall(Case):
    """The caller keeps the RID 0x10 bytes above its stack pointer, where a callee's third stack
    argument would be."""

    def entered(self, body: str) -> int:
        found = walk(f"""
            sub $0x18,%rsp
            mov %rsi,0x10(%rsp)
            call @fn_flush
            ret
        fn_flush:
            sub $0x28,%rsp
            {body}
            add $0x28,%rsp
            ret
        fn_free:
            ret
        """)
        return len(found.entered) - 1

    def test_the_address_of_a_local_handed_to_a_call_reads_no_argument(self):
        self.assertEqual(self.entered("mov %rsp,%rdi\ncall @fn_free"), 0)

    def test_any_other_copy_of_the_stack_pointer_still_counts(self):
        cases = {
            "frame pointer": "mov %rsp,%rbp\nmov 0x40(%rbp),%rax",
            "used before the call": "mov %rsp,%rdi\nmov 0x40(%rdi),%rax\ncall @fn_free",
            "stored where it is not followed": "mov %rsp,%rax\nmov %rax,(%rdi)",
            "a read of the argument": "mov 0x40(%rsp),%rax",
        }
        for name, body in cases.items():
            with self.subTest(name):
                self.assertEqual(self.entered(body), 1)


class OwnerLimits(unittest.TestCase):
    def judge(self, *objects: list, name: str = TEXTURES) -> tuple:
        return rid_owners.judge([(name, "an object", MAX_ALLOC, list(objects))])

    def assert_fails(self, why: str, *objects: list, name: str = TEXTURES) -> None:
        with self.assertRaisesRegex(CalibrationError, why):
            self.judge(*objects, name=name)

    def test_a_limit_below_the_index(self):
        self.assertEqual(rid_owners.limit(stores(), MAX_ALLOC), 0x41000)
        self.assertEqual(self.judge(stores()), (1, []))

    def test_one_store_of_all_four_fields(self):
        whole = [(MAX_ALLOC - 4, 16, ("C", (0x41 << 96) | 0x1000))]
        self.assertEqual(rid_owners.limit(whole, MAX_ALLOC), 0x41000)

    def test_a_limit_that_is_too_large(self):
        self.assertEqual(self.judge(stores("$0x10000", chunks="$0x7fff")), (1, []))
        self.assert_fails("lets max_alloc reach 0x80000000", stores("$0x10000", chunks="$0x8000"))
        self.assert_fails("lets max_alloc reach", stores("$0x10000", chunks="$0x8000"), name=OCCLUDERS)

    def test_no_coded_limit_passes_only_the_named_owners(self):
        unlimited = stores(chunks="$0x0")
        self.assert_fails("RendererDummy::TextureStorage \\+0x2c: no coded limit", unlimited)
        self.assert_fails("an object \\+0x2c: no coded limit", unlimited, name=None)
        self.assertEqual(self.judge(unlimited, name=OCCLUDERS), (0, ["occluders"]))

    def test_the_official_dummy_owners_pass_for_the_official_build_only(self):
        unlimited = stores(chunks="$0x0")
        self.assertEqual(len(rid_owners.OFFICIAL_UNLIMITED), 5)
        for (name, offset), owns in rid_owners.OFFICIAL_UNLIMITED.items():
            owner = [(name, "", offset, [stores(chunks="$0x0", at=offset)])]
            with self.subTest(owns):
                with self.assertRaisesRegex(CalibrationError, "no coded limit"):
                    rid_owners.judge(owner)
                self.assertEqual(rid_owners.judge(owner, official=True), (0, [owns]))
        # Being official names no other owner, and excuses no limit that was not read as 0.
        with self.assertRaisesRegex(CalibrationError, "no coded limit"):
            rid_owners.judge([(TEXTURES, "", MAX_ALLOC, [unlimited])], official=True)
        name, offset = next(iter(rid_owners.OFFICIAL_UNLIMITED))
        for objects, why in (([], "no construction found"),
                             ([stores(chunks="%eax", at=offset)], "a value not read"),
                             ([stores("$0x10000", chunks="$0x8000", at=offset)], "lets max_alloc reach")):
            with self.subTest(why), self.assertRaisesRegex(CalibrationError, why):
                rid_owners.judge([(name, "", offset, objects)], official=True)

    def test_a_construction_that_cannot_be_read(self):
        cases = {
            "no construction found": [],
            "does not store all four fields": [stores(chunks=None)],
            "a value not read": [stores(chunks="%eax")],
            "or with two": [stores(after=f"movl $0x42,{MAX_ALLOC + 8:#x}(%rdi)")],
            "no empty RID owner": [stores(max_alloc="$0x8")],
            "different limits": [stores(), stores(chunks="$0x21")],
        }
        for why, objects in cases.items():
            for name in (TEXTURES, OCCLUDERS):
                with self.subTest(why=why, name=name):
                    self.assert_fails("cannot be read.*" + why, *objects, name=name)

    def test_every_owner_that_fails_is_named(self):
        owners = [(TEXTURES, "", offset, [stores(chunks="$0x0")]) for offset in (MAX_ALLOC, MAX_ALLOC)]
        with self.assertRaisesRegex(CalibrationError, "2 of 2 owners"):
            rid_owners.judge(owners)


SOURCES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src")


class Entries(unittest.TestCase):
    """The list of calls that can hand over a shim's private RID against the capture's hooks."""

    def hooks(self, **added: tuple[str, str]) -> list[str]:
        """What is unclassified once each added method has a hook with these parameters."""
        sources = rid_entries.hook_sources(SOURCES)
        for method, parameters in added.items():
            sources["hooks_state.cpp"] += f'\n    {{kAdded{method}, "{method}", thunk}},\n'
            sources["hooks_added.cpp"] = sources.get("hooks_added.cpp", "") + (
                f"void hook_{method}(void *self, {parameters}) {{}}\n"
                f"template <> void *thunk_ptr<kAdded{method}>() {{ return &hook_{method}; }}\n")
        return rid_entries.unclassified(rid_entries.hooked(sources))

    def test_every_hooked_call_is_classified(self):
        self.assertEqual(self.hooks(), [])

    def test_a_new_forwarding_call_without_an_entry_fails(self):
        self.assertEqual(self.hooks(decal_set_atlas="RID item, RID texture"),
                         ["decal_set_atlas: texture in reg rdx"])
        self.assertEqual(self.hooks(shader_set_value="RID shader, const void *name, const void *value"),
                         ["shader_set_value: value in variant rcx"])
        self.assertEqual(self.hooks(particles_set_flag="RID p, bool on"), ["particles_set_flag: p in reg rsi"])
        self.assertEqual(self.hooks(mesh_set_skeleton="RID mesh, RID skeleton"),
                         ["mesh_set_skeleton: skeleton in reg rdx"])

    def test_an_entry_names_where_the_rid_arrives(self):
        moved = dict(rid_entries.ENTRIES,
                     texture_replace=rid_entries.entry(rid_entries.reg("rcx"), rid_entries.command(48)))
        with mock.patch.object(rid_entries, "ENTRIES", moved):
            self.assertEqual(self.hooks(), ["texture_replace: texture in reg rsi"])

    def test_a_hook_the_parser_cannot_read_fails(self):
        sources = rid_entries.hook_sources(SOURCES)
        sources["hooks_state.cpp"] += '\n    {kUnread, "unread_call", thunk},\n'
        with self.assertRaisesRegex(ValueError, "unread_call"):
            rid_entries.hooked(sources)

    def test_arguments_past_the_registers_are_on_the_stack(self):
        parameters = ["RID item", "const int *a", "float width", "const int *b", "const int *c",
                      "const int *d", "const int *e", "RID texture"]
        where = dict(rid_entries.arrivals(parameters))
        self.assertEqual(where["const int *d"], ("reg", "r9"))
        self.assertEqual(where["RID texture"], ("stack", 8))
        self.assertNotIn("float width", where)

    def test_what_is_listed_is_an_entry(self):
        for label in [*rid_entries.NOT_SHOWN, *rid_entries.NOT_WALKED]:
            self.assertIn(label, rid_entries.ENTRIES)


if __name__ == "__main__":
    unittest.main()
