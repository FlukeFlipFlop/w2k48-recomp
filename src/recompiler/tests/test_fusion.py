#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Tests for the vector memory fusion pass (emit_fn_c.fuse_vector_memory).

Run:  python3 -m unittest discover -s src/recompiler/tests -v
Corpus check over the real IR dump (slow, ~1 min):
      W2048_FUSION_CORPUS=1 python3 src/recompiler/tests/test_fusion.py FusionCorpus

The tests check meaning, not text: a small evaluator runs the original and the fused list on the
same random state and compares registers, the extended register file and every memory byte
written. The evaluator's vector file is written from guest.h's ir_ext_slot / ir_ext_shift /
ir_ext_width, independently of the pass's own ext_range().
"""
import collections
import hashlib
import os
import random
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import emit_fn_c as fn                      # noqa: E402

M32, M64 = 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF


class Unsupported(Exception):
    pass


# ------------------------------------------------------------------ evaluator
def ext_place(index):
    """(bit offset in the 2048-bit file, width) per guest.h."""
    if index < 32:
        slot, shift, width = index >> 2, (index & 3) * 32, 32
    elif index < 64:
        slot, shift, width = (index - 32) >> 1, ((index - 32) & 1) * 64, 64
    else:
        slot, shift, width = (index - 64) & 15, 0, 128
    return slot * 128 + shift, width


class Machine:
    def __init__(self, seed):
        rng = random.Random(seed)
        self.regs = {n: rng.getrandbits(32) for n in range(16)}
        self.file = rng.getrandbits(2048)
        self.seed = seed
        self.written = {}
        self.trace = []

    def byte(self, addr):
        addr &= M32
        if addr in self.written:
            return self.written[addr]
        return (addr * 2654435761 + self.seed * 40503 + (addr >> 7)) >> 3 & 0xFF

    def read(self, addr, size):
        return sum(self.byte(addr + k) << (8 * k) for k in range(size))

    def write(self, addr, size, value):
        for k in range(size):
            self.written[(addr + k) & M32] = (value >> (8 * k)) & 0xFF

    def get_ext(self, index):
        lo, width = ext_place(index)
        return (self.file >> lo) & ((1 << width) - 1)

    def set_ext(self, index, value):
        lo, width = ext_place(index)
        mask = ((1 << width) - 1) << lo
        self.file = (self.file & ~mask) | ((value << lo) & mask)

    def state(self):
        return (dict(self.regs), self.file, dict(self.written), list(self.trace))


def run_list(insts, seed):
    m = Machine(seed)
    val = {}

    def arg(a):
        if a[0] == "i" and a[1:].isdigit():
            return val[int(a[1:])]
        for prefix in ("U1#", "U8#", "U32#", "U64#"):
            if a.startswith(prefix):
                return int(a[len(prefix):], 16)
        raise Unsupported(a)

    for index, _type, op, _uses, _side, args in insts:
        if op == "GetRegister":
            val[index] = m.regs[int(args[0][3:])]
        elif op == "SetRegister":
            m.regs[int(args[0][3:])] = arg(args[1]) & M32
        elif op == "Add32":
            val[index] = (arg(args[0]) + arg(args[1]) + arg(args[2])) & M32
        elif op.startswith("ReadMemory") and op[10:] in ("8", "16", "32", "64"):
            val[index] = m.read(arg(args[1]), int(op[10:]) // 8)
        elif op.startswith("WriteMemory") and op[11:] in ("8", "16", "32", "64"):
            size = int(op[11:]) // 8
            m.write(arg(args[1]), size, arg(args[2]) & ((1 << (8 * size)) - 1))
        elif op in ("GetExtendedRegister32", "GetExtendedRegister64"):
            val[index] = m.get_ext(int(args[0][3:]))
        elif op in ("SetExtendedRegister32", "SetExtendedRegister64"):
            m.set_ext(int(args[0][3:]), arg(args[1]))
        elif op == "LogicalShiftRight64":
            s = arg(args[1])
            val[index] = arg(args[0]) >> s if s < 64 else 0
        elif op == "LogicalShiftLeft64":
            s = arg(args[1])
            val[index] = (arg(args[0]) << s) & M64 if s < 64 else 0
        elif op == "LeastSignificantWord":
            val[index] = arg(args[0]) & M32
        elif op == "LeastSignificantByte":
            val[index] = arg(args[0]) & 0xFF
        elif op == "ZeroExtendByteToLong":
            val[index] = arg(args[0]) & 0xFF
        elif op == "GetVector":
            val[index] = m.get_ext(int(args[0][3:]))
        elif op == "SetVector":
            m.set_ext(int(args[0][3:]), arg(args[1]))
        elif op == "Or64":
            val[index] = arg(args[0]) | arg(args[1])
        else:
            # An opcode the evaluator does not model: pure ones become a deterministic function
            # of their operand values (same inputs, same output in both lists); side-effecting
            # ones are recorded in a trace that must also match. Either way the comparison
            # checks that the fused list feeds them the same operands in the same order.
            shown = []
            for a in args:
                if a[0] == "i" and a[1:].isdigit():
                    shown.append(val[int(a[1:])])
                elif a.startswith(("reg", "ext")) and a[3:].isdigit():
                    raise Unsupported(op + " reads machine state directly")
                else:
                    shown.append(a)
            if _side:
                m.trace.append((op, tuple(shown)))
            if _type != "Void":
                digest = hashlib.sha256(repr((op, shown)).encode()).digest()
                val[index] = int.from_bytes(digest, "little") & ((1 << 128) - 1)
    return m.state()


# -------------------------------------------------------------------- builder
class Block:
    """Builds an instruction list in the dump's tuple shape; `uses` is computed at the end."""

    def __init__(self):
        self.raw = []

    def op(self, type_, opcode, *args, side=0):
        self.raw.append([len(self.raw), type_, opcode, side, list(args)])
        return f"i{len(self.raw) - 1}"

    def build(self):
        count = collections.Counter()
        for _i, _t, _o, _s, args in self.raw:
            for a in args:
                if fn._iref(a) is not None:
                    count[fn._iref(a)] += 1
        return [(i, t, o, count[i], s, a) for i, t, o, s, a in self.raw]

    # helpers
    def reg(self, n):
        return self.op("U32", "GetRegister", f"reg{n}")

    def add(self, a, c):
        return self.op("U32", "Add32", a, f"U32#{c:x}", "U1#0")

    def store_byte(self, loc, addr, ext, shift):
        g = self.op("U64", "GetExtendedRegister64", f"ext{ext}")
        v = self.op("U64", "LogicalShiftRight64", g, f"U8#{shift:x}")
        w = self.op("U32", "LeastSignificantWord", v)
        b = self.op("U8", "LeastSignificantByte", w)
        self.op("Void", "WriteMemory8", f"U64#{loc:x}", addr, b, "acc0", side=1)

    def load_byte(self, loc, addr, ext, shift):
        r = self.op("U8", "ReadMemory8", f"U64#{loc:x}", addr, "acc0")
        z = self.op("U64", "ZeroExtendByteToLong", r)
        s = self.op("U64", "LogicalShiftLeft64", z, f"U8#{shift:x}")
        g = self.op("U64", "GetExtendedRegister64", f"ext{ext}")
        o = self.op("U64", "Or64", g, s)
        self.op("Void", "SetExtendedRegister64", f"ext{ext}", o, side=1)

    def vst8(self, loc, base, exts, offset=0, shifts=None, locs=None):
        """vst1.8: 8 byte stores per D register along an Add32(prev, #1) chain."""
        addr = self.add(base, offset) if offset else base
        k = 0
        for ext in exts:
            for n, shift in enumerate(shifts or range(0, 64, 8)):
                self.store_byte((locs or {}).get(k, loc), addr, ext, shift)
                addr = self.add(addr, 1)
                k += 1
        return addr

    def vld8(self, loc, base, exts, zero=True):
        if zero:
            for ext in exts:
                self.op("Void", "SetExtendedRegister64", f"ext{ext}", "U64#0", side=1)
        addr = base
        for ext in exts:
            for shift in range(0, 64, 8):
                self.load_byte(loc, addr, ext, shift)
                addr = self.add(addr, 1)
        return addr


def kinds(insts):
    return collections.Counter(i[2] for i in insts)


class FusionTest(unittest.TestCase):
    def equal(self, before, after, seeds=range(6)):
        for seed in seeds:
            self.assertEqual(run_list(before, seed), run_list(after, seed), f"seed {seed}")

    def fuse(self, insts):
        stats = collections.Counter()
        out = fn.fuse_vector_memory(insts, stats)
        return out, stats

    def assertUnchanged(self, insts, reason=None):
        out, stats = self.fuse(insts)
        self.assertIs(out, insts)
        if reason:
            self.assertTrue(any(reason in k for k in stats), (reason, dict(stats)))

    # ---- stores
    def test_store8_positive_and_tail_chain(self):
        b = Block()
        base = b.reg(6)
        b.vst8(0x1000, base, [48])
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(kinds(after)["WriteMemory8"], 0)
        self.assertEqual(kinds(after)["WriteMemory64"], 1)
        self.assertEqual(stats["fused_store8_runs"], 1)
        self.assertLess(len(after), len(before) // 3)
        self.equal(before, after)

    def test_store8_two_adjacent_registers(self):
        b = Block()
        base = b.reg(6)
        b.vst8(0x1000, base, [48, 49])
        before = b.build()
        after, _ = self.fuse(before)
        self.assertEqual(kinds(after)["WriteMemory64"], 2)
        self.assertEqual(kinds(after)["WriteMemory8"], 0)
        self.assertLessEqual(kinds(after)["Add32"], 2)
        self.equal(before, after)

    def test_store8_nonzero_base_offset(self):
        b = Block()
        base = b.reg(6)
        b.vst8(0x1000, base, [50], offset=0x10)
        before = b.build()
        after, _ = self.fuse(before)
        self.assertEqual(kinds(after)["WriteMemory64"], 1)
        self.equal(before, after)

    def test_store8_register_aliasing_q_and_d(self):
        # The same bytes via a D register that lives inside a Q register.
        b = Block()
        base = b.reg(1)
        b.vst8(0x1000, base, [33])
        before = b.build()
        after, _ = self.fuse(before)
        self.assertEqual(kinds(after)["WriteMemory64"], 1)
        self.equal(before, after)

    def test_store8_pc_mismatch(self):
        b = Block()
        b.vst8(0x1000, b.reg(6), [48], locs={5: 0x1002})
        self.assertUnchanged(b.build(), "pc_mismatch")

    def test_store8_unrelated_op_splits_run(self):
        b = Block()
        base = b.reg(6)
        b.vst8(0x1000, base, [48], offset=0)
        insts = b.build()
        # splice an unrelated SetRegister between the 4th and 5th byte store
        cut = [n for n, i in enumerate(insts) if i[2] == "WriteMemory8"][3] + 2
        raw = [list(i) for i in insts]
        extra = (len(insts) + 10, "Void", "SetRegister", 0, 1, ["reg9", "U32#5"])
        spliced = insts[:cut] + [extra] + insts[cut:]
        self.assertUnchanged(spliced, "foreign_op_in_span")

    def test_store8_other_memory_op_splits_run(self):
        b = Block()
        base = b.reg(6)
        b.vst8(0x1000, base, [48])
        insts = b.build()
        cut = [n for n, i in enumerate(insts) if i[2] == "WriteMemory8"][3] + 2
        extra = (len(insts) + 10, "Void", "WriteMemory32", 0, 1,
                 ["U64#1000", "U32#2000", "U32#1", "acc0"])
        self.assertUnchanged(insts[:cut] + [extra] + insts[cut:], "foreign_op_in_span")

    def test_store8_vector_write_inside_run(self):
        b = Block()
        b.vst8(0x1000, b.reg(6), [48])
        insts = b.build()
        cut = [n for n, i in enumerate(insts) if i[2] == "WriteMemory8"][3] + 2
        extra = (len(insts) + 10, "Void", "SetExtendedRegister64", 0, 1, ["ext48", "U64#7"])
        self.assertUnchanged(insts[:cut] + [extra] + insts[cut:], "foreign_op_in_span")

    def test_store8_shifts_out_of_order(self):
        b = Block()
        b.vst8(0x1000, b.reg(6), [48], shifts=[8, 0, 16, 24, 32, 40, 48, 56])
        self.assertUnchanged(b.build())

    def test_store8_mixed_register(self):
        b = Block()
        base = b.reg(6)
        addr = base
        for k in range(8):
            b.store_byte(0x1000, addr, 48 if k < 4 else 49, 8 * (k % 4) if k < 4 else 8 * (k - 4))
            addr = b.add(addr, 1)
        self.assertUnchanged(b.build())

    def test_store8_not_consecutive(self):
        b = Block()
        addr = b.reg(6)
        for k in range(8):
            b.store_byte(0x1000, addr, 48, 8 * k)
            addr = b.add(addr, 2)
        self.assertUnchanged(b.build(), "not_consecutive")

    def test_store8_short_run(self):
        b = Block()
        addr = b.reg(6)
        for k in range(7):
            b.store_byte(0x1000, addr, 48, 8 * k)
            addr = b.add(addr, 1)
        self.assertUnchanged(b.build(), "partial_run")

    def test_store8_flag_consumer_keeps_address_chain(self):
        # A flag query on an address node re-renders that node's operands (rule 41): the node
        # must not be rewritten and the chain behind it must survive.
        b = Block()
        base = b.reg(6)
        addr = b.add(base, 4)
        addr = b.add(addr, 4)               # first address: a chain two deep
        b.op("NZCVFlags", "GetNZCVFromOp", addr)
        for k in range(8):
            b.store_byte(0x1000, addr, 48, 8 * k)
            addr = b.add(addr, 1)
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(kinds(after)["WriteMemory64"], 1)
        self.assertEqual(stats["fuse_reject_address_node_shared"], 1)
        self.assertIn(("Add32", ["i0", "U32#4", "U1#0"]),
                      [(i[2], i[5]) for i in after])
        self.equal(before, after)

    # ---- loads
    def test_load8_zero_form(self):
        b = Block()
        base = b.reg(0)
        b.vld8(0x2000, base, [32, 33])
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(kinds(after)["ReadMemory8"], 0)
        self.assertEqual(kinds(after)["ReadMemory64"], 2)
        self.assertEqual(stats["fuse_load8_zero_form"], 2)
        self.assertEqual(kinds(after)["Or64"], 0)
        self.equal(before, after)

    def test_load8_or_form_without_zero_set(self):
        b = Block()
        b.vld8(0x2000, b.reg(0), [32], zero=False)
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(stats["fuse_load8_or_form"], 1)
        self.assertEqual(kinds(after)["Or64"], 1)
        self.equal(before, after)          # the old register value must survive the OR

    def test_load8_zero_set_separated_by_read(self):
        b = Block()
        base = b.reg(0)
        b.op("Void", "SetExtendedRegister64", "ext32", "U64#0", side=1)
        b.op("U64", "GetExtendedRegister64", "ext32")          # reads the register: not dead
        b.vld8(0x2000, base, [32], zero=False)
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(stats["fuse_load8_or_form"], 1)
        self.equal(before, after)

    def test_load8_zero_set_through_q_alias_is_not_trusted(self):
        # A write to q16 (ext64+... covers d0/d1) between the zero and the run: or-form.
        b = Block()
        b.op("Void", "SetExtendedRegister64", "ext32", "U64#0", side=1)
        b.op("Void", "SetVector" if False else "SetExtendedRegister32", "ext0", "U32#9", side=1)
        b.vld8(0x2000, b.reg(0), [32], zero=False)
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(stats["fuse_load8_zero_form"], 0)
        self.equal(before, after)

    def test_load8_pc_mismatch_and_short(self):
        b = Block()
        base = b.reg(0)
        addr = base
        for k in range(8):
            b.load_byte(0x2000 if k != 3 else 0x2002, addr, 32, 8 * k)
            addr = b.add(addr, 1)
        self.assertUnchanged(b.build(), "pc_mismatch")

    def test_load8_memory_write_in_run(self):
        b = Block()
        base = b.reg(0)
        addr = base
        for k in range(8):
            b.load_byte(0x2000, addr, 32, 8 * k)
            if k == 3:
                b.op("Void", "WriteMemory8", "U64#2000", "U32#10", "U32#1", "acc0", side=1)
            addr = b.add(addr, 1)
        self.assertUnchanged(b.build(), "foreign_op_in_span")

    # ---- S-register pairs
    def s_store(self, b, loc, addr, n):
        g = b.op("U32", "GetExtendedRegister32", f"ext{n}")
        b.op("Void", "WriteMemory32", f"U64#{loc:x}", addr, g, "acc4", side=1)

    def s_load(self, b, loc, addr, n):
        r = b.op("U32", "ReadMemory32", f"U64#{loc:x}", addr, "acc4")
        b.op("Void", "SetExtendedRegister32", f"ext{n}", r, side=1)

    def test_vpush_pairs(self):
        b = Block()
        addr = b.reg(13)
        for n in range(16, 32):
            self.s_store(b, 0x3000, addr, n)
            addr = b.add(addr, 4)
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(stats["fused_store32_pairs"], 8)
        self.assertEqual(kinds(after)["WriteMemory32"], 0)
        self.assertEqual(kinds(after)["WriteMemory64"], 8)
        # s16/s17 are the halves of d8 = ext40
        self.assertIn("ext40", [a for i in after if i[2] == "GetExtendedRegister64" for a in i[5]])
        self.equal(before, after)

    def test_vpop_pairs(self):
        b = Block()
        addr = b.reg(13)
        for n in range(16, 32):
            self.s_load(b, 0x3000, addr, n)
            addr = b.add(addr, 4)
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(stats["fused_load32_pairs"], 8)
        self.assertEqual(kinds(after)["ReadMemory64"], 8)
        self.equal(before, after)

    def test_pairs_odd_start_and_pc_mismatch(self):
        b = Block()
        addr = b.reg(13)
        for n in range(17, 21):                  # s17, s18, s19, s20: only (18,19) is a pair
            self.s_store(b, 0x3000, addr, n)
            addr = b.add(addr, 4)
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(stats["fused_store32_pairs"], 1)
        self.assertEqual(kinds(after)["WriteMemory32"], 2)
        self.equal(before, after)
        b = Block()
        addr = b.reg(13)
        self.s_store(b, 0x3000, addr, 16)
        self.s_store(b, 0x3002, b.add(addr, 4), 17)
        self.assertUnchanged(b.build(), "pc_mismatch")

    def test_pair_descending_addresses_not_fused(self):
        b = Block()
        addr = b.reg(13)
        self.s_store(b, 0x3000, b.add(addr, 4), 16)
        self.s_store(b, 0x3000, addr, 17)
        self.assertUnchanged(b.build(), "not_consecutive")

    # ---- invariants
    def test_input_list_never_mutated(self):
        b = Block()
        b.vst8(0x1000, b.reg(6), [48, 49])
        insts = b.build()
        snapshot = [tuple(i) for i in insts]
        self.fuse(insts)
        self.assertEqual([tuple(i) for i in insts], snapshot)

    def test_nothing_to_fuse_returns_same_list(self):
        b = Block()
        b.op("U32", "GetRegister", "reg1")
        insts = b.build()
        self.assertIs(fn.fuse_vector_memory(insts), insts)

    def test_two_runs_and_scalar_store_between(self):
        b = Block()
        base = b.reg(6)
        end = b.vst8(0x1000, base, [48])
        b.op("Void", "WriteMemory32", "U64#1010", "U32#4000", "U32#7", "acc0", side=1)
        b.vst8(0x1020, end, [49])
        before = b.build()
        after, stats = self.fuse(before)
        self.assertEqual(stats["fused_store8_runs"], 2)
        self.equal(before, after)

    # The guest has a flat 4 GiB-less address space: a 64-bit access never straddles 2^32, so a
    # run whose base is within 8 bytes of the top is not modelled (the original would wrap).


@unittest.skipUnless(os.environ.get("W2048_FUSION_CORPUS"), "set W2048_FUSION_CORPUS=1")
class FusionCorpus(unittest.TestCase):
    def test_every_supported_block_of_the_dump(self):
        root = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
        blocks = fn.base.parse_dump(os.path.join(root, "work", "ir-eboot.txt"), 0)
        changed = checked = skipped = 0
        for block in blocks:
            insts = block.instructions
            fused = fn.fuse_vector_memory(insts)
            if fused is insts:
                continue
            changed += 1
            try:
                for seed in range(3):
                    self.assertEqual(run_list(insts, seed), run_list(fused, seed),
                                     f"block {block.loc:x}")
                checked += 1
            except Unsupported:
                skipped += 1
        print(f"\ncorpus: {changed} blocks changed, {checked} evaluated equal, {skipped} unsupported ops")
        self.assertGreater(checked, 0)


if __name__ == "__main__":
    unittest.main()
