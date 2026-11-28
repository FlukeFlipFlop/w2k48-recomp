# Contributing

Thanks for looking. Bug reports, build reports on other distributions, fixes and notes are all
welcome.

## Licence

The project is GPL-3.0-or-later. By submitting a contribution you license it under the same
terms (inbound = outbound). New source files start with
`SPDX-License-Identifier: GPL-3.0-or-later`. Do not copy code in from a project whose licence is
not compatible with GPLv3; say where anything ported comes from. No DCO sign-off is
required.

## The content rule (important)

This repository must never contain material that is derived from the game or from the SDK. Never
commit:

- decompiled game code, Ghidra output or pseudocode (`iVar1`, `param_1`, `undefined4`, ...);
- the generated C or any transcription of it into hand-written code (for example overlays that
  mirror a generated function line by line stay in your private tree);
- game assets, extracted files, shaders extracted from the game, screenshots of the game's
  data files;
- SDK text (headers, documentation, samples) that is not in the public vita-headers;
- keys, tickets, dumps, account data.

Addresses, hashes, function names that you found yourself, and prose descriptions of behaviour
are fine. If a fix needs game-specific knowledge, describe it in words and write original code.
A leak guard enforces this (pattern checks for decompiler output, `/home/` paths, private IPs,
key-like strings). It lives in an optional private companion directory of the maintainers, not in
this repository. Install the pre-commit hook once per clone with
`git config core.hooksPath tools/hooks`: `tools/hooks/pre-commit` runs the guard on the staged
changes when it finds the private directory (`$W2K48_PRIVATE_DIR`, `git config w2k48.privateDir`, or
`../w2k48-private`), and otherwise prints a warning and lets the commit through. If you do not have
the private directory, the maintainers run the guard before merging; they may ask you to rewrite a
patch that fails it.

Material derived from the game or the SDK that you need for local work belongs in your own private
tree, outside this repository.

## Working on Vita3K changes

`third_party/Vita3K` is upstream, pinned. Changes to it are carried as patches in
`src/renderer/patches/` and applied in the order of `series`. Keep each patch small and
focused, and keep the patch file in step with any tree change. If a change is generally useful,
please send it to Vita3K upstream as well and say so in the patch header; we would rather drop a
local patch than carry it. A rendering defect that Vita3K does not have is a bug in our HLE
(`src/runtime`) or in a local patch, not a reason to add a heuristic to the renderer.

## Before you change things

- Read GUARDRAILS.md (the rules this project learned the hard way) and docs/DOCUMENTATION.md.
- A change to `src/runtime/guest.h` or the emitter must pass the opcode fuzzer and a
  fixed-budget run compared with the previous build.
- A new HLE import needs its arguments, return value and out-parameters checked against the
  SDK headers (`vita-headers`) and Vita3K's implementation; run `tools/hle_abi_audit.py`.
- New debug tracing goes behind a `W2048_TRACE_*` environment variable. User-facing settings are
  command-line flags.

## Tests

```
make test                         # runtime unit tests
JOBS=2 bash tests/opcode-fuzz/build.sh   # builds the opcode fuzzer (first time ~3-4 min)
build/opcode-fuzz/fuzz --iterations 16    # runs it (~20 s)
python3 tools/nav.py list       # live-run test recipes (need your game and a GPU)
```

The fuzzer compares the runtime's opcode helpers (`src/runtime/guest.h`) with dynarmic's x64 JIT. It
needs no game data and no GPU, only the `third_party/Vita3K` submodule with its nested submodules
(dynarmic) and a C++ toolchain, so it is the part of the tests that can run in CI. It passes when the
exit code is 0, the "mismatches" section prints `none` and the summary says
`mismatching opcodes: 0`; exit code 1 means mismatches were reported. `--opcode NAME` runs one rule,
`--seed 0xBEEF` a different random sweep. Details: `tests/opcode-fuzz/README.md`.

Tests that need the game cannot run in CI; say in the pull request what you ran and what you saw.

## Commits and pull requests

- One logical change per commit; imperative, specific subject (`Fix sceNetRecv partial read`),
  a short body saying why and how it was checked.
- No generated files, build output, game data or logs.
- Keep documentation in step: update the subject note that owns the fact you changed, in plain
  ASCII (`-` not em-dash, `->` not arrows).
- Pull requests: say what you tested, on which distribution and GPU, and whether `make test` and
  the content check pass.

## Reporting bugs

Open an issue with: the commit or tag, distribution, GPU and driver, how you built (Flatpak or
native), the command line, and the last 50 lines of the log. Do not attach game files. For
security problems see SECURITY.md.
