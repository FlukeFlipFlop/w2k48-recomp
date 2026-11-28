#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Checks for register promotion v2 (emit_fn_c --promote-list, tasks 12 / 12b).

Run:  python3 -m unittest discover -s src/recompiler/tests -v
Against a real emission (the pilot units):
      W2048_PROMOTE_GEN=<dir with guest_fn_part*.c emitted with --promote-list> python3 src/recompiler/tests/test_promote.py
Path-sensitive oracle over the pilot functions' real CFGs (slow, loads the IR dump):
      W2048_PROMOTE_CORPUS=1 python3 src/recompiler/tests/test_promote.py PromoteCorpus

Three layers:
  1. trim_sets (the forward dirty / backward live analysis) against a path-sensitive reference on
     hand-made and random CFGs. The reference never uses the analysis: it walks every
     (line, exact-dirty-set) state reachable from every block entry, and for every reload site every
     (line, killed-set) state of the continuation. The trimmed set must be a SUPERSET of what any
     path needs: stores >= exact dirty set at each sync point / return, reloads >= every register
     read before it is rewritten. (Where the reference needs a register the trimmed set lacks, that
     is a bug; the "write everything" strategy is the reference's upper bound.)
  2. A few exact expectations (a register not written since the last sync is not stored, one that is
     overwritten before use is not reloaded, merges take the union, loops converge).
  3. Structure of the real emitted text (no leftover c->r[k<15] / c->cpsr outside WB/RL/loads, every
     sync call is directly preceded by a WB line and followed by an RL-bearing `if`, `c` is passed
     only to audited helpers, written locals are stored somewhere and used locals are loaded).
"""
import glob
import os
import random
import re
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import emit_fn_c as fn                      # noqa: E402

# helpers that take `c` and touch neither r0..r14 nor cpsr (promotion audit)
SAFE_HELPERS = {
    "ir_chain_full", "ir_trap", "ir_guest_exception", "ir_unimplemented", "ir_watch_read",
    "ir_get_vector", "ir_set_vector", "ir_bx_write_pc", "ir_branch_write_pc",
    "ir_exclusive_read8", "ir_exclusive_read32", "ir_exclusive_read64",
    "ir_exclusive_write8", "ir_exclusive_write32", "ir_exclusive_write64",
    "ir_coproc_get_one_word",
    "ir_read8_impl", "ir_read16_impl", "ir_read32_impl", "ir_read64_impl",
    "ir_write8_impl", "ir_write16_impl", "ir_write32_impl", "ir_write64_impl",
}
SYNC_NAME = r"hle_call_import|hle_call_indirect|guest_fn_[0-9a-f]{8}"
NAME = r"p_(r\d+|cpsr)"
ASSIGN = r"(?:[-+*/%&|^]|<<|>>)?=(?!=)"


# ------------------------------------------------------------------ reference (layer 1)
def parse_blocks(lines):
    labels = [(i, l.split(":", 1)[0]) for i, l in enumerate(lines) if l.startswith("loc_")]
    spans = {}
    for k, (i, name) in enumerate(labels):
        end = labels[k + 1][0] if k + 1 < len(labels) else len(lines)
        spans[name] = (i + 1, end)
    return spans


def line_facts(line, depth):
    writes = {m.group(1) for m in re.finditer(r"\b" + NAME + r"\s*" + ASSIGN, line)}
    writes |= {m.group(1) for m in re.finditer(r"&\s*" + NAME, line)}
    mentions = {m.group(1) for m in re.finditer(r"\b" + NAME + r"\b", line)}
    gotos = re.findall(r"goto (loc_[0-9a-f]+)", line)
    kill = None
    sole = re.match(r"^\s*" + NAME + r" = (.*);\s*$", line)
    if sole and depth == 1 and "{" not in line and "}" not in line:
        rhs = {m.group(1) for m in re.finditer(r"\b" + NAME + r"\b", sole.group(2))}
        if sole.group(1) not in rhs:
            kill = sole.group(1)
    return writes, mentions, gotos, kill


def reference_check(lines, info):
    """Problems where the trimmed sets miss something some path needs."""
    spans = parse_blocks(lines)
    facts, depth_of = {}, {}
    for name, (lo, hi) in spans.items():
        depth = 0
        for i in range(lo, hi):
            facts[i] = line_facts(lines[i], depth)
            depth += lines[i].count("{") - lines[i].count("}")
    problems = []

    def successors(i, name, reset):
        w, m, gotos, k = facts[i]
        out = [spans[g][0] for g in gotos if g in spans]
        if i + 1 < spans[name][1]:
            out.append(i + 1)
        return out

    owner = {i: name for name, (lo, hi) in spans.items() for i in range(lo, hi)}
    # dirty: every block is an entry (fresh locals, nothing dirty)
    seen = set()
    stack = [(lo, frozenset()) for lo, hi in spans.values()]
    while stack:
        state = stack.pop()
        if state in seen:
            continue
        seen.add(state)
        i, dirty = state
        w, m, gotos, k = facts[i]
        line = lines[i]
        is_wb = line.strip() == "P_WB();"
        is_rl = "P_RL();" in line
        is_ret = bool(re.search(r"\breturn\b", line)) and not is_rl
        if (is_wb or is_ret) and not dirty <= info.dirty_before[i]:
            problems.append(f"line {i}: stores {sorted(info.dirty_before[i])} miss dirty "
                            f"{sorted(dirty - info.dirty_before[i])}: {line.strip()}")
        nxt = frozenset() if (is_rl or is_wb) else dirty | w
        # an edge leaving an RL line carries nothing dirty (the reload resynchronised)
        for j in successors(i, owner[i], is_rl):
            stack.append((j, nxt if not is_wb else frozenset()))
    # reloads
    for i, line in enumerate(lines):
        if "P_RL();" not in line or i not in facts:
            continue
        need = set()
        stack = [(spans[g][0], frozenset()) for g in facts[i][2] if g in spans]
        seen = set()
        while stack:
            state = stack.pop()
            if state in seen:
                continue
            seen.add(state)
            j, killed = state
            w, m, gotos, k = facts[j]
            lj = lines[j]
            reads = set(m)
            if k:
                reads.discard(k)
            need |= reads - killed
            if lj.strip() == "P_WB();":
                continue                      # past a sync the next reload takes over
            nk = killed | ({k} if k else set())
            if "P_RL();" in lj:
                succ = [owner_next for owner_next in
                        ([j + 1] if j + 1 < spans[owner[j]][1] else [])]
            else:
                succ = successors(j, owner[j], False)
            for t in succ:
                stack.append((t, nk))
        if not need <= info.reload.get(i, frozenset()):
            problems.append(f"line {i}: reload {sorted(info.reload.get(i, []))} misses "
                            f"{sorted(need - info.reload.get(i, frozenset()))}")
    return problems


# ------------------------------------------------------------------ CFG fixtures
def block(name, *body):
    return [f"{name}:   /* test */", "    {"] + [f"    {l}" for l in body] + ["    }", ""]


CALL = ["P_WB();", "hle_call_import(c, 0x1u);",
        "if (!c->yielded && c->r[15] == 0x1u && c->t == 1u) { P_RL(); goto {T}; }",
        "@@RETURN_NOWB@@ 0;"]


def call(target):
    return [l.replace("{T}", target) for l in CALL]


def analyse(*blocks):
    lines = [l for b in blocks for l in b]
    return lines, fn.trim_sets(lines)


def line_of(lines, needle):
    return next(i for i, l in enumerate(lines) if needle in l)


class TrimExpectations(unittest.TestCase):
    def test_unwritten_register_not_stored_and_overwritten_not_reloaded(self):
        lines, info = analyse(
            block("loc_a", "p_r1 = p_r2 + 1;", "p_r3 = 5;", *call("loc_b")),
            block("loc_b", "p_r3 = 7;", "p_r4 = p_r1 + p_r3;", "return 0x2ull;"))
        wb = line_of(lines, "P_WB();")
        self.assertEqual(info.dirty_before[wb], {"r1", "r3"})          # r2, r4 untouched
        rl = line_of(lines, "P_RL();")
        self.assertEqual(info.reload[rl], {"r1"})                      # r3 overwritten first
        self.assertEqual(reference_check(lines, info), [])
        ret = line_of(lines, "return 0x2ull")
        self.assertEqual(info.dirty_before[ret], {"r3", "r4"})         # dirty cleared by the sync

    def test_merge_takes_the_union(self):
        lines, info = analyse(
            block("loc_a", "p_r1 = 1;", "if (ir_cond_eq(p_cpsr)) { goto loc_c; } else { goto loc_b; }"),
            block("loc_b", "p_r2 = 2;", "goto loc_c;"),
            block("loc_c", *call("loc_d")),
            block("loc_d", "return 0x2ull;"))
        wb = line_of(lines, "P_WB();")
        self.assertEqual(info.dirty_before[wb], {"r1", "r2"})
        self.assertEqual(reference_check(lines, info), [])

    def test_loop_converges(self):
        lines, info = analyse(
            block("loc_a", "p_r1 = p_r1 + 1;", *call("loc_a")),
            )
        wb = line_of(lines, "P_WB();")
        self.assertEqual(info.dirty_before[wb], {"r1"})
        self.assertEqual(info.reload[line_of(lines, "P_RL();")], {"r1"})   # read by the loop body
        self.assertEqual(reference_check(lines, info), [])

    def test_compound_assignment_is_a_read(self):
        lines, info = analyse(
            block("loc_a", *call("loc_b")),
            block("loc_b", "p_r5 |= 1u;", "return 0x2ull;"))
        self.assertIn("r5", info.reload[line_of(lines, "P_RL();")])

    def test_conditional_write_is_not_a_kill(self):
        lines, info = analyse(
            block("loc_a", *call("loc_b")),
            block("loc_b", "if (ir_cond_eq(p_cpsr)) { p_r5 = 1; }", "return p_r5;"))
        self.assertIn("r5", info.reload[line_of(lines, "P_RL();")])
        self.assertIn("cpsr", info.reload[line_of(lines, "P_RL();")])


def random_function(rng):
    names = [f"loc_{k}" for k in range(rng.randint(2, 6))]
    regs = ["p_r1", "p_r2", "p_r3", "p_r4", "p_cpsr"]
    blocks = []
    for name in names:
        body = []
        for _ in range(rng.randint(0, 4)):
            a, b = rng.choice(regs), rng.choice(regs)
            body.append(rng.choice([
                f"{a} = {b} + 1;", f"{a} = 5;", f"{a} = {a} + 1;", f"u32 v = {a};",
                f"{a} |= {b};", f"if (ir_cond_eq(p_cpsr)) {{ {a} = 1; }}"]))
        if rng.random() < 0.3:
            body.append(f"if (ir_chain_full(c)) {{ return 0x{rng.randint(1, 9)}ull; }}")
        end = rng.choice(["call", "br", "ret", "goto"])
        if end == "call":
            body += call(rng.choice(names))
        elif end == "br":
            body.append(f"if (ir_cond_eq(p_cpsr)) {{ goto {rng.choice(names)}; }} "
                        f"else {{ goto {rng.choice(names)}; }}")
        elif end == "goto":
            body.append(f"goto {rng.choice(names)};")
        else:
            body.append(f"return 0x{rng.randint(1, 9)}ull;")
        blocks.append(block(name, *body))
    return [l for b in blocks for l in b]


class RandomCfgs(unittest.TestCase):
    def test_trimmed_sets_cover_every_path(self):
        rng = random.Random(2048)
        for n in range(400):
            lines = random_function(rng)
            info = fn.trim_sets(lines)
            self.assertEqual(reference_check(lines, info), [], "\n".join(lines))


# ------------------------------------------------------------------ real text (layer 3)
def check_promoted(text):
    """Problems in one promoted function's emitted text (v2 shape)."""
    problems = []
    lines = text.split("\n")
    sw = next((i for i, l in enumerate(lines) if "switch (entry_loc)" in l), None)
    if sw is None:
        return ["no switch (entry_loc)"]
    prologue = "\n".join(lines[:sw])
    if "u8* const m = c->mem;" not in prologue or "u64 p_rv;" not in prologue:
        problems.append("m / p_rv not declared before the switch")
    loads = set(re.findall(r"^\s*u32 p_(?:r\d+|cpsr) = c->(r\[\d+\]|cpsr);", prologue, re.M))
    stripped = []
    stored, reloaded = set(), set()
    for i, l in enumerate(lines):
        if i < sw or l.startswith("loc_"):
            continue
        for k in re.findall(r"c->(r\[\d+\]|cpsr) = p_(?:r\d+|cpsr);", l):
            stored.add(k)
        for k in re.findall(r"p_(?:r\d+|cpsr) = c->(r\[\d+\]|cpsr);", l):
            reloaded.add(k)
        t = re.sub(r"c->(?:r\[\d+\]|cpsr) = p_(?:r\d+|cpsr);", "", l)
        t = re.sub(r"p_(?:r\d+|cpsr) = c->(?:r\[\d+\]|cpsr);", "", t)
        stripped.append((i, l, t))
    for i, l, t in stripped:
        if re.search(r"c->r\[(?:\d|1[0-4])\]", t) or "c->cpsr" in t:
            problems.append(f"line {i}: unpromoted register access: {l.strip()}")
        for name in re.findall(r"\b(\w+)\(c\b", t):
            if name not in SAFE_HELPERS and not re.fullmatch(SYNC_NAME, name):
                problems.append(f"line {i}: unaudited helper {name}(c ...)")
        if re.search(r"\b(" + SYNC_NAME + r")\(c\b", t) and "return" not in t:
            # direct calls: the line before; an indirect call: before its `if (!ir_chain_full...` test
            if not any(x.strip().startswith("/* WB */") for x in lines[max(0, i - 4):i]):
                problems.append(f"line {i}: sync call without a preceding WB line: {l.strip()}")
            nxt = [x for x in lines[i + 1:i + 4] if x.strip().startswith("if (")]
            if not nxt or "/* RL */" not in nxt[0]:
                problems.append(f"line {i}: sync call without a reload test: {l.strip()}")
    # every promoted local used in the body must be loaded at entry and, if written, stored
    body = "\n".join(t for _, _, t in stripped)
    used = {f"r[{n}]" for n in re.findall(r"\bp_r(\d+)\b", body)}
    if re.search(r"\bp_cpsr\b", body):
        used.add("cpsr")
    for k in sorted(used - loads):
        problems.append(f"{k} is used but not loaded at entry")
    written = {f"r[{n}]" for n in re.findall(r"\bp_r(\d+)\s*" + ASSIGN, body)}
    written |= {f"r[{n}]" for n in re.findall(r"&\s*p_r(\d+)", body)}
    if re.search(r"\bp_cpsr\s*" + ASSIGN, body) or re.search(r"&\s*p_cpsr", body):
        written.add("cpsr")
    for k in sorted(written - stored):
        problems.append(f"{k} is written but never stored")
    for m in re.finditer(r"goto (out_wb_\d+);", body):
        if not re.search(m.group(1) + r": \{", "\n".join(lines)):
            problems.append(f"missing shared exit {m.group(1)}")
    return problems


def functions_in(path, wanted):
    with open(path, errors="replace") as handle:
        text = handle.read()
    heads = list(re.finditer(r"^__attribute__\(\(weak\)\) u64 guest_fn_([0-9a-f]{8})\(", text, re.M))
    for m in heads:
        entry = int(m.group(1), 16)
        if entry in wanted:
            yield entry, text[m.start():text.find("__attribute__((weak, alias", m.end())]


GOOD = """__attribute__((weak)) u64 guest_fn_81000000(GuestCtx* c, u64 entry_loc) {
    if (ir_chain_full(c)) { return entry_loc; }
    /* promoted */
    u8* const m = c->mem; (void)m;
    u64 p_rv;
    u32 p_r0 = c->r[0];
    u32 p_cpsr = c->cpsr;
    switch (entry_loc) {
    case 0x1ull: goto loc_1;
    default: return entry_loc;
    }
loc_1:   /* 0x81000000/t FUN_81000000 */
    {
    if (ir_chain_full(c)) { { p_rv = 0x1ull; goto out_wb_0; } }
    p_r0 = p_r0 + 1;
    /* WB */ c->r[0] = p_r0;
    hle_call_import(c, 0x8100aaaau);   /* X::y */
    if (!c->yielded && c->r[15] == 0x81000010u && c->t == 1u) { /* RL */ p_r0 = c->r[0]; goto loc_1; }
    return 0;
    }
out_wb_0: { c->r[0] = p_r0; return p_rv; }
}
"""


class StructureChecks(unittest.TestCase):
    def test_good_fixture(self):
        self.assertEqual(check_promoted(GOOD), [])

    def test_missing_writeback_line(self):
        bad = GOOD.replace("    /* WB */ c->r[0] = p_r0;\n", "")
        self.assertTrue(any("preceding WB" in p for p in check_promoted(bad)))

    def test_leftover_context_access(self):
        bad = GOOD.replace("p_r0 = p_r0 + 1;", "c->r[3] = p_r0 + 1;")
        self.assertTrue(any("unpromoted" in p for p in check_promoted(bad)))

    def test_unaudited_helper(self):
        bad = GOOD.replace("p_r0 = p_r0 + 1;", "ir_new_helper(c, p_r0);")
        self.assertTrue(any("unaudited helper" in p for p in check_promoted(bad)))

    def test_written_never_stored(self):
        bad = GOOD.replace("c->r[0] = p_r0;", "").replace("c->r[0] = p_r0; ", "")
        self.assertTrue(any("never stored" in p for p in check_promoted(bad)))


@unittest.skipUnless(os.environ.get("W2048_PROMOTE_GEN"), "set W2048_PROMOTE_GEN to a promoted emission")
class PromotedEmission(unittest.TestCase):
    def test_pilot_functions(self):
        gen = os.environ["W2048_PROMOTE_GEN"]
        listing = os.environ.get("W2048_PROMOTE_LIST", "src/recompiler/promote-pilot.txt")
        wanted = set()
        with open(listing) as handle:
            for line in handle:
                line = line.split("#", 1)[0].strip()
                if line:
                    wanted.add(int(line, 16))
        seen = set()
        for path in sorted(glob.glob(os.path.join(gen, "guest_fn_part*.c"))):
            for entry, text in functions_in(path, wanted):
                seen.add(entry)
                self.assertEqual(check_promoted(text), [], f"0x{entry:08x}")
        self.assertEqual(seen, wanted)


@unittest.skipUnless(os.environ.get("W2048_PROMOTE_CORPUS"), "set W2048_PROMOTE_CORPUS=1 (loads the IR dump)")
class PromoteCorpus(unittest.TestCase):
    def test_reference_on_real_cfgs(self):
        import types
        listing = os.environ.get("W2048_PROMOTE_LIST", "src/recompiler/promote-pilot.txt")
        checked = []
        orig = fn.FnEmitter.promote_function

        def hooked(self, f, text):
            self.promote_check = lambda f2, lines, info: checked.append(
                (f2.entry, reference_check(lines, info)))
            return orig(self, f, text)
        fn.FnEmitter.promote_function = hooked
        try:
            out = os.environ.get("W2048_PROMOTE_OUT", "/tmp/promote-corpus")
            rc = fn.main(["build/ir-eboot.txt", "--out", out, "--acyclic-batch", "--include-cyclic",
                          "--elide-dead-flags", "--hoist-budget", "--fuse-vector-mem", "--fold-temps",
                          "--inline-calls", "--table", "--parts", "24", "--no-compile-check",
                          "--promote-list", listing])
        finally:
            fn.FnEmitter.promote_function = orig
        self.assertEqual(rc, 0)
        self.assertTrue(checked)
        for entry, problems in checked:
            self.assertEqual(problems, [], f"0x{entry:08x}")


if __name__ == "__main__":
    unittest.main()
