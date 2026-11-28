#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

"""Build a static call graph of the decrypted eboot and classify its functions.

Why this exists: the runtime can reach a screen and still compute the wrong thing (the title
screen's BootFlowCanvas mesh is one line of vertices), and
the question "who computed this value" then has to be answered by walking *callers*, not by
reading one function. This tool turns the emitter's own IR dump (build/ir-eboot.txt) into three
files that a human (or a session) can query:

  data/callgraph/edges.csv      every cross-function edge, with its call site
  data/callgraph/functions.csv  per function: an identity hash, counters, call depth, can it
                                  block, what it is
  data/callgraph/summary.md     the totals, the category/depth tables, two neighbourhoods

`--dynamic [CSV]` folds in the edges a *run* was seen taking (`W2048_TRACE_CALLGRAPH`, default
`data/callgraph/dynamic_edges.csv`): a row the run reached gets its `dynamic_count`, a static
`indirect_call` - a `blx rN`, whose target no static analysis can know - is given the target the
run landed on and becomes `dynamic_call`, and an observed call from a block no census function
claims becomes a `dynamic_call` row of its own. `functions.csv` gains `executed_calls`: how many
calls the run was seen making from that function.

Inputs (all already produced by the pipeline; nothing here runs the game):

  data/census.csv   the census: address,name,mode,size,thunk,name_source
  data/imports-eboot.csv            the import table: the entries whose kind is "func" are the
                                    ARM thunks a call lands on (entry_addr, with 0x)
  build/ir-eboot.txt                 the dynarmic IR dump, one "block" record per basic block
  build/game/eboot.elf      only for its PT_LOAD bytes, to recover the string table

How a block is classified. The dump prints the terminal *before* the instruction list, and
dynarmic's IR has no separate "branch" terminal - a jump to a known block is `LinkBlock` whether
the guest instruction was B or BL - so the call/jump distinction comes from the block body:

  term with pc targets, and the block contains PushRSB (or writes reg14, the return address)
      -> a call:  "import" if the target is an import thunk, else "call"
  term with pc targets, no PushRSB
      -> a jump:  nothing if it stays inside the caller's [entry, entry+size);
                  "tailcall" if it lands exactly on another function's entry;
                  "branch_cross_fn" otherwise (a jump into the middle of another function)
  term (rsb) / term (fast) with PushRSB
      -> "indirect_call" (BLX rN: the target is only known at run time)
  term (rsb) / term (fast) without PushRSB
      -> a return / an indirect branch: no edge (the second is counted, not dropped silently)
  a `cond` line is a block condition; its failure target is treated like a term target

String references (the `source_hint` and the WWS/game split) come from two detectors, because the
compiler builds most 32-bit addresses with a MOVW/MOVT pair that dynarmic prints as an And32 mask
and an Or32 of the high half:

  - a full immediate in the string range, e.g. `U32#814f6ec0`
  - `SetRegister regN U32#low` followed (in the same function) by
    `And32 ... U32#ffff` + `Or32 ... U32#high0000`  ->  high0000 | low

The second is a heuristic, so it is measured instead of trusted: the summary reports how many
reconstructed addresses land exactly on a known string, land inside one, and land on something
else (data in the same range).

Function identity (`fn_hash`) is a 16-hex-digit SHA-256 prefix over the blocks' instruction
sequence - each instruction reduced to its type and opcode plus operands, with code and rodata
addresses replaced by a token because they move between APP_VERs - followed by the sorted names of
the imports it calls and the sorted string literals it references. The same function in 01.00 and
01.04 should hash the same even though every address in it changed (docs/DECISIONS.md D22).

An address is normalised in both of the shapes the IR prints it in: a whole `U32#81xxxxxx`, and the
MOVW/MOVT pair that builds one out of `U32#low` and `Or32 ... U32#high0000`. The low half is an
address fragment and is normalised with the high half; leaving it would make the hash of any
function that references a string or a vtable version-specific, which is 7,253 of the 11,822
functions here.

Usage:
  python3 tools/build_callgraph.py [--ir PATH] [--census PATH] [--imports PATH] [--elf PATH]
                                     [--out-dir DIR] [--dynamic [CSV]] [--quiet]

Output is deterministic: every file is sorted, so two runs on the same inputs are identical.
"""

import argparse
import bisect
import csv
import hashlib
import os
import re
import struct
import sys
from collections import Counter, defaultdict, deque

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# The string-address window the task fixes. The eboot's read-only data sits at the tail of the
# executable segment (APP_VER 01.04: rodata and module info from 0x813f4250), and the rw- segment
# starts at 0x81519000.
STRING_LO = 0x813F4250
STRING_HI = 0x81540000

EDGE_KINDS = ("call", "import", "tailcall", "branch_cross_fn", "indirect_call",
              "dynamic_call", "dynamic_branch")

# Where `W2048_TRACE_CALLGRAPH=<this path>` writes, and where `--dynamic` reads by default.
DEFAULT_DYNAMIC = os.path.join(REPO, "data/callgraph/dynamic_edges.csv")

# An import whose name matches one of these can block the guest thread.
BLOCKING_PATTERNS = (
    "Wait", "Delay", "ReadBufferPositive", "DisplayQueueAddEntry", "Dialog", "Sync",
    "sceKernelSleep", "sceKernelReceiveMsg", "sceAudioOutOutput",
)

BLOCK_RE = re.compile(
    r"^block pc=([0-9a-f]{8})/([ta])(?:\+it[0-9a-f]{2})? loc=([0-9a-f]{16}) "
    r"end=([0-9a-f]{8}) endloc=([0-9a-f]{16}) (\S+)$"
)
PC_RE = re.compile(r"pc=([0-9a-f]{8})/([ta])")


def log(args, message):
    if not args.quiet:
        print(message, file=sys.stderr, flush=True)


# ------------------------------------------------------------------------------- the inputs


def load_census(path):
    """address -> dict(name, mode, size, thunk)."""
    functions = {}
    with open(path, newline="") as handle:
        for row in csv.DictReader(handle):
            address = int(row["address"], 16)
            functions[address] = {
                "name": row["name"],
                "mode": row["mode"],
                "size": int(row["size"]),
                "thunk": row["thunk"].strip().lower() == "true",
            }
    return functions


def load_imports(path):
    """thunk address -> (library, name); only the rows whose kind is a function."""
    imports = {}
    with open(path, newline="") as handle:
        for row in csv.DictReader(handle):
            if row["kind"] != "func":
                continue
            imports[int(row["entry_addr"], 16)] = (row["library"], row["name"])
    return imports


def load_strings(path):
    """Every ASCII run of 6+ bytes in the ELF's PT_LOAD segments, as address -> text."""
    with open(path, "rb") as handle:
        elf = handle.read()
    if elf[:4] != b"\x7fELF" or elf[4] != 1 or elf[5] != 1:
        raise SystemExit("%s: not a 32-bit little-endian ELF" % path)
    phoff = struct.unpack_from("<I", elf, 28)[0]
    phentsize, phnum = struct.unpack_from("<HH", elf, 42)
    strings = {}
    for index in range(phnum):
        base = phoff + index * phentsize
        p_type, p_offset, p_vaddr, _paddr, p_filesz = struct.unpack_from("<5I", elf, base)
        if p_type != 1:  # PT_LOAD
            continue
        blob = elf[p_offset:p_offset + p_filesz]
        for match in re.finditer(rb"[ -~]{6,}", blob):
            strings[p_vaddr + match.start()] = match.group().decode("ascii")
    return strings


class StringIndex:
    """Address -> string, by exact start or by containment (references point inside too)."""

    def __init__(self, strings):
        self.exact = strings
        self.starts = sorted(strings)
        self.spans = [(a, a + len(strings[a])) for a in self.starts]

    def lookup(self, address):
        """(text, "exact" | "inside" | None)."""
        text = self.exact.get(address)
        if text is not None:
            return text, "exact"
        index = bisect.bisect_right(self.starts, address) - 1
        if index >= 0:
            start, end = self.spans[index]
            if start <= address < end:
                return self.exact[start], "inside"
        return None, None


# ------------------------------------------------------------------------------- the IR walk


def _is_wws(text):
    return "WWS/" in text or "wws_sdk" in text or "wws" in text.lower()


def _is_game(text):
    return ("Frontend/" in text or "FE/" in text or "Boot" in text or "Race" in text
            or "Game/" in text or "Data\\" in text or "Data/" in text)


def instruction_signature(parts):
    """One IR instruction reduced to what survives a version change: its type, its opcode and its
    operands, with code and rodata addresses replaced by a token.

    The addresses have to go. dynarmic prints a code location as `U64#18xxxxxxx` (the Thumb bit in
    the high word) and a data address as `U32#81xxxxxx`; both move when the image is rebuilt, and
    keeping them would make every hash version-specific - which is the one thing `fn_hash` is for.
    Immediate constants that are not addresses stay: they are what the instruction computes."""
    if len(parts) < 3:
        return None
    out = [parts[1], parts[2]]
    for token in parts[3:]:
        if token.startswith("U32#"):
            value = int(token[4:], 16)
            out.append("U32#addr" if 0x81000000 <= value < 0x82000000 else token)
        elif token.startswith("U64#"):
            value = int(token[4:], 16)
            address = value & 0xFFFFFFFF
            if value >> 32 <= 1 and 0x81000000 <= address < 0x82000000:
                out.append("U64#addr")
            else:
                out.append(token)
        else:
            out.append(token)
    return "|".join(out)


class FunctionStats:
    __slots__ = (
        "blocks", "direct_calls", "import_calls", "tail_calls", "indirect_calls",
        "cross_branches", "indirect_branches", "cond_edges", "callees", "hint",
        "signatures", "import_names", "strings",
    )

    def __init__(self):
        self.blocks = 0
        self.direct_calls = 0
        self.import_calls = 0
        self.tail_calls = 0
        self.indirect_calls = 0
        self.cross_branches = 0
        self.indirect_branches = 0
        self.cond_edges = 0
        self.callees = set()
        self.hint = None
        # fn_hash inputs: (block pc, joined instruction signatures), the imports called by name,
        # and the string literals referenced (whichever detector found them).
        self.signatures = []
        self.import_names = set()
        self.strings = set()

    def hint_priority(self, text):
        """Keep the most informative string: a WWS path outranks a game one."""
        if self.hint is None:
            self.hint = text
            return
        if _is_wws(text) and not _is_wws(self.hint):
            self.hint = text


class BlockRecord:
    """One walked block: where it is, what it ends in, and what it calls.

    `function` is the dump's own attribution, which says "outside" for every block the census
    does not cover - that is the label the attribution phase exists to replace."""

    __slots__ = ("pc", "mode", "end", "function", "term", "cond_targets", "has_push", "has_lr",
                 "hints", "signature", "term_targets", "term_shape", "is_call")

    def __init__(self, pc, mode, end, function):
        self.pc = pc
        self.mode = mode
        self.end = end
        self.function = function
        self.term = ""
        self.cond_targets = []
        self.has_push = False
        self.has_lr = False
        self.hints = []
        self.signature = []
        self.term_targets = [int(address, 16) for address, _mode in PC_RE.findall(self.term)]
        self.term_shape = "?"
        self.is_call = False

    def close(self):
        """Derive the two things the rest of the file asks about: the targets and the shape."""
        self.term_targets = [int(address, 16) for address, _mode in PC_RE.findall(self.term)]
        self.term_shape = _term_shape(self.term)
        self.is_call = self.has_push or self.has_lr
        return self


class CallGraph:
    def __init__(self, census, imports, strings):
        self.census = census
        self.imports = imports
        self.strings = strings
        self.starts = sorted(census)
        self.stats = defaultdict(FunctionStats)
        self.edges = set()
        # The walked blocks and the function each one belongs to: Attribution fills both, and
        # finish_blocks is what turns them into edges. `blocks_outside` is the residue - blocks no
        # phase could place, which the summary reports so it cannot grow unnoticed.
        self.blocks = []
        self.by_pc = {}
        self.owners = {}
        self.blocks_total = 0
        self.blocks_outside = 0
        self.blocks_absorbed = 0
        self.synthetic_blocks = 0
        self.blocks_header_disagrees = 0
        self.string_refs = Counter()
        self.string_hits = Counter()
        self.propagated_wws = 0
        # Blocks the census does not claim, with the terminal they end in: what a cross-function
        # branch actually lands on (see "what branch_cross_fn means" in the summary).
        self.outside_blocks = {}
        # Call targets that are not census entries: the functions the census is missing.
        self.unknown_call_targets = Counter()
        self.local_helper_calls = Counter()
        self.cyclic = set()

    # -- attribution -------------------------------------------------------------------

    def function_at(self, address):
        """The census function whose [entry, entry+size) holds `address`, or None."""
        index = bisect.bisect_right(self.starts, address) - 1
        if index >= 0:
            entry = self.starts[index]
            record = self.census[entry]
            if entry <= address < entry + record["size"]:
                return entry
        return None

    def target_name(self, address):
        if address in self.imports:
            return self.imports[address][1]
        record = self.census.get(address)
        if record is not None:
            return record["name"]
        return ""

    # -- which function a block belongs to ------------------------------------------------

    def owner_of(self, address):
        """The function that owns a block, or None for a byte no function claims.

        The exact map first (it is what the attribution produced, and it knows about absorbed
        epilogues and synthetic functions), then the census ranges for an address that is not a
        block start."""
        owner = self.owners.get(address)
        if owner is not None:
            return owner
        return self.function_at(address)

    def finish_blocks(self):
        """Turn the walked blocks into edges and per-function counters, using the owners the
        attribution assigned."""
        for block in self.blocks:
            self.blocks_total += 1
            self.by_pc.setdefault(block.pc, block)
            owner = self.owner_of(block.pc)
            if owner is None:
                self.blocks_outside += 1
                self.outside_blocks[block.pc] = block.term_shape
                continue
            if block.function == "outside":
                self.blocks_absorbed += 1
            elif self.census[owner]["name"] != block.function:
                self.blocks_header_disagrees += 1
            if self.census[owner].get("synthetic"):
                self.synthetic_blocks += 1
            name = self.census[owner]["name"]
            stats = self.stats[owner]
            stats.blocks += 1
            stats.signatures.append((block.pc, "".join(block.signature)))
            for text in block.hints:
                stats.hint_priority(text)
                stats.strings.add(text)

            is_call = block.is_call
            targets = []
            for address, _mode in PC_RE.findall(block.term):
                value = int(address, 16)
                if value not in targets:
                    targets.append(value)

            for target in targets:
                if target in self.imports:
                    kind = "import"
                    stats.import_calls += 1
                    stats.import_names.add(self.imports[target][1])
                elif is_call:
                    kind = "call"
                    stats.direct_calls += 1
                    callee = self.owner_of(target)
                    if callee is None:
                        self.unknown_call_targets[target] += 1
                    elif callee != target:
                        self.local_helper_calls[target] += 1
                else:
                    if self.owner_of(target) == owner:
                        continue        # a jump inside the function is not a cross-function edge
                    kind = "tailcall" if target in self.census else "branch_cross_fn"
                    if kind == "tailcall":
                        stats.tail_calls += 1
                    else:
                        stats.cross_branches += 1
                stats.callees.add(target)
                self.edges.add((owner, name, block.pc, target, self.target_name(target), kind))

            if not targets and ("rsb" in block.term or "fast" in block.term):
                if is_call:
                    stats.indirect_calls += 1
                    self.edges.add((owner, name, block.pc, "indirect", "indirect",
                                    "indirect_call"))
                elif "fast" in block.term:
                    stats.indirect_branches += 1

            # A block's own condition (dynarmic keeps it outside the instruction list): the
            # failure target is a jump like any other, but it is never a call.
            for target in block.cond_targets:
                if self.owner_of(target) == owner:
                    continue
                kind = "tailcall" if (target in self.census or target in self.imports) \
                    else "branch_cross_fn"
                if kind == "tailcall":
                    stats.tail_calls += 1
                else:
                    stats.cross_branches += 1
                stats.cond_edges += 1
                stats.callees.add(target)
                self.edges.add((owner, name, block.pc, target, self.target_name(target), kind))

    # -- string references -------------------------------------------------------------

    def note_string_ref(self, address, detector):
        text, where = self.strings.lookup(address)
        self.string_refs[detector] += 1
        if text is None:
            self.string_hits["other"] += 1
            return None
        self.string_hits[where] += 1
        return text

    # -- reading the dump --------------------------------------------------------------

    def read_blocks(self, ir_path):
        """Every block of the dump, with its terminal, its targets and what it calls.

        The dump prints a block's terminal *before* its instructions, so a block is only complete
        when the next header arrives. String references and the WWS/game hint are found here
        because they need the string index and the MOVW/MOVT pairing is per function."""
        blocks = []
        current = None
        # MOVW/MOVT reconstruction: register -> low 16 bits, kept per function because the two
        # halves are often a block or two apart. The interleaved shape (MOVW r1; MOVW r2; MOVT
        # r1; MOVT r2) means the high half pairs with the register its `GetRegister` names, not
        # with the last register written.
        reg_low = {}
        reg_chunk = {}
        active_reg = None
        current_function = None

        def complete(record):
            if record is not None:
                blocks.append(record.close())

        with open(ir_path, "r", errors="replace") as handle:
            for line in handle:
                first = line[0]
                if first == "b":
                    match = BLOCK_RE.match(line.rstrip("\n"))
                    if match is None:
                        current = None
                        continue
                    complete(current)
                    name = match.group(6)
                    if name != current_function:
                        current_function = name
                        reg_low = {}
                        reg_chunk = {}
                        active_reg = None
                    current = BlockRecord(int(match.group(1), 16), match.group(2),
                                          int(match.group(4), 16), name)
                    continue
                if current is None:
                    continue
                if first == "t":
                    current.term = line.rstrip("\n")[len("term "):]
                    continue
                if first == "c":
                    for address, _mode in PC_RE.findall(line):
                        current.cond_targets.append(int(address, 16))
                    continue
                if first != "i":
                    continue
                if "PushRSB" in line:
                    current.has_push = True
                signature_text = instruction_signature(line.split())
                if signature_text is not None:
                    current.signature.append(signature_text)
                    current.signature.append("\n")
                if "GetRegister" in line:
                    parts = line.split()
                    reg = next((t for t in parts if t.startswith("reg")), None)
                    if reg is not None:
                        active_reg = reg
                if "U32#" in line:
                    parts = line.split()
                    if len(parts) > 2:
                        op = parts[2]
                        value = None
                        for token in parts:
                            if token.startswith("U32#"):
                                value = int(token[4:], 16)
                                break
                        if value is not None:
                            if op == "SetRegister" and value < 0x10000:
                                reg = next((t for t in parts if t.startswith("reg")), None)
                                if reg is not None:
                                    reg_low[reg] = value
                                    reg_chunk[reg] = len(current.signature) - 2
                            elif op == "Or32" and value >= 0x81000000 \
                                    and (value & 0xFFFF) == 0:
                                low = reg_low.get(active_reg) if active_reg else None
                                if low is not None:
                                    address = (value | low) & 0xFFFFFFFF
                                    # The low half is part of an address, so it must not enter
                                    # fn_hash: replace the immediate in the chunk that set it.
                                    at = reg_chunk.pop(active_reg, None)
                                    reg_low.pop(active_reg, None)
                                    if at is not None and 0 <= at < len(current.signature):
                                        current.signature[at] = re.sub(
                                            r"U32#[0-9a-f]+$", "U32#addrlow",
                                            current.signature[at])
                                    if STRING_LO <= address < STRING_HI:
                                        text = self.note_string_ref(address, "movw_movt")
                                        if text is not None:
                                            current.hints.append(text)
                            elif STRING_LO <= value < STRING_HI:
                                text = self.note_string_ref(value, "immediate")
                                if text is not None:
                                    current.hints.append(text)
                if "SetRegister" in line and " reg14 " in line:
                    current.has_lr = True
        complete(current)
        self.blocks = blocks
        return blocks

    # -- derived facts -----------------------------------------------------------------

    def function_hashes(self):
        """entry -> 16-hex-digit SHA-256 prefix of the function's version-independent identity.

        Blocks are fed in pc order so the hash does not depend on the order the dump happened to
        emit them in, and every component is sorted or ordered, so two runs agree."""
        hashes = {}
        for entry in self.census:
            stats = self.stats.get(entry)
            digest = hashlib.sha256()
            if stats is not None:
                for _pc, text in sorted(stats.signatures):
                    digest.update(text.encode())
                    digest.update(b"\x00")
                for name in sorted(stats.import_names):
                    digest.update(b"i" + name.encode() + b"\x00")
                for text in sorted(stats.strings):
                    digest.update(b"s" + text.encode() + b"\x00")
            hashes[entry] = digest.hexdigest()[:16]
        return hashes

    def guest_call_graph(self):
        """caller -> {callee} over call and tailcall edges (imports and indirect excluded)."""
        graph = defaultdict(set)
        callers = defaultdict(set)
        for caller, _cn, _site, target, _tn, kind in self.edges:
            if kind not in ("call", "tailcall"):
                continue
            if not isinstance(target, int):
                continue
            graph[caller].add(target)
            callers[target].add(caller)
        return graph, callers

    def import_edges(self):
        """caller -> {import thunk} over import edges."""
        graph = defaultdict(set)
        for caller, _cn, _site, target, _tn, kind in self.edges:
            if kind == "import" and isinstance(target, int):
                graph[caller].add(target)
        return graph

    def leaf_depths(self):
        """leaf_depth per entry: 0 for no guest calls, 1 + max(callee), -1 for cycles/indirect."""
        graph, _callers = self.guest_call_graph()
        nodes = set(self.census)
        nodes.update(graph)
        cyclic = strongly_connected_cycles(nodes, graph)
        self.cyclic = cyclic
        depth = {}
        for node in topological_order(nodes, graph):
            if node in cyclic:
                depth[node] = -1
                continue
            callees = [c for c in graph.get(node, ()) if c in self.census and c != node]
            if not callees:
                depth[node] = 0
                continue
            worst = -1
            for callee in callees:
                value = depth.get(callee)
                if value is None:
                    value = 0  # a callee outside the walk is a leaf as far as we can tell
                worst = max(worst, value)
            depth[node] = -1 if worst < 0 else worst + 1
        for entry, stats in self.stats.items():
            if stats.indirect_calls:
                depth[entry] = -1
        return depth

    def can_yield(self):
        """Entries that can transitively reach a blocking import, or make an indirect call."""
        graph, _callers = self.guest_call_graph()
        import_graph = self.import_edges()
        reverse = defaultdict(set)
        for caller, callees in graph.items():
            for callee in callees:
                reverse[callee].add(caller)
        seeds = set()
        for caller, thunks in import_graph.items():
            for thunk in thunks:
                name = self.imports.get(thunk, ("", ""))[1]
                if any(pattern in name for pattern in BLOCKING_PATTERNS):
                    seeds.add(caller)
        for entry, stats in self.stats.items():
            if stats.indirect_calls:
                seeds.add(entry)
        reached = set(seeds)
        frontier = list(seeds)
        while frontier:
            node = frontier.pop()
            for caller in reverse.get(node, ()):
                if caller not in reached:
                    reached.add(caller)
                    frontier.append(caller)
        return reached

    def categories(self, depths):
        graph, callers = self.guest_call_graph()
        import_graph = self.import_edges()
        category = {}
        hint = {}
        for entry, record in self.census.items():
            stats = self.stats.get(entry)
            if record["thunk"]:
                category[entry] = "Import_Stub"
                hint[entry] = ""
                continue
            text = stats.hint if stats else None
            if text is not None and _is_wws(text):
                category[entry] = "WWS_SDK"
            elif text is not None and _is_game(text):
                category[entry] = "Game_W2048"
            elif record.get("synthetic"):
                category[entry] = "Synthetic"
            elif stats is not None and stats.blocks and _is_std_leaf(stats):
                category[entry] = "StdLib_Leaf"
            else:
                category[entry] = "Unknown"
            hint[entry] = text or ""
        # WWS_SDK spreads to callees that nothing but WWS code calls: the SDK's own helpers do
        # not carry a path string of their own.
        changed = True
        while changed:
            changed = False
            for entry, record in self.census.items():
                if record["thunk"] or category[entry] == "WWS_SDK":
                    continue
                if hint.get(entry):
                    continue  # its own string already said what it is
                who = callers.get(entry)
                if not who:
                    continue
                if all(category.get(caller) == "WWS_SDK" for caller in who):
                    category[entry] = "WWS_SDK"
                    self.propagated_wws += 1
                    changed = True
        return category, hint


def _term_shape(term):
    """A short label for a block's terminal, for the cross-branch statistics."""
    if "(rsb)" in term:
        return "rsb"
    if "(fast)" in term:
        return "fast"
    if "(ret)" in term:
        return "ret"
    if "checkhalt" in term:
        return "checkhalt"
    if "(link" in term or "(linkfast" in term:
        return "link"
    if "(if " in term:
        return "if"
    return "other"


def _is_std_leaf(stats):
    """No guest calls at all: what is left is libc/bit-twiddling, not game logic."""
    if stats is None:
        return True
    return not (stats.direct_calls or stats.tail_calls or stats.indirect_calls)


def strongly_connected_cycles(nodes, graph):
    """Nodes in a cycle: an SCC of size > 1, or a self-loop. Iterative Tarjan."""
    index_of = {}
    low = {}
    on_stack = set()
    stack = []
    in_cycle = set()
    counter = [0]

    for root in nodes:
        if root in index_of:
            continue
        index_of[root] = low[root] = counter[0]
        counter[0] += 1
        stack.append(root)
        on_stack.add(root)
        work = [[root, iter(sorted(graph.get(root, ())))]]
        while work:
            frame = work[-1]
            node, children = frame
            advanced = False
            for child in children:
                if child not in nodes:
                    continue
                if child not in index_of:
                    index_of[child] = low[child] = counter[0]
                    counter[0] += 1
                    stack.append(child)
                    on_stack.add(child)
                    work.append([child, iter(sorted(graph.get(child, ())))])
                    advanced = True
                    break
                if child in on_stack:
                    low[node] = min(low[node], index_of[child])
            if advanced:
                continue
            work.pop()
            if work:
                parent = work[-1][0]
                low[parent] = min(low[parent], low[node])
            if low[node] == index_of[node]:
                component = []
                while True:
                    member = stack.pop()
                    on_stack.discard(member)
                    component.append(member)
                    if member == node:
                        break
                if len(component) > 1:
                    in_cycle.update(component)
    for node, callees in graph.items():
        if node in callees:
            in_cycle.add(node)
    return in_cycle


def topological_order(nodes, graph):
    """Callees before callers; cycle members come out in some order (they are -1 anyway)."""
    remaining = {node: set(c for c in graph.get(node, ()) if c in nodes) for node in nodes}
    reverse = defaultdict(set)
    for node, callees in remaining.items():
        for callee in callees:
            reverse[callee].add(node)
    ready = [node for node in nodes if not remaining[node]]
    order = []
    seen = set()
    while ready:
        node = ready.pop()
        if node in seen:
            continue
        seen.add(node)
        order.append(node)
        for caller in reverse.get(node, ()):
            if caller in seen:
                continue
            pending = remaining[caller]
            pending.discard(node)
            if not pending:
                ready.append(caller)
    for node in nodes:
        if node not in seen:
            order.append(node)
    return order



class Attribution:
    """Which function owns each walked block.

    Ghidra's census covers `[entry, entry + size)` and nothing else: 40,675 of the 300,236 walked
    blocks fall outside every range. Those blocks are where the graph used to lose its edges - they
    are 13.55 % of the walk, and every `caller_name == "outside"` row a run produced. Two phases
    put them somewhere:

    **A - absorb into the function the block belongs to.** A non-call branch from an owned block
    into the gap (`b .Lepilogue`, a conditional arm, a `cond` failure) pulls the target and its
    non-call successors in. A block that two functions both branch to is *shared*: one owner for
    the edge attribution, and the other recorded as an extra owner, which is what
    `block_owners.csv` carries for the function-level emitter.

    **B - promote to a synthetic function.** What is left is code the census never had a function
    for: the `.init_array` constructors the loader calls through `blx` (345 distinct targets in
    `dynamic_edges.csv`), callbacks installed with `MOVW`/`MOVT`, and small helpers Ghidra folded
    away. A remaining block a call reaches - statically or in the dynamic trace - is an entry, and
    its non-call successors are its body. A remaining component that makes a call or returns is
    function-shaped without an observed entry, so its root becomes one. A component that only
    branches (a switch-case cluster the `tbb`/`tbh` seeded, or a shared tail) is not a function:
    it is absorbed by the nearest preceding census function, which is the gap rule.

    Every traversal runs in ascending PC order and every claim is first-come, so two runs assign
    every block the same owner."""

    def __init__(self, blocks, census, imports, dynamic_rows):
        self.census = census
        self.imports = imports
        self.owners = {}
        self.extra = {}
        self.synthetics = {}
        self.starts = sorted(census)
        self.by_pc = {}
        for block in blocks:
            self.by_pc.setdefault(block.pc, block)
        self.call_entries = set()
        for block in blocks:
            if block.is_call:
                for target in block.term_targets:
                    if target not in imports:
                        self.call_entries.add(target)
        self.dynamic_entries = {row["target"] for row in dynamic_rows if row["kind"] == "call"}
        self.counts = Counter()

    # -- the two questions every phase asks --------------------------------------------

    def in_census(self, pc):
        index = bisect.bisect_right(self.starts, pc) - 1
        if index >= 0:
            entry = self.starts[index]
            if entry <= pc < entry + self.census[entry]["size"]:
                return entry
        return None

    def needs_owner(self, pc):
        return self.in_census(pc) is None and pc not in self.owners

    def successors(self, block):
        """Where a block can go without calling anything: its terminal and its failed condition."""
        if block.is_call:
            return []
        targets = list(block.term_targets)
        targets.extend(block.cond_targets)
        return targets

    def previous_census(self, pc):
        index = bisect.bisect_right(self.starts, pc) - 1
        return self.starts[index] if index >= 0 else None

    # -- the phases --------------------------------------------------------------------

    def run(self):
        self.phase_a_absorb()
        self.phase_b_entries()
        self.phase_b_components()
        self.absorb_tails()
        self.promote_orphans()
        self.finish_synthetics()
        self.counts["absorbed_blocks"] = sum(
            1 for pc, owner in self.owners.items() if self.in_census(pc) is None)
        self.counts["synthetic_functions"] = len(self.synthetics)
        self.counts["synthetic_blocks"] = sum(
            1 for owner in self.owners.values() if owner in self.synthetics)
        self.counts["shared_epilogue_blocks"] = len(self.extra)
        self.counts["unowned_blocks"] = sum(1 for pc in self.by_pc if self.needs_owner(pc))
        return self

    def phase_a_absorb(self):
        pending = deque()
        for block in sorted(self.by_pc.values(), key=lambda record: record.pc):
            owner = self.in_census(block.pc)
            if owner is None:
                continue
            self.owners.setdefault(block.pc, owner)
            for target in self.successors(block):
                if target not in self.by_pc or self.in_census(target) is not None:
                    continue
                known = self.owners.get(target)
                if known is not None:
                    if known != owner:
                        self.extra.setdefault(target, set()).add(owner)
                    continue
                self.owners[target] = owner
                pending.append(target)
        while pending:
            pc = pending.popleft()
            owner = self.owners[pc]
            for target in self.successors(self.by_pc[pc]):
                if target not in self.by_pc or self.in_census(target) is not None:
                    continue
                if target not in self.owners:
                    self.owners[target] = owner
                    pending.append(target)

    def phase_b_entries(self):
        entries = []
        for pc in self.call_entries | self.dynamic_entries:
            if pc in self.by_pc and self.needs_owner(pc):
                entries.append(pc)
        for pc in sorted(entries):
            self.promote(pc)

    def components(self):
        """The still-unowned blocks grouped along non-call edges, in descending size order of
        address (i.e. deterministic: each component starts at its lowest block)."""
        remaining = sorted(pc for pc in self.by_pc if self.needs_owner(pc))
        inside = set(remaining)
        seen = set()
        out = []
        for pc in remaining:
            if pc in seen:
                continue
            stack = [pc]
            member = []
            while stack:
                current = stack.pop()
                if current in seen:
                    continue
                seen.add(current)
                member.append(current)
                for target in self.successors(self.by_pc[current]):
                    if target in inside and target not in seen:
                        stack.append(target)
            out.append(sorted(member))
        return out

    def function_shaped(self, member):
        """A component that makes a call or returns is a function body; one that only branches is
        a tail of the function in front of it."""
        for pc in member:
            block = self.by_pc[pc]
            if block.is_call or block.term_shape in ("rsb", "ret"):
                return True
        return False

    def root_of(self, member):
        """The component's entry: the lowest block nothing inside the component branches to."""
        inside = set(member)
        targeted = set()
        for pc in member:
            for target in self.successors(self.by_pc[pc]):
                if target in inside:
                    targeted.add(target)
        roots = [pc for pc in member if pc not in targeted]
        return min(roots) if roots else min(member)

    def promote(self, entry):
        """A synthetic function at `entry`, named `SYN_<entry>`, owning the entry and its
        non-call successors."""
        if entry in self.synthetics:
            return entry
        block = self.by_pc[entry]
        self.synthetics[entry] = {
            "name": "SYN_%08x" % entry,
            "mode": block.mode,
            "size": 0,
            "thunk": False,
            "synthetic": True,
        }
        self.owners[entry] = entry
        pending = deque([entry])
        while pending:
            pc = pending.popleft()
            for target in self.successors(self.by_pc[pc]):
                if target not in self.by_pc or self.in_census(target) is not None:
                    continue
                if target not in self.owners:
                    self.owners[target] = entry
                    pending.append(target)
        return entry

    def promote_component(self, member):
        root = self.promote(self.root_of(member))
        for pc in member:                   # a component need not be reachable from its root
            if self.needs_owner(pc):
                self.owners[pc] = root

    def phase_b_components(self):
        for member in self.components():
            if self.function_shaped(member):
                self.promote_component(member)

    def absorb_tails(self):
        for member in self.components():
            if self.function_shaped(member):
                continue
            owner = self.previous_census(member[0])
            if owner is None:
                continue                    # no census function in front: promote_orphans does it
            for pc in member:
                self.owners[pc] = owner
            self.counts["tail_blocks"] += len(member)

    def promote_orphans(self):
        """Nothing may stay outside - every one of these blocks is code the walk reached."""
        for member in self.components():
            self.promote_component(member)

    def finish_synthetics(self):
        owned = defaultdict(list)
        for pc, owner in self.owners.items():
            if owner in self.synthetics:
                owned[owner].append(pc)
        for entry, record in self.synthetics.items():
            pcs = sorted(owned.get(entry, [entry]))
            end = max(self.by_pc[pc].end for pc in pcs)
            record["size"] = max(1, end - entry)
            record["blocks"] = len(pcs)


# ------------------------------------------------------------------------------- the outputs


def load_dynamic_edges(path):
    """The rows `W2048_TRACE_CALLGRAPH` writes: one per transition between two functions that a
    run was seen making, keyed on (the block it left, the entry it arrived at)."""
    rows = []
    with open(path, newline="") as handle:
        for row in csv.DictReader(handle):
            rows.append({
                "caller": row["caller_fn"],
                "site": int(row["call_site_pc"], 16),
                "target": int(row["callee_entry_pc"], 16),
                "callee": row["callee_fn"],
                "kind": row["kind"],
                "count": int(row["count"]),
            })
    return rows


def merge_dynamic(graph, edges, rows):
    """Fold the edges a run was seen taking into the static rows, in place.

    The join is exact because both sides key an edge on the *block pc* it leaves: the static graph
    emits one row per block, so `(site_pc, target_addr)` names the same edge on both sides.

    Three things happen:

    - an observed edge the static graph already has gets its `dynamic_count` (it was taken);
    - an observed `call` at a site the static graph could only call `indirect_call` replaces the
      placeholder target - that is the point of the exercise, since a `blx rN` has no static
      target - and a *second* target at the same site is added as its own row (one call site,
      several virtual methods, is the normal case);
    - an observed `call` with no static row at its site is added as `dynamic_call`. Those are
      calls out of blocks no census function claims (13.6 % of the walk), which the static graph
      drops with the rest of the outside-block rows.

    An observed `tail_or_branch` with no static row is not added: most are returns - `pop {pc}`
    leaves r14 alone, so the runtime cannot tell a return from a branch - and a return's target is
    a continuation inside the caller, not an edge. The exception is a branch out of a block whose
    terminal is a jump rather than a return (`graph.by_pc`), which no static row covers; that is
    added as `dynamic_branch`.

    Returns (counters, executed): `executed` is call executions per census entry, for the
    `executed_calls` column.

    The caller is resolved from the *block* that made the call, not from the name the trace
    recorded: the trace was written by a runtime that labels every block outside Ghidra's ranges
    `outside`, and the attribution has since found out which function those blocks belong to."""
    names = {record["name"]: entry for entry, record in graph.census.items()}
    by_pair = {}
    indirect = {}
    sites = set()
    for index, edge in enumerate(edges):
        sites.add(edge[2])
        if isinstance(edge[3], int):
            by_pair[(edge[2], edge[3])] = index
        elif edge[5] == "indirect_call":
            indirect.setdefault(edge[2], index)
    added = set()
    stats = Counter()
    executed = Counter()

    def resolve_caller(row):
        owner = graph.owner_of(row["site"])
        if owner is not None:
            return owner
        return names.get(row["caller"])

    def resolve_callee(row):
        owner = graph.owner_of(row["target"])
        if owner is not None:
            return graph.census[owner]["name"]
        return row["callee"] if row["callee"] not in ("", "outside") else ""

    for row in rows:
        site, target, count = row["site"], row["target"], row["count"]
        caller_entry = resolve_caller(row)
        if caller_entry is None:
            # A site the attribution could not place: adding a row for it would put the very
            # "outside" caller back that this pass exists to remove.
            stats["unattributed"] += 1
            continue
        executed[caller_entry] += count
        index = by_pair.get((site, target))
        if index is not None:
            edges[index][6] = count
            stats["matched"] += 1
            continue
        index = indirect.pop(site, None)
        if index is not None and row["kind"] == "call":
            edges[index][3] = target
            edges[index][4] = resolve_callee(row)
            edges[index][5] = "dynamic_call"
            edges[index][6] = count
            by_pair[(site, target)] = index
            stats["resolved_indirect"] += 1
            continue
        site_block = graph.by_pc.get(site)
        branch_without_row = (site_block is not None and not site_block.is_call
                              and site_block.term_shape not in ("rsb", "ret"))
        if row["kind"] == "call" or branch_without_row:
            key = (site, target, row["kind"])
            if key in added:
                continue
            added.add(key)
            edges.append([caller_entry, graph.census[caller_entry]["name"], site, target,
                          resolve_callee(row),
                          "dynamic_call" if row["kind"] == "call" else "dynamic_branch", count])
            stats["added_call" if row["kind"] == "call" else "added_branch"] += 1
            continue
        stats["unmatched_" + row["kind"]] += 1
    stats["indirect_unresolved"] = len(indirect)
    stats["observed"] = len(rows)
    return stats, executed


def write_block_owners(path, blocks, owners, extra, census):
    """`block_pc,mode,owner_entry,owner_name` for every walked block.

    One row per (block, owner). A block appears more than once only when it is a *shared*
    epilogue - two functions branch to it - and then the function-level emitter emits it in both,
    which is what keeps each function's `goto`s inside its own body.

    Ownership is a property of the PC, not of the dynarmic location: two blocks at one PC (the
    same code inside and outside an IT block) are the same function's code."""
    rows = []
    for block in sorted(blocks, key=lambda record: record.pc):
        entry = owners.get(block.pc)
        if entry is None:
            continue
        for owner in sorted({entry} | extra.get(block.pc, set())):
            rows.append((block.pc, block.mode, owner, census[owner]["name"]))
    with open(path, "w", newline="") as handle:
        text = csv.writer(handle, lineterminator="\n")
        text.writerow(["block_pc", "mode", "owner_entry", "owner_name"])
        for pc, mode, owner, name in rows:
            text.writerow(["0x%08x" % pc, mode, "0x%08x" % owner, name])
    return len(rows)


def write_edges(path, edges):
    """`edges` rows are `[caller, caller_name, site, target, target_name, kind, observed]`, where
    `observed` is how many times a run was seen taking the edge (`None` for a purely static row)."""
    rows = sorted(edges, key=lambda e: (e[0], e[2], str(e[3]), e[5]))
    with open(path, "w", newline="") as handle:
        writer = csv.writer(handle, lineterminator="\n")
        writer.writerow(["caller_addr", "caller_name", "site_pc", "target_addr",
                         "target_name", "edge_kind", "dynamic_count"])
        for caller, caller_name, site, target, target_name, kind, observed in rows:
            target_text = target if isinstance(target, str) else "0x%08x" % target
            writer.writerow(["0x%08x" % caller, caller_name, "0x%08x" % site, target_text,
                             target_name, kind, "" if observed is None else str(observed)])
    return len(rows)


def depth_bucket(depth):
    if depth < 0:
        return "-1"
    if depth >= 3:
        return "3+"
    return str(depth)


def write_functions(path, graph, depths, yields, categories, hints, hashes, executed=None):
    callers_by_target = defaultdict(set)
    _graph, callers = graph.guest_call_graph()
    for target, who in callers.items():
        callers_by_target[target].update(who)
    for caller, _cn, _site, target, _tn, kind in graph.edges:
        if kind == "import" and isinstance(target, int):
            callers_by_target[target].add(caller)

    rows = []
    for entry in sorted(graph.census):
        record = graph.census[entry]
        stats = graph.stats.get(entry) or FunctionStats()
        rows.append([
            "0x%08x" % entry,
            record["name"],
            hashes.get(entry, ""),
            record["mode"],
            str(record["size"]),
            str(stats.blocks),
            str(stats.direct_calls),
            str(stats.import_calls),
            str(stats.tail_calls),
            str(stats.indirect_calls),
            str(stats.cross_branches),
            str(len(stats.callees)),
            str(len(callers_by_target.get(entry, ()))),
            str(depths.get(entry, 0)),
            "1" if entry in yields else "0",
            categories.get(entry, "Unknown"),
            hints.get(entry, ""),
            str((executed or {}).get(entry, 0)),
        ])
    with open(path, "w", newline="") as handle:
        writer = csv.writer(handle, lineterminator="\n")
        writer.writerow([
            "entry_addr", "name", "fn_hash", "mode", "size", "block_count", "direct_calls",
            "import_calls", "tail_calls", "indirect_calls", "cross_branches",
            "callees_unique", "callers_unique", "leaf_depth", "can_yield", "category",
            "source_hint", "executed_calls",
        ])
        writer.writerows(rows)
    return len(rows)


def neighbourhood(graph, edges, entry, up=2, down=2):
    """The call chain around one function: `up` hops of callers, `down` hops of callees."""
    callers = defaultdict(set)
    callees = defaultdict(set)
    for row in edges:
        caller, _cn, _site, target, _tn, kind = row[:6]
        if not isinstance(target, int):
            continue
        if kind in ("call", "tailcall", "import", "dynamic_call"):
            if caller != 0:
                callees[caller].add(target)
                callers[target].add(caller)

    def describe(address):
        if address in graph.imports:
            return "%s (%s, import)" % (graph.imports[address][1], graph.imports[address][0])
        record = graph.census.get(address)
        if record is None:
            owner = graph.owner_of(address)
            if owner is not None:
                return "local helper inside %s (+0x%x)" % (
                    graph.census[owner]["name"], address - owner)
            shape = graph.outside_blocks.get(address)
            if shape is not None:
                return "(gap code, ends in `term (%s)`)" % shape
            return "(never lifted)"
        stats = graph.stats.get(address) or FunctionStats()
        return "%s  (blocks %d, calls %d, indirect %d)" % (
            record["name"], stats.blocks, stats.direct_calls, stats.indirect_calls)

    lines = []
    lines.append("| Hop | Callers |")
    lines.append("|---|---|")
    seen = {entry}
    frontier = [entry]
    for hop in range(1, up + 1):
        nxt = []
        found = []
        for node in frontier:
            for caller in sorted(callers.get(node, ())):
                if caller in seen:
                    continue
                seen.add(caller)
                nxt.append(caller)
                found.append("0x%08x %s" % (caller, describe(caller)))
        lines.append("| %d | %s |" % (hop, "<br>".join(found) if found else "(none)"))
        frontier = nxt
        if not frontier:
            break
    lines.append("")
    lines.append("| Hop | Callees |")
    lines.append("|---|---|")
    seen = {entry}
    frontier = [entry]
    for hop in range(1, down + 1):
        nxt = []
        found = []
        for node in frontier:
            for callee in sorted(callees.get(node, ())):
                if callee in seen:
                    continue
                seen.add(callee)
                nxt.append(callee)
                found.append("0x%08x %s" % (callee, describe(callee)))
        lines.append("| %d | %s |" % (hop, "<br>".join(found) if found else "(none)"))
        frontier = nxt
        if not frontier:
            break
    return lines


def edge_kind_notes(graph):
    """What `branch_cross_fn` and `tailcall` actually found, counted rather than asserted."""
    crosses = []
    tailcalls = 0
    for caller, _cn, _site, target, _tn, kind in graph.edges:
        if kind == "tailcall":
            tailcalls += 1
        elif kind == "branch_cross_fn" and isinstance(target, int):
            record = graph.census.get(caller)
            end = caller + (record["size"] if record else 0)
            owner = graph.owner_of(target)
            if owner is None:
                where = "unowned"
            elif graph.census[owner].get("synthetic"):
                where = "synthetic"
            else:
                where = "census"
            crosses.append((target - end, where, target))
    shapes = Counter(shape for _delta, shape, _t in crosses)
    lifted = sum(1 for _d, shape, _t in crosses if shape != "unowned")
    deltas = sorted(delta for delta, _s, _t in crosses)
    lines = []
    lines.append("### What `branch_cross_fn` and `tailcall` mean in this binary")
    lines.append("")
    lines.append("`tailcall` (a jump landing exactly on another function's entry) is **%d**: a"
                 % tailcalls)
    lines.append("direct `b` to a function the census knows, which used to be 0 because such a")
    lines.append("target was an unowned block until the attribution promoted it. Of the %d"
                 % len(crosses))
    lines.append("`branch_cross_fn` targets, the owner of each target is:")
    lines.append("")
    lines.append("| the target is | Count |")
    lines.append("|---|---|")
    for shape, count in sorted(shapes.items(), key=lambda item: (-item[1], item[0])):
        lines.append("| %s | %d |" % (shape, count))
    lines.append("")
    if deltas:
        lines.append("Distance from the caller's `entry+size`: median %+d bytes, 90th percentile"
                     % deltas[len(deltas) // 2])
        lines.append("%+d, minimum %+d (a shared epilogue *before* the caller), maximum %+d."
                     % (deltas[int(len(deltas) * 0.9)], deltas[0], deltas[-1]))
        lines.append("A negative distance is a jump back to a preceding function's epilogue.")
        lines.append("")
    lines.append("%d of %d cross-function targets are lifted blocks, i.e. real code the census"
                 % (lifted, len(crosses)))
    lines.append("has no function for; %d were never walked." % (len(crosses) - lifted))
    lines.append("")
    unknown = graph.unknown_call_targets
    lines.append("Call targets that are not inside any census function (calls into the same gap")
    lines.append("code, so very likely functions the census misses): %d edges to %d distinct"
                 % (sum(unknown.values()), len(unknown)))
    lines.append("addresses.")
    helpers = graph.local_helper_calls
    lines.append("")
    lines.append("Calls that land inside a census function but not on its entry (local helpers Ghidra")
    lines.append("folded into the enclosing function): %d edges to %d distinct addresses. They are"
                 % (sum(helpers.values()), len(helpers)))
    lines.append("ordinary `call` edges; their `target_name` is empty because they are not")
    lines.append("entries.")
    return lines


def write_summary(path, graph, edges, depths, yields, categories, edge_count, hashes,
                  dynamic=None, attribution_counts=None):
    attribution_counts = attribution_counts or {}
    kinds = Counter()
    for row in edges:
        kinds[row[5]] += 1
    by_depth = defaultdict(lambda: [0, 0])
    by_category = defaultdict(lambda: [0, 0])
    for entry in graph.census:
        stats = graph.stats.get(entry) or FunctionStats()
        bucket = depth_bucket(depths.get(entry, 0))
        by_depth[bucket][0] += 1
        by_depth[bucket][1] += stats.blocks
        name = categories.get(entry, "Unknown")
        by_category[name][0] += 1
        by_category[name][1] += stats.blocks

    attributed = graph.blocks_total - graph.blocks_outside
    lines = []
    lines.append("# Static call graph: summary")
    lines.append("")
    lines.append("Generated by `tools/build_callgraph.py` from `build/ir-eboot.txt`,")
    lines.append("`data/census.csv`, `data/imports-eboot.csv` and the eboot's")
    lines.append("string table. Regenerate rather than edit.")
    lines.append("")
    lines.append("## Totals")
    lines.append("")
    lines.append("| Measure | Value |")
    lines.append("|---|---|")
    lines.append("| Functions (census rows) | %d |" % len(graph.census))
    lines.append("| of which import stubs | %d |"
                 % sum(1 for r in graph.census.values() if r["thunk"]))
    lines.append("| Basic blocks walked | %d |" % graph.blocks_total)
    lines.append("| Blocks attributed to a function | %d (%.2f%%) |"
                 % (attributed, 100.0 * attributed / max(1, graph.blocks_total)))
    lines.append("| ... of which outside Ghidra's ranges (absorbed or synthetic) | %d (%.2f%%) |"
                 % (graph.blocks_absorbed,
                    100.0 * graph.blocks_absorbed / max(1, graph.blocks_total)))
    lines.append("| ... of which owned by a synthetic function | %d |" % graph.synthetic_blocks)
    lines.append("| Blocks no phase could place | %d (%.2f%%) |"
                 % (graph.blocks_outside,
                    100.0 * graph.blocks_outside / max(1, graph.blocks_total)))
    lines.append("| Functions promoted to `SYN_*` | %d |" % attribution_counts.get("synthetic_functions", 0))
    lines.append("| Blocks whose header name disagreed with the owner | %d |"
                 % graph.blocks_header_disagrees)
    lines.append("| Edges | %d |" % edge_count)
    counts = {}
    for value in hashes.values():
        counts[value] = counts.get(value, 0) + 1
    lines.append("| Distinct `fn_hash` values | %d (largest group: %d functions) |"
                 % (len(counts), max(counts.values()) if counts else 0))
    lines.append("")
    lines.append("## Edges by kind")
    lines.append("")
    lines.append("| edge_kind | Count |")
    lines.append("|---|---|")
    for kind in EDGE_KINDS:
        lines.append("| `%s` | %d |" % (kind, kinds.get(kind, 0)))
    lines.append("")
    lines.append("Indirect *branches* (`term (fast)` with no PushRSB: a computed jump, not a")
    lines.append("call) are counted per function and are not edges: %d in total."
                 % sum(s.indirect_branches for s in graph.stats.values()))
    lines.append("Conditional-block (`cond`) failure targets that leave their function are edges")
    lines.append("too: %d." % sum(s.cond_edges for s in graph.stats.values()))
    lines.append("")
    lines.append("`dynamic_count` on a row is how many times a run was seen taking that edge")
    lines.append("(`W2048_TRACE_CALLGRAPH` + `--dynamic`); the column is empty for a row no run")
    lines.append("reached.")
    lines.append("")
    if dynamic is not None:
        lines.append("## Edges seen at run time")
        lines.append("")
        lines.append("`--dynamic %s`: %d observed transitions, folded in as follows."
                     % (dynamic["path"], dynamic["observed"]))
        lines.append("")
        lines.append("| result | edges |")
        lines.append("|---|---|")
        for key, label in (("matched", "already a static row, now counted"),
                           ("resolved_indirect", "static `indirect_call` given its real target"),
                           ("added_call", "new `dynamic_call` row"),
                           ("added_branch", "new `dynamic_branch` row"),
                           ("unmatched_call", "call with no static match (not added)"),
                           ("unmatched_tail_or_branch",
                            "branch with only static rows elsewhere at its site"),
                           ("indirect_unresolved",
                            "`indirect_call` rows no run resolved")):
            lines.append("| %s | %d |" % (label, dynamic.get(key, 0)))
        lines.append("")
        lines.append("A `dynamic_call` row whose caller is `outside` is a call made by a block")
        lines.append("the census does not claim: the static graph emits no edges for those")
        lines.append("blocks at all, which is why they appear only when a run was sampled.")
        lines.append("")
    lines.extend(edge_kind_notes(graph))
    lines.append("")
    lines.append("## Functions by leaf_depth")
    lines.append("")
    lines.append("`0` makes no guest calls, `1` only calls depth-0 functions, `-1` is in a call")
    lines.append("cycle or makes an indirect call.")
    lines.append("")
    lines.append("| leaf_depth | Functions | Blocks |")
    lines.append("|---|---|---|")
    for bucket in ("0", "1", "2", "3+", "-1"):
        functions, blocks = by_depth.get(bucket, [0, 0])
        lines.append("| %s | %d | %d |" % (bucket, functions, blocks))
    lines.append("")
    in_cycle = set(e for e in graph.census if e in graph.cyclic)
    indirect = set(e for e in graph.census
                   if (graph.stats.get(e) or FunctionStats()).indirect_calls)
    total_minus_one = by_depth.get("-1", [0, 0])[0]
    lines.append("Why `-1`: %d functions are in a call cycle, %d make an indirect call (%d do"
                 % (len(in_cycle), len(indirect),
                    len(in_cycle & indirect)))
    lines.append("both), and the remaining %d inherit `-1` from a callee in a cycle - a depth"
                 % (total_minus_one - len(in_cycle | indirect)))
    lines.append("through a loop is not a depth.")
    lines.append("")
    lines.append("## Where the blocks outside Ghidra's ranges went")
    lines.append("")
    lines.append("The census closes a function at its last branch, so %d walked blocks sit outside"
                 % (graph.blocks_absorbed + graph.blocks_outside))
    lines.append("every `[entry, entry+size)` - shared epilogues, `tbb`/`tbh` case clusters, and")
    lines.append("whole functions Ghidra never created (`.init_array` constructors, callbacks).")
    lines.append("Two phases place them (`Attribution` in the script):")
    lines.append("")
    lines.append("| where it went | blocks |")
    lines.append("|---|---|")
    lines.append("| absorbed into the function that branches to it | %d |"
                 % (graph.blocks_absorbed - graph.synthetic_blocks))
    lines.append("| shared epilogue also listed under a second function | %d |"
                 % attribution_counts.get("shared_epilogue_blocks", 0))
    lines.append("| owned by a promoted `SYN_*` function | %d |" % graph.synthetic_blocks)
    lines.append("| left unowned | %d |" % graph.blocks_outside)
    lines.append("")
    lines.append("%d `SYN_*` functions were promoted from %d blocks; the `block_owners.csv`"
                 % (attribution_counts.get("synthetic_functions", 0), graph.synthetic_blocks))
    lines.append("beside this file is the exact block-to-function map they came from.")
    lines.append("")
    lines.append("## Functions by category")
    lines.append("")
    lines.append("| category | Functions | Blocks |")
    lines.append("|---|---|---|")
    for name in sorted(by_category, key=lambda k: (-by_category[k][0], k)):
        functions, blocks = by_category[name]
        lines.append("| %s | %d | %d |" % (name, functions, blocks))
    lines.append("")
    lines.append("`WWS_SDK` is a referenced string path, or inherited from callers that are all")
    lines.append("`WWS_SDK` (%d functions by inheritance). `Game_W2048` is a referenced string"
                 % graph.propagated_wws)
    lines.append("naming game data. `StdLib_Leaf` makes no guest calls at all. `Import_Stub` is")
    lines.append("the ARM thunk in the import table.")
    lines.append("")
    lines.append("## String-reference detector")
    lines.append("")
    lines.append("| Detector | Addresses reconstructed in the string window |")
    lines.append("|---|---|")
    for name in sorted(graph.string_refs):
        lines.append("| `%s` | %d |" % (name, graph.string_refs[name]))
    lines.append("")
    lines.append("Reconstructed addresses: %d landed exactly on a string, %d inside one, %d on"
                 % (graph.string_hits.get("exact", 0), graph.string_hits.get("inside", 0),
                    graph.string_hits.get("other", 0)))
    lines.append("non-string data in the same window (literal pools, vtables, jump tables).")
    lines.append("")
    lines.append("## can_yield")
    lines.append("")
    lines.append("Functions that can transitively reach a blocking import (`Wait`, `Delay`,")
    lines.append("`ReadBufferPositive`, `DisplayQueueAddEntry`, `Dialog`, `Sync`, ...) or make")
    lines.append("an indirect call: **%d**." % len(yields))
    lines.append("")
    for address, label in ((0x81022496, "the ANOM-026 mesh writer"),
                           (0x812F2D10, "the 01.04 counterpart of 01.00's per-vertex memcpy"
                                       " wrapper 0x812e9185")):
        entry = graph.function_at(address)
        lines.append("## Neighbourhood of 0x%08x (%s)" % (address, label))
        lines.append("")
        if entry is None:
            lines.append("Not inside any census function.")
            lines.append("")
            continue
        record = graph.census[entry]
        stats = graph.stats.get(entry) or FunctionStats()
        lines.append("0x%08x is inside `%s` (0x%08x, %s, %d bytes): %d blocks, %d direct calls,"
                     % (address, record["name"], entry, record["mode"], record["size"],
                        stats.blocks, stats.direct_calls))
        lines.append("%d import calls, %d tail calls, %d indirect calls, %d cross-function"
                     % (stats.import_calls, stats.tail_calls, stats.indirect_calls,
                        stats.cross_branches))
        lines.append("branches. leaf_depth %s, can_yield %s, category %s."
                     % (depths.get(entry, 0), "yes" if entry in yields else "no",
                        categories.get(entry, "Unknown")))
        lines.append("")
        lines.extend(neighbourhood(graph, edges, entry))
        lines.append("")
    with open(path, "w") as handle:
        handle.write("\n".join(lines))
        handle.write("\n")


# ------------------------------------------------------------------------------- main


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--ir", default=os.path.join(REPO, "build/ir-eboot.txt"))
    parser.add_argument("--census", default=os.path.join(REPO, "data/census.csv"))
    parser.add_argument("--imports", default=os.path.join(REPO, "data/imports-eboot.csv"))
    parser.add_argument("--elf", default=os.path.join(REPO, "build/game/eboot.elf"))
    parser.add_argument("--out-dir", default=os.path.join(REPO, "data/callgraph"))
    parser.add_argument("--dynamic", "--dynamic-edges", dest="dynamic",
                        nargs="?", const=DEFAULT_DYNAMIC, default=None,
                        metavar="CSV",
                        help="merge the edges a run was seen taking (W2048_TRACE_CALLGRAPH "
                             "output); with no value, %s if it exists"
                             % os.path.relpath(DEFAULT_DYNAMIC, REPO))
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)

    for path in (args.ir, args.census, args.imports, args.elf):
        if not os.path.exists(path):
            raise SystemExit("missing input: %s" % path)
    os.makedirs(args.out_dir, exist_ok=True)

    log(args, "callgraph: reading the census")
    census = load_census(args.census)
    log(args, "callgraph: %d functions" % len(census))
    imports = load_imports(args.imports)
    log(args, "callgraph: %d import stubs" % len(imports))
    strings = load_strings(args.elf)
    log(args, "callgraph: %d strings" % len(strings))

    dynamic_rows = []
    if args.dynamic is not None:
        if not os.path.exists(args.dynamic):
            raise SystemExit("missing dynamic trace: %s" % args.dynamic)
        dynamic_rows = load_dynamic_edges(args.dynamic)

    reader = CallGraph({}, imports, StringIndex(strings))
    log(args, "callgraph: reading %s" % args.ir)
    blocks = reader.read_blocks(args.ir)
    log(args, "callgraph: %d blocks" % len(blocks))

    log(args, "callgraph: attributing blocks the census does not cover")
    attribution = Attribution(blocks, census, imports, dynamic_rows).run()
    augmented = dict(census)
    augmented.update(attribution.synthetics)
    log(args, "callgraph: %d absorbed, %d synthetic functions from %d blocks, %d unowned"
        % (attribution.counts["absorbed_blocks"] - attribution.counts["synthetic_blocks"],
           attribution.counts["synthetic_functions"], attribution.counts["synthetic_blocks"],
           attribution.counts["unowned_blocks"]))

    graph = CallGraph(augmented, imports, StringIndex(strings))
    graph.blocks = blocks
    graph.owners = attribution.owners
    graph.finish_blocks()
    log(args, "callgraph: %d blocks (%d unowned), %d edges"
        % (graph.blocks_total, graph.blocks_outside, len(graph.edges)))

    log(args, "callgraph: resolving leaf depths and blocking reachability")
    depths = graph.leaf_depths()
    yields = graph.can_yield()
    categories, hints = graph.categories(depths)

    hashes = graph.function_hashes()
    log(args, "callgraph: %d fn_hash values (%d distinct)"
        % (len(hashes), len(set(hashes.values()))))

    edges_path = os.path.join(args.out_dir, "edges.csv")
    functions_path = os.path.join(args.out_dir, "functions.csv")
    summary_path = os.path.join(args.out_dir, "summary.md")
    owners_path = os.path.join(args.out_dir, "block_owners.csv")
    owner_count = write_block_owners(owners_path, blocks, attribution.owners, attribution.extra,
                                     augmented)
    edges = [[caller, caller_name, site, target, target_name, kind, None]
             for caller, caller_name, site, target, target_name, kind in graph.edges]
    dynamic = None
    executed = None
    dynamic_path = args.dynamic
    if dynamic_path is not None:
        if not os.path.exists(dynamic_path):
            raise SystemExit("missing dynamic trace: %s" % dynamic_path)
        log(args, "callgraph: merging observed edges from %s" % dynamic_path)
        stats, executed = merge_dynamic(graph, edges, load_dynamic_edges(dynamic_path))
        dynamic = dict(stats)
        dynamic["path"] = dynamic_path
        log(args, "callgraph: %d observed edges: %d matched, %d resolved indirect, %d added"
            % (stats["observed"], stats["matched"], stats["resolved_indirect"],
               stats["added_call"] + stats["added_branch"]))
    edge_count = write_edges(edges_path, edges)
    function_count = write_functions(functions_path, graph, depths, yields, categories, hints,
                                     hashes, executed)
    write_summary(summary_path, graph, edges, depths, yields, categories, edge_count, hashes,
                  dynamic, dict(attribution.counts))
    log(args, "callgraph: wrote %s (%d rows), %s (%d rows), %s (%d rows), %s"
        % (edges_path, edge_count, functions_path, function_count, owners_path, owner_count,
           summary_path))
    return 0


if __name__ == "__main__":
    sys.exit(main())
