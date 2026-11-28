#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Checks for --recurse (task E1): calls that close a cycle as depth-bounded C calls.

Run:  python3 -m unittest discover -s src/recompiler/tests -v
"""
import io
import os
import sys
import types
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import emit_fn_c as fn                      # noqa: E402

A, B, C = 0x81000100, 0x81000200, 0x81000300     # A recurses; B <-> C is a cycle


class Fn:
    def __init__(self, entry):
        self.entry = entry
        self.name = f"FUN_{entry:08x}"


class Functions:
    def __init__(self):
        self.by = {e: Fn(e) for e in (A, B, C)}

    def owner(self, pc):
        return self.by.get(pc & ~0xFF)


def make(level, promoting=False):
    opts = types.SimpleNamespace(inline_calls=True, hoist_budget=True, recurse=level,
                                 restrict_ctx=False, promote_list=None)
    calls = {A: {A}, B: {C}, C: {B}}
    em = fn.FnEmitter(None, Functions(), {}, calls, opts)
    em.emitted = {A, B, C}
    em.promoting = promoting
    return em


def call(em, caller, callee, ret_loc):
    info = types.SimpleNamespace(is_call=True, targets=[callee | (1 << 32)],
                                 return_location=ret_loc | (1 << 32))
    out = io.StringIO()
    handled = em.emit_guest_call(info, callee | (1 << 32), out, {ret_loc | (1 << 32)},
                                 em.functions.by[caller])
    return handled, out.getvalue()


class Recurse(unittest.TestCase):
    def test_off_dispatches(self):
        for caller, callee in ((A, A), (B, C)):
            handled, text = call(make(0), caller, callee, caller + 0x10)
            self.assertFalse(handled)
            self.assertEqual(text, "")

    def test_level1_self_only(self):
        handled, text = call(make(1), A, A, A + 0x10)
        self.assertTrue(handled)
        handled, text = call(make(1), B, C, B + 0x10)
        self.assertFalse(handled)

    def test_level2_cycle(self):
        handled, text = call(make(2), B, C, B + 0x10)
        self.assertTrue(handled)
        self.assertIn(f"guest_fn_{C:08x}(c, 0x{C | (1 << 32):016x}ull)", text)

    def test_shape(self):
        _, text = call(make(1), A, A, A + 0x10)
        lines = [l.strip() for l in text.splitlines()]
        guard = lines.index("if (c->fn_depth < IR_FN_DEPTH_MAX) {")
        inc = lines.index("c->fn_depth++;")
        dec = lines.index("c->fn_depth--;")
        limit = next(i for i, l in enumerate(lines) if l.startswith("if (ir_chain_full(c))"))
        goto = next(i for i, l in enumerate(lines) if l.startswith("goto loc_"))
        self.assertTrue(guard < inc < dec < limit < goto)
        # the return location is tested against the budget before it is entered
        self.assertIn(f"return 0x{A + 0x10 | (1 << 32):016x}ull;", lines[limit])
        # past the cap: the dispatcher gets the target, exactly the knob-off emission
        self.assertEqual(lines[-1], f"return 0x{A | (1 << 32):016x}ull;")
        # a callee that did not return to us unwinds with its answer
        self.assertIn("return next;", lines)

    def test_promoted_uses_nowb_after_call(self):
        _, text = call(make(1, promoting=True), A, A, A + 0x10)
        self.assertIn("P_WB();", text)
        self.assertIn(f"{fn.RET_NOWB} next;", text)
        self.assertIn(f"{fn.RET_NOWB} 0x{A + 0x10 | (1 << 32):016x}ull;", text)
        self.assertIn("P_RL();", text)


if __name__ == "__main__":
    unittest.main()
