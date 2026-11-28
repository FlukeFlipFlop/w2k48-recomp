#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""gen_rules.py with the --vec tables (emit_fn_c.apply_vec) applied to the emitter module it loads."""
import importlib.util, pathlib, sys
ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/opcode-fuzz"))
sys.path.insert(0, str(ROOT / "src/recompiler"))
import gen_rules
import emit_fn_c
orig = gen_rules.load_emitter
def patched():
    m = orig()
    emit_fn_c.apply_vec(m)
    return m
gen_rules.load_emitter = patched
gen_rules.main()
