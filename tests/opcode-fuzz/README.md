# opcode-fuzz - differential fuzzing of `guest.h` against dynarmic's x64 JIT

Per-opcode check that every IR opcode `emit_c.py` emits is computed by the runtime helper in
`src/runtime/guest.h` the way dynarmic's JIT computes it. See
`docs/notes/opcode-fuzzing.md` for the design, the coverage table, the 36 opcodes that currently
disagree, and the fuzzer's own limits.

## Run it

```sh
# from the repository root, first time only (~3-4 min: builds dynarmic's A32 frontend and
# its x64 backend, 120 translation units). -j2 on purpose - this box is shared.
JOBS=2 tests/opcode-fuzz/build.sh

# full sweep. Exit code 1 if anything mismatched.
build/opcode-fuzz/fuzz --iterations 16

# one rule, more random cases
build/opcode-fuzz/fuzz --opcode RotateRight32 --iterations 64

# a different random sweep
build/opcode-fuzz/fuzz --seed 0xBEEF
```

Output is: the mismatch lines (`opcode: what: args=[...] jit=<dynarmic> c=<guest.h>`), then a
per-row coverage table, then a summary. `--opcode NAME` runs a single rule, so the composed
flag recipes (which need a full pass) are skipped.

## Files

| File | What it is |
|---|---|
| `build.sh` | build script, self-contained: does not use the main Makefile and does not share its objects. Derives dynarmic's source list from `src/dynarmic/CMakeLists.txt`, keeps `backend/x64/`, drops the A64 frontend and the Arm64/RISC-V backends. |
| `fuzz.cpp` | the harness: builds one-instruction IR blocks, JITs them, runs the C half, compares. |
| `gen_rules.py` | reads the emitter's own tables (`src/recompiler/emit_c.py`) and writes `generated_rules.h`, so the C half cannot drift from what the compiler emits. |
| `generated_rules.h` | generated on every build; not checked in. |
| `disassemble-stub.cpp` | replaces `common/x64_disassemble.cpp` so the build does not need Zydis (the harness never disassembles). |

## Changing the build flags

Delete `build/opcode-fuzz/*.objects` after editing `build.sh`: the object cache is keyed
on the source path only.
