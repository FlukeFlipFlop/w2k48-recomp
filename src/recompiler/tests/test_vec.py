#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Checks for --vec (task E2): __m128i vector values and GetVector-after-SetVector forwarding.

Run:  python3 -m unittest discover -s src/recompiler/tests -v
"""
import collections
import os
import sys
import types
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import emit_fn_c as fn                      # noqa: E402
import emit_c as base                       # noqa: E402


def emitter(insts):
    em = fn.FnEmitter.__new__(fn.FnEmitter)
    em.insts = insts
    em.dropped = set()
    em.alias = {}
    em.nofold = set()
    em.stats = collections.Counter()
    return em


def inst(index, type_, opcode, args):
    return (index, type_, opcode, 1, 0, args)


class VecTables(unittest.TestCase):
    def test_apply_vec_switches_the_type_and_keeps_scalar_rules(self):
        mod = types.SimpleNamespace(CTYPES=dict(base.CTYPES), EXPRESSIONS=dict(base.EXPRESSIONS),
                                    STATEMENTS=dict(base.STATEMENTS))
        fn.apply_vec(mod)
        self.assertEqual(mod.CTYPES["U128"], "vec128")
        self.assertEqual(mod.STATEMENTS["SetVector"], "irv_set(c, {0}, {1});")
        self.assertEqual(mod.EXPRESSIONS["GetExtendedRegister64"], base.EXPRESSIONS["GetExtendedRegister64"])
        self.assertEqual(mod.STATEMENTS["SetExtendedRegister64"], base.STATEMENTS["SetExtendedRegister64"])
        # nothing but vector opcodes changed, and the base tables are untouched
        self.assertEqual(base.CTYPES["U128"], "u128")
        for name, (ctype, _t) in fn.VEC_EXPRESSIONS.items():
            self.assertTrue(name.startswith(("Vector", "FPVector", "GetVector", "ZeroVector")), name)

    def test_slots(self):
        self.assertEqual([fn.ext_slot(r) for r in (0, 3, 4, 32, 33, 34, 64, 79)], [0, 0, 1, 0, 0, 1, 0, 15])


class Forwarding(unittest.TestCase):
    def test_get_after_set_is_the_stored_value(self):
        em = emitter([inst(1, "U128", "FPVectorMul32", ["i0", "i0", "U1#0"]),
                      inst(2, "Void", "SetVector", ["ext66", "i1"]),
                      inst(3, "U128", "GetVector", ["ext66"])])
        em.plan_vec_forwarding()
        self.assertEqual(em.alias, {3: 1})
        self.assertEqual(em.nofold, {1})

    def test_a_write_to_the_slot_blocks_it(self):
        for writer in (inst(3, "Void", "SetExtendedRegister64", ["ext40", "i0"]),    # d8 is in slot 4
                       inst(3, "Void", "SetExtendedRegister32", ["ext16", "i0"]),    # s16 is in slot 4
                       inst(3, "Void", "SetVector", ["ext41", "i0"])):               # d9 (slot 4)
            em = emitter([inst(1, "U128", "ZeroVector", []), inst(2, "Void", "SetVector", ["ext68", "i1"]),
                          writer, inst(4, "U128", "GetVector", ["ext68"])])
            em.plan_vec_forwarding()
            self.assertNotIn(4, em.alias)

    def test_other_slots_and_d_registers_are_not_forwarded(self):
        em = emitter([inst(1, "U128", "ZeroVector", []), inst(2, "Void", "SetVector", ["ext66", "i1"]),
                      inst(3, "U128", "GetVector", ["ext67"]),     # q3, another slot
                      inst(4, "Void", "SetVector", ["ext36", "i1"]),
                      inst(5, "U128", "GetVector", ["ext36"])])    # d4: only the low half is stored
        em.plan_vec_forwarding()
        self.assertEqual(em.alias, {})


if __name__ == "__main__":
    unittest.main()
