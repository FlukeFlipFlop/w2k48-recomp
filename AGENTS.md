# AGENTS.md

Instructions for coding agents (and a quick orientation for people) working in this repository.

## What this is

A static recompilation of WipEout 2048 (PS Vita, PCSA00015, 01.04) to native x86-64 Linux. What it is,
how the pipeline works and where the code lives: [README.md](README.md) (start with its "Layout")
and [docs/DOCUMENTATION.md](docs/DOCUMENTATION.md). Vita3K is the behavioural reference; there is no real Vita.

**Read [GUARDRAILS.md](GUARDRAILS.md) before changing anything.** It holds the content rule (no
decompiler output, no generated code, no SDK text, no game data in this repo) and the rules learned
the hard way. [CONTRIBUTING.md](CONTRIBUTING.md) says how to submit a change.

An optional private companion directory, `PRIVATE_DIR`, may sit next to the checkout. It holds extra
overlays and the leak guard used by `tools/hooks/pre-commit`; the hook warns and continues when it is
absent. Nothing in the public tree depends on it.

## Where things are

User-facing documents (KNOWN_ISSUES, BUILDING, SECURITY, THIRD_PARTY_NOTICES) and the code layout are
in [README.md](README.md). For contributors:

| Question | File |
|---|---|
| Why is it built this way, and what would reopen that? | [docs/DECISIONS.md](docs/DECISIONS.md) |
| Facts about one subject | `docs/notes/<subject>.md` |
| Hand-written overlays that replace generated functions | `src/overlays/` |
| Opcode fuzzer | `tests/opcode-fuzz/` |
| Scripts (setup, navigation harness, audits) | `tools/`, indexed in `tools/README.md` |

Read by task:

| Working on | Read first |
|---|---|
| Renderer, GXM, pixels | `docs/notes/renderer-port.md`, `docs/notes/gxm-3d-pipeline.md`, `docs/notes/hle-abi.md` |
| Adding or changing an HLE import | `docs/notes/hle-abi.md`, `docs/notes/import-inventory.md` |
| Emitter, `guest.h`, opcode semantics | `docs/notes/recompiler-runtime.md`, `docs/notes/opcode-fuzzing.md`, `docs/notes/opcode-fixes.md` |
| Block discovery, missing blocks | `docs/notes/recompiler-frontend.md`, `docs/notes/walk-convergence.md` |
| Timing, pacing, the guest clock | `docs/notes/frame-pacing.md`, `docs/notes/deterministic-mode.md` |

## Build and run

Run every command from the repository root. The build writes to `build/`, reads the user's game from
`build/game/` (produced by `make setup`) and keeps caches in `cache/`. Details and the Flatpak route:
[BUILDING.md](BUILDING.md). A full rebuild takes about 17 minutes at `-j4` (peak memory about
10 GB); run at most one at a time. A runtime-only change is a relink; a change to `guest.h` also
rebuilds the lifted-block units.

| Command | What it does |
|---|---|
| `make -j4` | externals, renderer port, walk, emit, compile, link the live binary (incremental) |
| `make headless` | the plain deterministic build, `build/w2048-recomp` |
| `make run` | run the translated game until the block budget or a named stop reason |
| `make round ROUNDS=n` | run in survey mode and lift the blocks the run was missing |
| `make test` | the runtime's own tests |
| `bash tests/opcode-fuzz/build.sh` | build the opcode fuzzer (see its header to run it) |
| `./build/w2048-recomp-live` | render live; no environment needed (window, 60 Hz pacing, no block budget) |
| `W2048_FN_DISPATCH=1` with a run | the function-level batch instead of the block dispatcher (faster) |

Live-binary options are command-line flags (`./build/w2048-recomp-live --help`; user-facing ones in
[BUILDING.md](BUILDING.md)); environment variables are for debug and harness use only.

### Testing the game live

Use the navigation harness, not hand-timed keys or a bare run:

```
python3 tools/nav.py list                                    # recipes and segments
python3 tools/nav.py run recipe_attract_loop --attract-timeout 5 --rand-seed 43 [--windowed] [--dump-dir DIR]
```

It launches the live binary, skips the intro movie by pulsing Cross, injects input at state gates and
dumps screenshots. `--attract-timeout 5` shortens the frontend's attract wait; `--rand-seed 43` pins the
game's boot clock seeding so the attract pick (track, ship) is repeatable. Details:
`docs/notes/navigation_harness.md`, `tools/README.md`.

## Working rules in short

- A change to `src/runtime/guest.h` or `emit_c.py` runs the opcode fuzzer and a fixed-budget run
  compared with the previous build (runs are deterministic by default).
- Hand-written overlays interpose at link time (`OV_HOOK`); check they are linked and executed before
  trusting a timing or a diff (GUARDRAILS).
- Do not rename `FUN_<addr>` / `guest_fn_<addr>` symbols; tooling needs the exact address symbol.
- Never commit game data, generated C, decompiler output, keys or SDK text. Run
  `<private>/scripts/check_publishable.sh` from the private companion if you have it; otherwise review your diff for those.
- New debug tracing goes behind a `W2048_TRACE_*` variable and is listed in the note that owns it;
  user-facing settings are command-line flags.
- Changes to Vita3K go in `src/renderer/patches/` and keep `series` in order.
- Runs: use `timeout -k`, capture both stdout and stderr, and bound traces to a narrow window.

## Session protocol

Start:
1. Read [docs/KNOWN_ISSUES.md](docs/KNOWN_ISSUES.md) and the note for the subject you are about to touch.
2. State what check will tell you the work is done (the stop condition) before starting.
3. For a question nobody has worked on, search for prior art first (GUARDRAILS, "Look for prior art first").

During: record anything unexplained in the owning note; a measurement lives in one place and other files
link to it. Record a refuted hypothesis in the note, not in docs/KNOWN_ISSUES.md.

End: update every note whose facts changed, docs/KNOWN_ISSUES.md if a user-visible problem appeared or was
fixed, and add a GUARDRAILS rule when a lesson applies beyond the problem that taught it. Say whether
the next step is to continue, step up a layer, or stop, and why.
