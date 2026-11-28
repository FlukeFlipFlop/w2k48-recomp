# Notes index

One file per subject: how a part of the project works, with the evidence. Each line says what the note answers. Layers named
in the notes: the game (the 01.04 eboot), the SDK, Vita3K, our runtime. `tools/check_notes_index.py` fails when a note is
missing from this list or this list names a file that does not exist.

Two placeholders appear in the notes. `<scratch>/...` is the maintainers' local, git-ignored scratch directory (derived data,
logs, comparison dumps); `<private>/...` is material kept outside this repository (maintainer-only harnesses and the private
companion). Neither is published, so a path under them is a record of where a result came from, not something to open.

## The pipeline and the recompiler

| Note | What it covers |
|---|---|
| [recompiler-frontend.md](recompiler-frontend.md) | Whether dynarmic's A32 frontend decodes every instruction the game executes (it does), and how the walker proves it |
| [recompiler-runtime.md](recompiler-runtime.md) | IR to C and what it takes to run it: the emitter, the block and function dispatchers, threads, memory, the HLE layer, the log of what was fixed |
| [walk-convergence.md](walk-convergence.md) | The spin detector, the survey rounds that lift missing blocks, and the point where the walk converged |
| [codegen-quality.md](codegen-quality.md) | Why the generated function batch is large and the staged plan to make it native-shaped (flags, vectors, register promotion) |
| [performance.md](performance.md) | -O0 against -O2 throughput, build profiles, where the frame time goes, what was tried and rejected |
| [deterministic-mode.md](deterministic-mode.md) | Guest time and the vblank counter derived from retired instructions, so two runs of one build match |
| [frame-pacing.md](frame-pacing.md) | The engine's time base and frame loop, 60/120 Hz pacing, the host CPU-frequency tail |
| [a12-timing.md](a12-timing.md) | The 120 Hz timing experiment in Vita3K: the frame loop follows the display; what could not be measured |

## Correctness of the translation

| Note | What it covers |
|---|---|
| [opcode-fuzzing.md](opcode-fuzzing.md) | The per-opcode differential fuzzer against dynarmic's JIT (`tests/opcode-fuzz`) and its coverage |
| [opcode-fixes.md](opcode-fixes.md) | The semantics bugs the fuzzer found (36 rows to 0) and what each fix changed |
| [block-differential.md](block-differential.md) | The block-level differential against the JIT and the "hang" that was a slow byte scan, not a divergence |
| [hle-abi.md](hle-abi.md) | The HLE calling convention: argument registers, hard-float, out-parameters, the ABI audit, import-specific contracts |
| [import-inventory.md](import-inventory.md) | The import table of the eboot, the three NID databases it is resolved against, and the HLE work list |

## Renderer, shaders, textures, video, audio

| Note | What it covers |
|---|---|
| [renderer-port.md](renderer-port.md) | The port of Vita3K's GXM renderer: layout, build, capture/replay/live paths, instruments, graphics options, the shader manifest |
| [gxm-3d-pipeline.md](gxm-3d-pipeline.md) | What the runtime's GXM layer must carry for 3D scenes (vertex streams, uniforms, visibility), audited against Vita3K |
| [r1-textures.md](r1-textures.md) | Decoding all 9,913 game textures through the ported Vita3K code and comparing with the SDK |
| [pvrtc-discrepancy.md](pvrtc-discrepancy.md) | Root cause of a reported PVRTC mismatch: a defect in the reference harness, not in the port |
| [ubc.md](ubc.md) | Verification of the 1,370 UBC1/2/3 block-compressed textures against a from-specification decoder |
| [bc23-backport.md](bc23-backport.md) | The BC2/BC3 colour-form defect and its upstream-style patch for Vita3K |
| [r2-shaders.md](r2-shaders.md) | The shader translator and the ahead-of-time translation of all 10,678 GXP programs, plus the pipeline cache |
| [shader-translation-spike.md](shader-translation-spike.md) | The first proof that GXP programs can be carved from game data and translated ahead of time |
| [video.md](video.md) | The intro movie: the game's own player, the SceMp4 demuxer, the audio decoder and what remains |
| [audio.md](audio.md) | The sceAudioOut contract, the NGS engine in the runtime, and the host device backends |

## The game and its files

| Note | What it covers |
|---|---|
| [game-metadata.md](game-metadata.md) | Identification of the dumps (PCSA00015, APP_VER 01.04 against 01.00) and the data containers |
| [eboot-elf.md](eboot-elf.md) | Turning the eboot SELF into an ELF and checking it |
| [self-decryption.md](self-decryption.md) | Why the dumped eboot cannot be used as is, how the plain ELF is obtained, and what the setup tool does |
| [psarc-format.md](psarc-format.md) | The `data.psarc` container format and its extraction |
| [asset-inventory.md](asset-inventory.md) | File types and sizes in the game data and the shader census |
| [relocations.md](relocations.md) | The relocation question: the 0x531320 segment is PT_SCE_VERSION and relocations are already applied |
| [gameplay.md](gameplay.md) | Player-facing behaviour of the game (controls, modes, effects): check before reading a report as a bug |

## Multiplayer

| Note | What it covers |
|---|---|
| [multiplayer-adhoc.md](multiplayer-adhoc.md) | The game's ad-hoc netcode contract, and the runs of two recomp instances racing over ad-hoc |
| [multiplayer-online.md](multiplayer-online.md) | Online multiplayer with two recomp instances on one host against a local server |

## Tools and analysis

| Note | What it covers |
|---|---|
| [navigation_harness.md](navigation_harness.md) | The composable navigation and testing harness (`tools/nav.py`): protocol, segments, recipes |
| [vita3k-automation.md](vita3k-automation.md) | Running Vita3K programmatically, capturing logs and comparing outputs |
| [ghidra-analysis.md](ghidra-analysis.md) | Headless Ghidra analysis of the binaries and the function census |
| [ghidra-types.md](ghidra-types.md) | Loading SDK and C runtime types and import prototypes so the decompiler output is readable |
| [vitaloaderredux.md](vitaloaderredux.md) | The second Ghidra setup (VitaLoader Redux) and how it compares |
