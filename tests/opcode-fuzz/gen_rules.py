#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Generate the C half of the opcode fuzzer from the emitter's own tables.

The fuzzer's contract is "whatever emit_c.py would emit for opcode X, the C helper in
guest.h must compute the same thing dynarmic's JIT does for X". So the C half is not
hand-written: it is *derived* from src/recompiler/emit_c.py, whose EXPRESSIONS /
STATEMENTS / FLAG_PRODUCERS tables are the definition of what gets emitted. If the
emitter gains a rule, the fuzzer picks it up on the next build; if the emitter's rule and
guest.h disagree, the fuzzer reports it.

Writes generated_rules.h:

  * kOcRules        - one entry per opcode with a value or statement rule, each with a
                      generated evaluation function whose arguments are the IR types from
                      dynarmic's opcodes.inc, exactly as the emitter declares its locals.
  * kFlagProducers  - the (pseudo-op, parent-opcode) pairs the emitter has a rule for.
  * kGameOpcodes    - the opcodes build/emit-report.txt says the game's IR uses
                      (the coverage target).

Usage: gen_rules.py <output.h>
"""
import importlib.util
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
EMITTER_PATH = ROOT / "src/recompiler/emit_c.py"
OPCODES_INC = ROOT / "third_party/Vita3K/external/dynarmic/src/dynarmic/ir/opcodes.inc"
REPORT = ROOT / "build/emit-report.txt"

# IR type -> C type for the generated locals. emit_c.CTYPES is the emitter's own map; the
# additions here are the types the emitter only ever sees as literal arguments.
EXTRA_CTYPES = {
    "A32Reg": "u32",
    "A32ExtReg": "u32",
    "AccType": "u32",
    "Opaque": "u64",
    "Table": "u64",
    "CoprocInfo": "u64",
    "A64Reg": "u32",
    "A64Vec": "u32",
    # dynarmic spells the IR type NZCVFlags "NZCV" in opcodes.inc.
    "NZCV": "u32",
}

# IR types whose value is a *packed flag word*: dynarmic's representation of those is
# private to the backend (see docs/notes/opcode-fuzzing.md), so an opcode taking one can only
# be compared when it is driven by a flag producer, never with an arbitrary immediate.
PACKED_FLAG_TYPES = {"NZCV", "NZCVFlags"}

# How the result is narrowed before it is compared. The emitter declares a local of the
# opcode's return type, so the value the emitted code carries is exactly this narrow.
RESULT_CAST = {
    "U1": "(u32)({0} & 1u)",
    "U8": "(u8)({0})",
    "U16": "(u16)({0})",
    "U32": "(u32)({0})",
    "U64": "(u64)({0})",
    "U128": "(u128)({0})",
    "NZCVFlags": "(u32)({0})",
}

OPCODE_RE = re.compile(r"^(OPCODE|A32OPC|A64OPC)\((\w+),\s*([^,)]+)((?:,\s*[^,)]+)*)\)")


def load_emitter():
    spec = importlib.util.spec_from_file_location("emit_c_tables", EMITTER_PATH)
    module = importlib.util.module_from_spec(spec)
    sys.dont_write_bytecode = True
    spec.loader.exec_module(module)
    return module


def parse_opcodes_inc():
    """name -> (return type, [arg types]) for every opcode dynarmic defines."""
    signatures = {}
    for line in OPCODES_INC.read_text().splitlines():
        match = OPCODE_RE.match(line.strip())
        if not match:
            continue
        _, name, result, rest = match.groups()
        args = [a.strip() for a in rest.split(",") if a.strip()]
        signatures[name] = (result, args)
    return signatures


def parse_report(path):
    """The opcodes the game's IR actually uses, from the emitter's own report."""
    if not path.exists():
        return []
    names, inside = [], False
    for line in path.read_text().splitlines():
        if line.startswith("=== mapped opcodes"):
            inside = True
            continue
        if inside and line.startswith("==="):
            break
        if inside and line.strip():
            names.append(line.split()[1])
    return names


def render(template, max_args):
    """Fill {0}, {1}, ... with the generated locals a0, a1, ..."""
    text = template
    for index in range(max_args):
        text = text.replace("{%d}" % index, "a%d" % index)
    return text


def c_type(emitter, ir_type):
    if ir_type in EXTRA_CTYPES:
        return EXTRA_CTYPES[ir_type]
    if ir_type in emitter.CTYPES:
        return emitter.CTYPES[ir_type]
    return None


def arg_count_of(template):
    found = [int(m) for m in re.findall(r"\{(\d+)\}", template)]
    return max(found) + 1 if found else 0


def gen_eval(name, template, result_type, arg_types, emitter, is_statement):
    """One evaluation function for one opcode rule."""
    lines = [f"static u128 oc_{name}(GuestCtx* c, const u128* v) {{"]
    for index, ir_type in enumerate(arg_types):
        lines.append(f"    const {c_type(emitter, ir_type)} a{index} = "
                     f"({c_type(emitter, ir_type)})v[{index}];")
    lines.append("    (void)c;")
    for index in range(len(arg_types)):
        lines.append(f"    (void)a{index};")
    body = render(template, max(arg_count_of(template), len(arg_types)))
    if is_statement:
        lines.append(f"    {body}")
        lines.append("    return 0;")
    else:
        cast = RESULT_CAST.get(result_type, "(u128)({0})")
        lines.append(f"    return (u128){cast.format(body)};")
    lines.append("}")
    return lines


def gen_flag_eval(pseudo, parent, template, arg_types, emitter):
    """One evaluation function for a (pseudo-op, parent) flag rule."""
    lines = [f"static u128 of_{pseudo}_{parent}(GuestCtx* c, const u128* v) {{"]
    for index, ir_type in enumerate(arg_types):
        lines.append(f"    const {c_type(emitter, ir_type)} a{index} = "
                     f"({c_type(emitter, ir_type)})v[{index}];")
    lines.append("    (void)c;")
    for index in range(len(arg_types)):
        lines.append(f"    (void)a{index};")
    body = render(template, max(arg_count_of(template), len(arg_types)))
    # Every flag rule yields a single flag word (U1 or NZCVFlags): narrow it the way the
    # emitter's SetCpsr* consumer would.
    lines.append(f"    return (u128)(u32)({body});")
    lines.append("}")
    return lines


def main():
    out_path = pathlib.Path(sys.argv[1])
    emitter = load_emitter()
    signatures = parse_opcodes_inc()
    game = parse_report(REPORT)

    body, rules, producers, problems, unrenderable = [], [], [], [], []

    def signature_of(name):
        if name not in signatures:
            problems.append(f"no opcode signature for {name}")
            return None, []
        return signatures[name]

    def renderable(name, template, arg_types):
        """The emitter fills {0}, {1}, ... from the IR instruction's arguments; a template
        asking for an argument the opcode does not have cannot be rendered into C at all."""
        needed = arg_count_of(template)
        if needed > len(arg_types):
            unrenderable.append((name, f"template needs {needed} arguments, the IR opcode has "
                                       f"{len(arg_types)}"))
            return False
        return True

    # --- value rules ------------------------------------------------------------
    for name, (result_type, template) in sorted(emitter.EXPRESSIONS.items()):
        result_type, arg_types = signature_of(name)
        if result_type is None:
            continue
        if not renderable(name, template, arg_types):
            continue
        missing = [t for t in arg_types if c_type(emitter, t) is None]
        if missing:
            problems.append(f"{name}: unmapped arg types {missing}")
            continue
        body += gen_eval(name, template, result_type, arg_types, emitter, False)
        packed = any(t in PACKED_FLAG_TYPES for t in arg_types)
        rules.append((name, result_type, len(arg_types), f"oc_{name}", packed))

    # --- statement rules --------------------------------------------------------
    for name, template in sorted(emitter.STATEMENTS.items()):
        result_type, arg_types = signature_of(name)
        if result_type is None:
            continue
        if not renderable(name, template, arg_types):
            continue
        missing = [t for t in arg_types if c_type(emitter, t) is None]
        if missing:
            problems.append(f"{name}: unmapped arg types {missing}")
            continue
        body += gen_eval(name, template, result_type, arg_types, emitter, True)
        packed = any(t in PACKED_FLAG_TYPES for t in arg_types)
        rules.append((name, None, len(arg_types), f"oc_{name}", packed))

    # --- flag rules -------------------------------------------------------------
    for pseudo, parents in sorted(emitter.FLAG_PRODUCERS.items()):
        for parent, template in sorted(parents.items()):
            _, arg_types = signature_of(parent)
            if not arg_types and parent not in signatures:
                continue
            if not renderable(f"{pseudo} of {parent}", template, arg_types):
                continue
            missing = [t for t in arg_types if c_type(emitter, t) is None]
            if missing:
                problems.append(f"{pseudo} of {parent}: unmapped arg types {missing}")
                continue
            body += gen_flag_eval(pseudo, parent, template, arg_types, emitter)
            producers.append((pseudo, parent, len(arg_types), f"of_{pseudo}_{parent}"))

    header = [
        "// GENERATED by tests/opcode-fuzz/gen_rules.py - do not edit.",
        "//",
        "// The C half of the opcode differential fuzzer: one evaluation function per rule",
        "// emit_c.py defines, with the argument types the emitter declares and the",
        "// narrowing the emitter applies to the result. See docs/notes/opcode-fuzzing.md.",
        "#pragma once",
        "",
        "#include <stddef.h>",
        "",
        "#include \"guest.h\"",
        "",
        "struct OcRule {",
        "    const char* name;",
        "    const char* result;  // the IR result type name, nullptr for a statement rule",
        "    unsigned args;",
        "    bool packed_flags;   // takes an NZCVFlags argument: comparable only composed",
        "    u128 (*eval)(GuestCtx*, const u128*);",
        "};",
        "",
        "struct FlagProducer {",
        "    const char* pseudo;",
        "    const char* parent;",
        "    unsigned args;",
        "    u128 (*eval)(GuestCtx*, const u128*);",
        "};",
        "",
        "namespace generated {",
        "",
    ]
    header += body
    header += [
        "",
        "}  // namespace generated",
        "",
        "static const OcRule kOcRules[] = {",
    ]
    for name, result_type, nargs, function, packed in rules:
        # The IR result type, not the C type: the emitter declares a u32 local for U1/U8/U16,
        # but the *IR* value keeps its own width, and it is the IR width that decides how the
        # result has to be stored so the harness can read it back.
        ir_result = "nullptr" if result_type is None else f"\"{result_type}\""
        header.append(f"    {{\"{name}\", {ir_result}, {nargs}, "
                      f"{'true' if packed else 'false'}, generated::{function}}},")
    header += [
        "};",
        "static const size_t kOcRuleCount = sizeof kOcRules / sizeof kOcRules[0];",
        "",
        "// Rules emit_c.py has but that cannot be turned into C: its template asks for an IR",
        "// argument the opcode does not have, so the emitted code would not compile. Nothing",
        "// in this game's IR reaches them, which is why it has never noticed.",
        "struct UnrenderableRule {",
        "    const char* name;",
        "    const char* reason;",
        "};",
        "static const UnrenderableRule kUnrenderableRules[] = {",
    ]
    for name, reason in unrenderable:
        header.append(f"    {{\"{name}\", \"{reason}\"}},")
    header += [
        "};",
        "static const size_t kUnrenderableRuleCount =",
        "    sizeof kUnrenderableRules / sizeof kUnrenderableRules[0];",
        "",
        "static const FlagProducer kFlagProducers[] = {",
    ]
    for pseudo, parent, nargs, function in producers:
        header.append(f"    {{\"{pseudo}\", \"{parent}\", {nargs}, generated::{function}}},")
    header += [
        "};",
        "static const size_t kFlagProducerCount = sizeof kFlagProducers / sizeof kFlagProducers[0];",
        "",
        "// The opcodes whose IR the game actually uses, from build/emit-report.txt.",
        "static const char* const kGameOpcodes[] = {",
    ]
    for name in sorted(game):
        header.append(f"    \"{name}\",")
    header += [
        "};",
        "static const size_t kGameOpcodeCount = sizeof kGameOpcodes / sizeof kGameOpcodes[0];",
        "",
    ]

    out_path.write_text("\n".join(header))
    print(f"gen_rules.py: {len(rules)} opcode rules, {len(producers)} flag rules, "
          f"{len(game)} game opcodes -> {out_path}", file=sys.stderr)
    for problem in problems:
        print(f"  warning: {problem}", file=sys.stderr)


if __name__ == "__main__":
    main()
