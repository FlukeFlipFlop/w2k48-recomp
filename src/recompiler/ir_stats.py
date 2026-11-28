#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Report what an IR dump (frontend-coverage --ir-dump) actually contains.

The dump is the input to the C emitter, so this answers the questions the emitter's
design depends on:

  * how many distinct opcodes appear, and how concentrated the use is (i.e. how much of
    an opcode table has to exist before anything can run);
  * for every opcode, the exact signature shape seen (result type + argument kinds);
  * which flag queries (GetNZFromOp and friends) are asked of which producer opcode --
    flag queries are pseudo-operations in the IR, so the C emitter has to recompute the
    flag from the parent instruction's arguments, and this is the list of cases;
  * the block terminals, i.e. what control flow the emitter has to generate;
  * block/function sizes, to size the generated code and find the outliers.

Usage: ir_stats.py <ir-dump.txt> [--top N]
"""

import argparse
import collections
import re

BLOCK = re.compile(r"^block pc=(?P<pc>[0-9a-f]{8})/(?P<mode>[ta])(?P<it>\+it[0-9a-f]{2})? "
                   r"loc=(?P<loc>[0-9a-f]{16}) end=(?P<end>[0-9a-f]{8}) (?P<function>\S+)$")
TERM = re.compile(r"^term (?P<term>.*)$")
INST = re.compile(r"^i(?P<index>\d+) (?P<type>\S+) (?P<opcode>\S+)(?P<args>.*)$")

# Flag queries are pseudo-operations: they are not instructions with their own
# semantics, they ask about the instruction they were attached to.
FLAG_QUERIES = {
    "GetCFlag", "GetNZFromOp", "GetNZCVFromOp", "GetCarryFromOp", "GetOverflowFromOp",
    "GetGEFromOp",
}


def arg_kind(operand):
    if operand.startswith("i") and operand[1:].isdigit():
        return "inst"
    if operand == "-":
        return "empty"
    head = operand.split("#")[0]
    if head.startswith("reg"):
        return "reg"
    if head.startswith("ext"):
        return "extreg"
    if head.startswith("cond"):
        return "cond"
    if head.startswith("acc"):
        return "acctype"
    return head


def terminal_head(term):
    return term.split(" ", 1)[0].lstrip("(") if term else "?"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("dump")
    parser.add_argument("--top", type=int, default=30)
    args = parser.parse_args()

    opcodes = collections.Counter()
    signatures = collections.defaultdict(collections.Counter)
    terminals = collections.Counter()
    producers = collections.defaultdict(collections.Counter)
    blocks = 0
    instructions = 0
    blocks_with_it = 0
    blocks_per_function = collections.Counter()
    blocks_per_function_order = []
    opargs = collections.defaultdict(collections.Counter)

    with open(args.dump) as dump:
        function = None
        seen_blocks = 0
        current = []          # (index, opcode, operands) of the block being read
        for line in dump:
            match = BLOCK.match(line)
            if match:
                if function is not None:
                    blocks_per_function[function] += seen_blocks
                function = match["function"]
                seen_blocks = 0
                blocks += 1
                if match["it"]:
                    blocks_with_it += 1
                current = []
                continue
            match = TERM.match(line)
            if match:
                terminals[terminal_head(match["term"])] += 1
                continue
            match = INST.match(line)
            if not match:
                continue
            instructions += 1
            opcode = match["opcode"]
            operands = match["args"].split()
            kinds = [arg_kind(operand) for operand in operands]
            opcodes[opcode] += 1
            signatures[opcode][f"{match['type']}({','.join(kinds)})"] += 1
            for kind in kinds:
                opargs[opcode][kind] += 1
            current.append((int(match["index"]), opcode, operands))
            # A flag query's first argument names the instruction it asks about.
            if opcode in FLAG_QUERIES and operands and operands[0].startswith("i"):
                parent = int(operands[0][1:])
                if parent < len(current):
                    producers[opcode][current[parent][1]] += 1
        if function is not None:
            blocks_per_function[function] += seen_blocks

    print(f"blocks                : {blocks} ({blocks_with_it} with an IT state)")
    print(f"IR instructions       : {instructions}")
    print(f"distinct opcodes      : {len(opcodes)}")
    print(f"functions (by census) : {len(blocks_per_function)}")
    print()

    running = 0
    for rank, (opcode, count) in enumerate(opcodes.most_common(), start=1):
        running += count
        if rank in (1, 10, 25, 50, 75, 100) or rank == len(opcodes):
            print(f"top {rank:>4} opcodes cover {running / instructions * 100:6.2f}% of instructions")
    print()

    print(f"=== opcode signatures (top {args.top} by use) ===")
    for opcode, count in opcodes.most_common(args.top):
        shapes = ", ".join(f"{shape} x{uses}" for shape, uses in signatures[opcode].most_common(3))
        print(f"{count:>8} {opcode:<34} {shapes}")
    print()

    print("=== block terminals ===")
    for term, count in terminals.most_common():
        print(f"{count:>8} {term}")
    print()

    print("=== flag queries and the instructions they ask about ===")
    for query in sorted(producers):
        print(f"{query}:")
        for producer, count in producers[query].most_common():
            shapes = ", ".join(f"{shape} x{uses}"
                               for shape, uses in signatures[producer].most_common(2))
            print(f"    {count:>8} {producer:<30} {shapes}")
    print()

    print("=== functions with the most blocks ===")
    for function, count in blocks_per_function.most_common(10):
        print(f"{count:>8} {function}")
    print()

    print("=== argument kinds by opcode (top 20 by use) ===")
    for opcode, count in opcodes.most_common(20):
        kinds = ", ".join(f"{kind} x{uses}" for kind, uses in opargs[opcode].most_common())
        print(f"{count:>8} {opcode:<34} {kinds}")


if __name__ == "__main__":
    main()
