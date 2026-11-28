# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# The recompiler's build graph:
#
#   harness           dynarmic's frontend linked into the A13 walker/dumper
#   build/ir-eboot.txt the IR of every reachable block   (the walker, driven by the census
#                                                       and the roots earlier runs asked for)
#   generated/*       the IR as C, one function per block (the emitter)
#   w2048-recomp      that C compiled, linked with the runtime
#
# Targets:
#
#   make -j4            build the translation (relinking only what changed)
#   make run            build it, then run it once
#   make round          build it and run it in survey mode, recording the blocks the run
#                       needed and did not find; repeat with ROUNDS=n to converge
#   make JOBS=1 ...     the value is only a hint: use -j for parallelism
#   make clean
#   make PROFILE=release  the release profile (see "Build profiles" below); `make` alone is the
#                       reference profile
#
# Build profiles. PROFILE=reference (the default) is the deterministic, instrumented build: every
# bisect switch and per-call counter stays, and it is the debugging oracle. PROFILE=release adds
# -DW2048_RELEASE=1 to the *runtime and overlay* objects only (never the generated C, so the lifted
# blocks and the function batch are shared by both profiles) and removes only things that change no
# guest-visible state, counter or scheduling decision: the overlay-limit bisect, the per-call overlay
# counters, and a few read-once trace switches. Every `#if W2048_RELEASE` site is listed in
# docs/notes/performance.md "Build profiles". The profile is keyed into the binary name
# (w2048-recomp-release, w2048-recomp-live-release), the runtime object directory
# (runtime-<LIVE>-release) and the overlay object directory (overlays-release), so after both
# profiles have been built once, switching is a relink (rule 40: keyed directories, as FN_KEY).
# `make PROFILE=release LIVE=1` needs the same `librenderer_port.a` as the reference live build; the
# renderer takes no compile-time profile (it is told at run time, see gxm_live.c).
#
# Everything is incremental. The walker re-runs only when the census, the roots file or
# the harness changed; the emitter only when the dump changed; and gcc only for the parts
# that changed. Editing the runtime or the driver costs a relink.
#
# The lifted C is ~240 MB, which is why the emitter splits it into CHUNKS translation units
# (--chunks): one unit costs one core and ~0.5 GB of RAM at -O0, and -j over 32 of them
# costs about the same memory in total but finishes several times sooner. Each object
# directory is per chunk count (parts-N), so switching CHUNKS cannot mix vintages.
#
# The harness is built by its own script, which derives its source list from the dynarmic
# revision Vita3K vendors and caches objects per translation unit. Delete
# build/frontend-coverage to force it to rebuild after dynarmic changes underneath.

CHUNKS ?= 32
BLOCKS ?= 3000000
ROUNDS ?= 1
JOBS   ?= 4

RUNTIME  := src/runtime

# Where generated code and objects go. Keep this a *makefile* variable: overriding it from
# the command line (`make OUT=/tmp/x`) makes make refuse the `$(OUT)/parts-N/%.o` pattern
# rule below - it reports "no rule to make target /tmp/x/parts-N/guest_blocks_part000.o" -
# so a second build tree has to come from a second copy of the workspace, not from a knob.
OUT      := build
BUILD    := $(OUT)
GEN      := $(OUT)/generated
# The reference Vita3K tree (dynarmic, FFmpeg headers, the renderer port's sources) and its build tree
# (the externals: SDL3, fmt, spdlog, glslang ...). `?=` so a project checkout can point them at its
# own submodule (the default here); the investigation workspace's reference tree is `Vita3K` with
# its own build in Vita3K/build/linux-ninja-clang.
VITA3K_DIR   ?= third_party/Vita3K
VITA3K_BUILD ?= $(OUT)/vita3k
# The user's game data (`make setup` writes it), and the address-only inputs of the walk (shipped in
# data/; ROOTS is appended to by `make round`, so a round shows up as a git diff).
GAME     ?= build/game
ELF      ?= $(GAME)/eboot.elf
ASSETS   ?= $(GAME)/data
CENSUS   ?= data/census.csv
IMPORTS  ?= data/imports-eboot.csv
DUMP     ?= $(OUT)/ir-eboot.txt
ROOTS    ?= data/missing-blocks.txt
# The live renderer's root: shaders-builtin (copied from the submodule), the shader and pipeline caches.
CACHE    ?= cache
HARNESS  := $(OUT)/frontend-coverage
# Build profile: reference (default, instrumented) or release (W2048_RELEASE). Only the runtime and
# the overlays see the define, so each profile has its own runtime/overlay object directory and its
# own binary name; the generated C and the ATRAC9 objects are shared.
PROFILE ?= reference
ifeq ($(PROFILE),release)
PROFILE_TAG    := -release
PROFILE_CFLAGS := -DW2048_RELEASE=1
else ifeq ($(PROFILE),reference)
PROFILE_TAG    :=
PROFILE_CFLAGS :=
else
$(error PROFILE must be reference or release, got '$(PROFILE)')
endif
# OVERLAY_EXCLUDE="a.c b.c": overlay files (basenames) left out of the link, so the mechanical
# guest_fn_* run instead (A/B experiments). Own binary name and overlay object dir; a relink.
OVERLAY_EXCLUDE ?=
ifneq ($(strip $(OVERLAY_EXCLUDE)),)
OV_TAG := -noov
endif
# PRIVATE_DIR=/path adds overlays from outside the repo (see OVERLAY_OBJ below). Such a build has its own
# binary suffix (-priv, after -noov when both are set) and overlay object directory, so a later plain
# `make` relinks the public binary from the public overlay objects instead of finding the private link
# up to date.
PRIVATE_DIR ?=
ifneq ($(strip $(PRIVATE_DIR)),)
OV_TAG := $(OV_TAG)-priv
endif
# A live run holds its binary open for tens of minutes, and relinking over it breaks that run.
ifeq ($(LIVE),1)
BINARY   := $(OUT)/w2048-recomp-live$(PROFILE_TAG)$(OV_TAG)
else
BINARY   := $(OUT)/w2048-recomp$(PROFILE_TAG)$(OV_TAG)
endif

# The module's own function-pointer table. `module_start` walks the table four bytes at a
# time and `blx`es every non-zero entry, so each word is either a function the module is
# about to call or data in the same segment; the walk takes the ones whose bit 0 says Thumb.
# That is 745 functions, 335 of which the census does not have at all - and which a run's
# "missing block" reports kept landing on, one per round. Found by disassembling
# module_start. The numbers and addresses in this comment are APP_VER 01.00 (table
# [0x81520000, 0x81530318), module_start 0x812E3980..0x812E399E); the 01.04 ranges are the
# `--pointer-table` lines of the $(DUMP) rule below (ANOM-075).

PARTS    := $(addprefix $(GEN)/,$(shell seq -f 'guest_blocks_part%03g.c' 0 $$(( $(CHUNKS) - 1 ))))
GENERATED := $(PARTS) $(GEN)/guest_blocks_table.c $(GEN)/guest_blocks.h \
             $(GEN)/guest_blocks_fns.h $(GEN)/guest_imports.h
# One object directory per chunk count: a stale object from a different split would define
# the same block names and either fail the link or, worse, link silently against blocks
# from a different walk.
PARTS_DIR := $(BUILD)/parts-$(CHUNKS)
OBJECTS  := $(patsubst $(GEN)/%.c,$(PARTS_DIR)/%.o,$(PARTS) $(GEN)/guest_blocks_table.c)

# ATRAC9 (the music's codec) is vendored MIT code, kept unmodified: it is compiled into its own
# objects under the build tree so a third-party file never picks up this project's flags.
ATRAC9_DIR := third_party/libatrac9
ATRAC9_SRC := $(wildcard $(ATRAC9_DIR)/*.c)

# FFmpeg: the movie path (video.c) demuxes MP4 with libavformat and decodes H.264 with libavcodec.
# The build is Vita3K's own vendored one (the renderer port already links its libavutil and
# libswscale), so this adds no dependency and nothing to download.
FFMPEG_DIR := $(VITA3K_DIR)/external/ffmpeg
FFMPEG_BUILD := $(abspath $(VITA3K_BUILD))/external/ffmpeg
FFMPEG_LIBS := $(FFMPEG_BUILD)/lib/libavformat.a $(FFMPEG_BUILD)/lib/libavcodec.a \
               $(FFMPEG_BUILD)/lib/libswresample.a $(FFMPEG_BUILD)/lib/libswscale.a \
               $(FFMPEG_BUILD)/lib/libavutil.a
# -Wl,--no-relax: see the note at RUNTIME_EXTRA_LIBS (LIVE); every link that takes ffmpeg-core needs it.
FFMPEG_LINK := -Wl,--no-relax $(FFMPEG_LIBS) -lz
ATRAC9_OBJ := $(patsubst $(ATRAC9_DIR)/%.c,$(BUILD)/atrac9/%.o,$(ATRAC9_SRC))

# -O0 because the point of a round is to find out what the game does, not to make the
# generated code fast; the emitter's output is already one C statement per IR instruction.
CFLAGS   := -std=gnu11 -O0 -w -I$(RUNTIME) -I$(GEN) -I. -I$(ATRAC9_DIR) -I$(FFMPEG_DIR)/include
# Fast-path memory read watch probe: disabled by default for performance; compile with WATCH_READ=1 to enable.
WATCH_READ ?= 0
ifneq ($(WATCH_READ),0)
CFLAGS += -DW2048_ENABLE_WATCH_READ=1
endif
# ... but that -O0 is about the *generated* C: 32 translation units of one statement per IR
# instruction, where the point of a round is what the game does, not how fast it does it. The
# runtime's own nine files are a few seconds each to compile (3 s for all of them at -O2 with -j4)
# and the dispatcher runs once per block, so they *are* optimised. Measured 2026-10-22 on the
# 160M-block loader run: runtime -O0 is 37.07 s, runtime -O2 is 20.89 s, and with part000's -O2 as
# well 18.86 s - a run's time is in the dispatcher, not in the generated code
# (measured on the 160M-block loader run above). Appended after $(CFLAGS) below because gcc takes
# the last -O on the command line.
RUNTIME_CFLAGS := -O2
# Generated code (the lifted-block units and the function batch): no type-based alias analysis. The
# guest-memory helpers use may_alias types, but the compiler must also not assume a guest access
# is disjoint from a differently typed ctx field or a u64 spill once another host thread writes
# guest memory (D71 step 3b, design 5.2). Make cannot see a flag change: a measurement build with
# `GEN_ALIAS_CFLAGS=` (or CFLAGS+=-DW2048_NO_LOOP_EDGE) must delete the part and fn object dirs first.
GEN_ALIAS_CFLAGS ?= -fno-strict-aliasing
# The port's public header is self-contained (C API + forward declarations), so the only include a
# live build needs is the port's own.
CXXFLAGS := -std=c++17 -O1 -w -I$(RUNTIME) -I$(GEN) -Isrc/renderer/include

.DEFAULT_GOAL := all
.PHONY: all headless run round clean clean-game distclean check-setup externals port
# `make` = the recommended build: the user's data is set up, the Vita3K externals and the renderer port
# are built, and the live binary is linked. `make headless` is the plain deterministic build (no
# renderer, no Vulkan). Both go through a sub-make because LIVE selects the binary name at parse time.
all: check-setup
	@$(MAKE) --no-print-directory LIVE=1 $(OUT)/w2048-recomp-live$(PROFILE_TAG)$(OV_TAG)
headless: check-setup
	@$(MAKE) --no-print-directory LIVE=0 $(OUT)/w2048-recomp$(PROFILE_TAG)$(OV_TAG)

check-setup:
	@test -f $(ELF) -a -d $(ASSETS) || { echo "error: $(ELF) or $(ASSETS) is missing: run 'make setup ROMS=<dir with PCSA00015.zip, PCSA00015_patch.zip, PCSA00015_addc.zip>' first (BUILDING.md)" >&2; exit 1; }
# The decrypted ELF must be the APP_VER 01.04 one the shipped census/imports/callgraph were made from. The
# 30 MB hash is taken once and cached in a stamp keyed on path, mtime, size and the pinned hash.
	@want=$$(awk '$$2=="eboot.elf"{print $$1}' data/eboot.sha256); \
	 key="$(ELF) $$(stat -c '%Y %s' $(ELF)) $$want"; \
	 if [ "$$(cat $(OUT)/.elf-verified 2>/dev/null)" != "$$key" ]; then \
	   got=$$(sha256sum $(ELF) | cut -d' ' -f1); \
	   if [ "$$got" != "$$want" ]; then \
	     echo "error: $(ELF) is not the supported eboot (PCSA00015, APP_VER 01.04): sha256 $$got, expected $$want (data/eboot.sha256). Re-run 'make setup ROMS=<dir>' with the 01.04 patch zip." >&2; exit 1; fi; \
	   mkdir -p $(OUT); echo "$$key" > $(OUT)/.elf-verified; \
	 fi

# ------------------------------------------------------------------------ Vita3K externals and the port
# The submodule is prepared (nested submodules, the `port` patches of src/renderer/patches/series), its
# externals are configured with Vita3K's own preset and only the libraries the port links are built, then
# the renderer port is configured into $(OUT)/renderer and built. Nothing of Vita3K itself (GUI, modules,
# the emulator) is compiled. Skipped when VITA3K_DIR is the workspace's reference tree (it has its own build).
PORT_LIB        := $(OUT)/renderer/librenderer_port.a
VITA3K_STAMP    := $(OUT)/.vita3k-prepared
EXTERNALS_STAMP := $(VITA3K_BUILD)/.externals-built
EXTERNAL_TARGETS := SDL3-static fmt spdlog glad xxhash miniz spirv-cross-core spirv-cross-glsl \
                    glslang GenericCodeGen MachineIndependent OSDependent SPIRV
$(VITA3K_STAMP): tools/vita3k_prepare.sh src/renderer/patches/series $(wildcard src/renderer/patches/*.patch)
	@mkdir -p $(OUT)
	tools/vita3k_prepare.sh $(VITA3K_DIR)
	@touch $@
# Vita3K's external/ffmpeg CMake would download its prebuilt libraries when ffmpeg.zip is absent; make never
# lets it. FFMPEG_VERIFY=0 accepts any zip that is already in place (a local one that is not the pinned release).
FFMPEG_VERIFY ?= 1
# The zip is a prerequisite, and Vita3K's CMake extracts it only when external/ffmpeg/lib is absent, so a newer
# zip (fetch_deps.sh --force) removes the old extraction first; the live binary depends on this stamp.
FFMPEG_ZIP := $(VITA3K_BUILD)/external/ffmpeg.zip
$(EXTERNALS_STAMP): $(VITA3K_STAMP) $(wildcard $(FFMPEG_ZIP))
	@if [ -f $(FFMPEG_ZIP) ] && [ -d $(VITA3K_BUILD)/external/ffmpeg/lib ] && \
	    [ $(FFMPEG_ZIP) -nt $(VITA3K_BUILD)/external/ffmpeg/lib ]; then \
	   echo "[externals] ffmpeg.zip is newer than its extraction: re-extracting"; \
	   rm -rf $(VITA3K_BUILD)/external/ffmpeg/lib; fi
ifneq ($(FFMPEG_VERIFY),0)
	tools/fetch_deps.sh --check --build-dir $(VITA3K_BUILD)
else
	@test -f $(VITA3K_BUILD)/external/ffmpeg.zip || { echo "error: $(VITA3K_BUILD)/external/ffmpeg.zip is missing: run tools/fetch_deps.sh" >&2; exit 1; }
endif
	cmake --preset linux-ninja-clang -S $(VITA3K_DIR) -B $(VITA3K_BUILD) -DW2048_EXTERNALS_ONLY=ON
	cmake --build $(VITA3K_BUILD) --config Release --target $(EXTERNAL_TARGETS) -j$(JOBS)
	@touch $@
externals: $(EXTERNALS_STAMP)
port: $(PORT_LIB)
# ninja decides what is stale; FORCE only makes make ask it. An unchanged library keeps its mtime.
$(PORT_LIB): $(EXTERNALS_STAMP) FORCE
	cmake -S src/renderer -B $(dir $(PORT_LIB)) -G Ninja -DVITA3K_DIR=$(abspath $(VITA3K_DIR)) \
	    -DVITA3K_BUILD_DIR=$(abspath $(VITA3K_BUILD))
	cmake --build $(dir $(PORT_LIB)) --target renderer_port -j$(JOBS)
$(CACHE)/shaders-builtin: $(VITA3K_STAMP)
	@mkdir -p $(CACHE)
	rm -rf $@ && cp -r $(VITA3K_DIR)/vita3k/shaders-builtin $@
FORCE:

# Per-part optimisation. The parts are -O0 so a round stays quick, but a run's blocks are not spread
# evenly across them: measured with W2048_TRACE_HOT, three functions in part000 were 47.7 % of a
# 160M-block run, so that one part earns -O2 while the
# other 31 keep the fast compile. The flags come *after* $(CFLAGS) in the pattern rule's recipe
# because gcc takes the last -O on the command line.
#   -ffp-contract=off is belt and braces: the guest's floating-point operations go through the
#   ir_f32_*/ir_f64_* helpers, one rounding per call, so -O2 cannot fuse them - and this keeps that
#   true if the generated code ever writes an operation out directly.
# The rules sit after `all:` on purpose: an explicit target above it would become the default goal.
PART000_CFLAGS := -O2 -ffp-contract=off $(GEN_ALIAS_CFLAGS)
$(PARTS_DIR)/guest_blocks_part000.o: PART_CFLAGS := $(PART000_CFLAGS)
# make cannot see that a recipe's *flags* changed, so a switch between -O0 and -O2 would silently
# keep the old object - the same shape as the "object directory is keyed on CHUNKS, not on CFLAGS"
# gotcha in docs/notes/performance.md. The object therefore depends on a stamp whose *name* carries the
# flags: a different flag set names a different (absent) stamp and rebuilds the object, an unchanged
# one leaves the same stamp in place and rebuilds nothing.
PART000_FLAGS_TAG := $(shell printf '%s' '$(PART000_CFLAGS)' | cksum | cut -d' ' -f1)
$(PARTS_DIR)/guest_blocks_part000.o: $(BUILD)/.flags-part000-$(PART000_FLAGS_TAG)
$(BUILD)/.flags-part000-$(PART000_FLAGS_TAG):
	@mkdir -p $(BUILD)
	@rm -f $(BUILD)/.flags-part000-*
	@touch $@

# ---------------------------------------------------------------------------- the steps

$(HARNESS): src/recompiler/walker/main.cpp | $(VITA3K_STAMP)
	VITA3K_DIR=$(VITA3K_DIR) src/recompiler/walker/build.sh $@

$(ROOTS):
	@mkdir -p $(dir $@)
	@touch $@

# Two pointer tables, both of them "the module's own words that hold code addresses":
#   - the RW segment's export/pointer table the startup loop walks and `blx`es;
#   - the RX segment, because this module keeps its vtables and function-pointer constants
#     there (rodata merged into the text segment). Without the second range the walk misses
#     every virtual method - 0x81220810 is called through `ldr ip, [r1, #12]; blx ip` and is
#     in no census range. The range is segment 0's: 0x81000000 + 0x5181e8 for APP_VER 01.04
#     (readelf -l); the RW table is segment 1, 0x81519000 + 0x26ae0.
#     Measured cost: 252,622 -> 268,657 blocks (+6.3%) and 745 -> 12,424 seeded roots
#     (docs/notes/walk-convergence.md, section 5).
$(DUMP): $(HARNESS) $(CENSUS) $(ROOTS)
	$(HARNESS) $(ELF) $(CENSUS) --ir-dump $@ --follow-roots --roots $(ROOTS) \
	    --pointer-table 0x81519000 0x8153fae0 \
	    --pointer-table 0x81000000 0x815181e8

# The emitter writes a whole directory, so a stamp records whether it ran. The chunk count
# is in the stamp's *name*: a different split is a different stamp, so it re-emits once, and
# the recipe drops the other stamps so that switching back re-emits too.
# The stamp is touched first and the outputs last, and that is not cosmetic: the emitter only
# rewrites a file whose content changed, so a file it left alone stays *older* than a stamp
# touched at the end of the recipe - and make then considers the whole emission stale on every
# later run (57 compile commands where a relink was due). The stamp has to be the oldest thing
# in the group, and the touch order is what makes it so.
$(GEN)/.emitted-$(CHUNKS): $(DUMP) src/recompiler/emit_c.py $(IMPORTS)
	rm -f $(GEN)/.emitted-*
	python3 src/recompiler/emit_c.py $(DUMP) --out $(GEN) --chunks $(CHUNKS) \
	    --report $(OUT)/emit-report.txt --imports $(IMPORTS)
	@touch $@
	@touch $(GENERATED)

# The stamp is a prerequisite of everything the emitter writes, not just of the part files:
# the emitter rewrites them as a side effect of another target's recipe, and make decides
# whether an object is stale from stat results it cached before that ran. The stamp is the
# one timestamp make is guaranteed to have just refreshed.
# A cold tree has none of the emitter's output and no object directory yet, and make will not
# keep a pattern rule whose prerequisite it cannot name: without these two it drops the rule below
# and reports "No rule to make target .../guest_blocks_part000.o" on a tree that builds as soon as
# the emitter has run once (found by the 01.04 re-key, which starts from `rm -rf build`).
$(GENERATED): $(GEN)/.emitted-$(CHUNKS) ;
$(BUILD)/parts-$(CHUNKS):
	@mkdir -p $@

# $(RUNTIME)/guest.h is a prerequisite though the generated C does not #include it directly: it
# reaches it through guest_blocks.h, and it carries the *layout* of GuestCtx, which every lifted
# block writes through. Without it a field added to GuestCtx relinked the runtime and left 300,000
# blocks writing at the old offsets - in both dispatcher shapes, which is how it was noticed
# (callgraph-6-hybrid-dispatch: `IR instructions: 0` on a run whose shape had not changed).
$(BUILD)/parts-$(CHUNKS)/%.o: $(GEN)/%.c $(GEN)/guest_blocks.h $(GEN)/guest_blocks_fns.h \
                               $(RUNTIME)/guest.h $(GEN)/.emitted-$(CHUNKS) | $(BUILD)/parts-$(CHUNKS)
	$(CC) $(CFLAGS) $(GEN_ALIAS_CFLAGS) $(PART_CFLAGS) -c $< -o $@

# The runtime is small enough to compile as one program: the driver, the import layer and
# the scheduler. The headers are prerequisites so that editing a semantics helper in
# guest.h relinks the binary instead of silently using the old one.
# ------------------------------------------------- the function-level emission (hybrid dispatch)
# A second shape of the same translation, emitted by src/recompiler/emit_fn_c.py: one C function
# per guest function, with interior branches as gotos, plus guest_fn_table.c indexing every block
# location those functions own. It is linked in beside the block-by-block C and chosen at run time
# by W2048_FN_DISPATCH=1 (src/runtime/main.c), so one binary carries both shapes and the block
# path stays the default.
#
# -O2 because running fast is the entire point of this shape (the block-by-block parts stay at -O0
# so a survey round stays quick), and -ffp-contract=off for the same reason it is on part000: the
# guest's floating point goes through ir_f32_*/ir_f64_* helpers, one rounding per call, and the
# flag keeps that true if the generated code ever writes an operation out directly.
#
# The batch is *every non-stub function in the call graph*, cycles and indirect callers included:
# 37,466 functions / 299,638 block locations, i.e. all but 598 of the 300,236 walked blocks. A
# static cycle is safe because `--inline-calls` refuses an edge whose callee can reach its caller
# (per call site), and an indirect call is bounded at run time by `c->fn_depth` in
# `hle_call_indirect`. A function outside the batch is still dispatched block by block, so the two
# shapes mix freely - and both have to produce the same counters
# (the function-level batch with indirect cycles).
#
#   FN_CYCLIC=0        leave out leaf_depth == -1 (static cycles and indirect calls) - a bisect knob
#   FN_DEPTH=2         narrow to functions at most this deep (a bisect knob)
#   FN_ALLOW_YIELD=0   leave out functions that can block (a bisect knob)
#   FN_PARTS=24        translation units; 300k blocks at -O2 is ~290 MB of C, so more units keeps
#                      both the -j4 wall time and the per-unit memory down
#   FN_ELIDE=0         keep every cpsr flag write (the default drops the ones a later write in the
#                      same block overwrites with nothing reading cpsr between) - a bisect knob
#   FN_HOIST_BUDGET=0  disable block budget check hoisting (emit ir_chain_full check on every block)
#   FN_FUSE=0          do not fuse the frontend's byte-split vector loads/stores (vst1.8/vld1.8) and
#                      vpush/vpop S-register pairs into 64-bit accesses (emit_fn_c.py
#                      fuse_vector_memory; batch only). With 0 the generated C is byte-identical to
#                      the C before the pass existed - a bisect knob
FN_CYCLIC ?= 1
FN_DEPTH  ?=
FN_ALLOW_YIELD ?= 1
FN_PARTS  ?= 24
FN_ELIDE  ?= 1
FN_HOIST_BUDGET ?= 1
FN_FUSE ?= 1
#   FN_RECURSE=1|2     E1: compile the calls that close a cycle as C calls bounded by c->fn_depth <
#                      IR_FN_DEPTH_MAX (past the cap: the dispatcher, as before). 1 = direct
#                      self-recursion, 2 = also calls inside a call-graph cycle. 0 (the default)
#                      emits byte-identical C; the key/stamp suffix `-rc<N>` is added only when on.
#                      docs/notes/recompiler-runtime.md "E1".
FN_RECURSE ?= 0
#   FN_VEC=1 (default since the E2 wrap-up, G4 identical) E2: vector values are __m128i in the batch (irv_* helpers of guest.h) and a
#                      GetVector right after the SetVector of the same q register reuses the value.
#                      FN_VEC=0 emits the u128 C of before E2; the key/stamp suffix `-vc1` is added
#                      only when on. docs/notes/codegen-quality.md "E2".
FN_VEC ?= 1
#   FN_RESTRICT=1      probe (task 11): emitted functions take `GuestCtx* restrict c` and load c->mem once
#                      into a local `m`, used by the m-taking memory helpers (guest.h ir_*_m). Off by
#                      default; with 0 the generated C is byte-identical to before. The key is added to
#                      the stamp and object dir only when on, so the default paths do not move.
FN_RESTRICT ?= 0
#   FN_PROMOTE=1       register promotion pilot (task 12): the functions listed in FN_PROMOTE_LIST keep
#                      r0..r14 and cpsr in C locals between sync points (calls, imports, returns);
#                      c->mem goes in a local `m`. The list is a file of hex entry addresses, one per
#                      line, `#` comments: `make FN_PROMOTE=1 FN_PROMOTE_LIST=src/recompiler/promote-pilot.txt`.
#                      FN_PROMOTE=0 (the default) emits byte-identical C. docs/notes/codegen-quality.md.
FN_PROMOTE ?= 0
FN_PROMOTE_LIST ?=
FN_SELECT := --acyclic-batch $(if $(filter 0,$(FN_CYCLIC)),,--include-cyclic) \
             $(if $(strip $(FN_DEPTH)),--max-leaf-depth $(FN_DEPTH)) \
             $(if $(filter 0,$(FN_ALLOW_YIELD)),--non-yielding-only) \
             $(if $(filter 0,$(FN_ELIDE)),,--elide-dead-flags) \
             $(if $(filter 0,$(FN_HOIST_BUDGET)),,--hoist-budget) \
             $(if $(filter 0,$(FN_FUSE)),,--fuse-vector-mem) \
             $(if $(filter 0,$(FN_RECURSE)),,--recurse $(FN_RECURSE)) \
             $(if $(filter 1,$(FN_VEC)),--vec) \
             $(if $(filter 1,$(FN_RESTRICT)),--restrict-ctx) \
             $(if $(filter 1,$(FN_PROMOTE)),--promote-list $(or $(FN_PROMOTE_LIST),$(error FN_PROMOTE=1 needs FN_PROMOTE_LIST=<file>)))
FN_CFLAGS := -O2 -ffp-contract=off $(GEN_ALIAS_CFLAGS)
# FN_KEY names one emitter setting. The generated tree (FN_DIR), the objects (FN_OBJ_DIR) and the
# stamp all carry it, so each setting has its own C, stamp and objects and a knob toggle costs a
# relink, not a re-emit plus a recompile of the batch. `build/generated-fn` is a symlink to
# the active setting's tree (updated by `make fn-link`, and by the stamp rule after an emit; a
# `make -n` never touches it). Do not put a real directory there.
FN_KEY := $(FN_PARTS)-d$(FN_DEPTH)-y$(FN_ALLOW_YIELD)-c$(FN_CYCLIC)-e$(FN_ELIDE)-b$(FN_HOIST_BUDGET)-f$(FN_FUSE)$(if $(filter 1,$(FN_RESTRICT)),-r1)$(if $(filter 1,$(FN_PROMOTE)),-pm1)$(if $(filter 0,$(FN_RECURSE)),,-rc$(FN_RECURSE))$(if $(filter 1,$(FN_VEC)),-vc1)
FN_DIR    := $(BUILD)/generated-fn-$(FN_KEY)
FN_PARTS_C := $(addprefix $(FN_DIR)/,$(shell seq -f 'guest_fn_part%03g.c' 0 $$(( $(FN_PARTS) - 1 ))))
FN_GENERATED := $(FN_PARTS_C) $(FN_DIR)/guest_fn_table.c $(FN_DIR)/guest_fn_c.h
FN_OBJ_DIR := $(BUILD)/fn-parts-$(FN_KEY)
# TIME_UNITS=1 wraps each batch-unit compile in `/usr/bin/time -v -o <unit>.o.time` (peak RSS and
# wall per unit; summarised by `tools/perf_bench.sh buildcost`). Off by default: no change.
FN_TIME = $(if $(TIME_UNITS),/usr/bin/time -v -o $@.time )
FN_OBJECTS := $(patsubst $(FN_DIR)/%.c,$(FN_OBJ_DIR)/%.o,$(FN_PARTS_C) $(FN_DIR)/guest_fn_table.c)

# The function-level batch: its own stamp, its own output directory, and the call graph's two
# attribution files as inputs (the batch is chosen from `functions.csv`'s leaf_depth/can_yield and
# its block list from `block_owners.csv`, so a regraph rewrites it).
# The selection is in the stamp's *name*, for the same reason the chunk count is in the block
# emitter's: a different batch is a different emission, and make cannot see a changed recipe
# variable (`make FN_DEPTH=0` after a plain `make` would silently keep the old batch).
FN_STAMP := $(FN_DIR)/.emitted-fn-d$(FN_DEPTH)-y$(FN_ALLOW_YIELD)-c$(FN_CYCLIC)-p$(FN_PARTS)-e$(FN_ELIDE)-b$(FN_HOIST_BUDGET)-f$(FN_FUSE)$(if $(filter 1,$(FN_RESTRICT)),-r1)$(if $(filter 1,$(FN_PROMOTE)),-pm1)$(if $(filter 0,$(FN_RECURSE)),,-rc$(FN_RECURSE))$(if $(filter 1,$(FN_VEC)),-vc1)
# `emit_c.py` is a prerequisite because the fn emitter *imports* it: the opcode, statement and
# flag-producer tables are one home, so a change to one of them changes this emission without
# touching `emit_fn_c.py`. Leaving it out cost a rebuild: the block shape re-emitted and the fn
# shape kept emitting `ir_unimplemented` for four opcodes that had just been implemented.
$(FN_STAMP): $(DUMP) src/recompiler/emit_fn_c.py src/recompiler/emit_c.py $(IMPORTS) \
             $(if $(filter 1,$(FN_PROMOTE)),$(FN_PROMOTE_LIST)) \
             $(shell ls data/callgraph/functions.csv data/callgraph/edges.csv \
                           data/callgraph/block_owners.csv 2>/dev/null)
	@mkdir -p $(FN_DIR)
	rm -f $(FN_DIR)/.emitted-fn-*
	python3 src/recompiler/emit_fn_c.py $(DUMP) --out $(FN_DIR) $(FN_SELECT) \
	    --fold-temps --inline-calls --table --imports $(IMPORTS) --parts $(FN_PARTS) \
	    --report $(OUT)/emit-fn-report.txt --no-compile-check
	@touch $@
	@touch $(FN_GENERATED)
	ln -sfn generated-fn-$(FN_KEY) $(BUILD)/generated-fn

# Point build/generated-fn at this setting's tree (existing tree only).
.PHONY: fn-link
fn-link:
	@if [ -d $(FN_DIR) ]; then ln -sfn generated-fn-$(FN_KEY) $(BUILD)/generated-fn; else echo "fn-link: no tree $(FN_DIR) yet"; fi

# The objects are the compile check: a syntax error in the emission fails this rule, which is
# cheaper than a separate `gcc -fsyntax-only` pass over every part before the real compile.
$(FN_OBJ_DIR):
	@mkdir -p $@

$(FN_GENERATED): $(FN_STAMP) ;
$(FN_OBJ_DIR)/%.o: $(FN_DIR)/%.c $(FN_DIR)/guest_fn_c.h $(RUNTIME)/guest.h \
                   $(FN_STAMP) | $(FN_OBJ_DIR)
	$(FN_TIME)$(CC) $(CFLAGS) -I$(FN_DIR) $(FN_CFLAGS) -c $< -o $@


RUNTIME_SRC := $(RUNTIME)/main.c $(RUNTIME)/hle.c $(RUNTIME)/thread.c $(RUNTIME)/gxm.c \
               $(RUNTIME)/gxm_capture.c $(RUNTIME)/gxm_live.c $(RUNTIME)/corrupt.c $(RUNTIME)/memlife.c \
               $(RUNTIME)/memory.c $(RUNTIME)/mspace.c \
               $(RUNTIME)/fios.c $(RUNTIME)/net.c $(RUNTIME)/np.c \
               $(RUNTIME)/ngs.c $(RUNTIME)/video.c $(RUNTIME)/audiodec.c \
               $(RUNTIME)/audio_device.c $(RUNTIME)/audio_backend_alsa.c \
               $(RUNTIME)/audio_backend_pulse.c $(RUNTIME)/audio_backend_sdl.c \
               $(RUNTIME)/audio_backend_wasapi.c $(RUNTIME)/audio_backend_coreaudio.c \
               $(RUNTIME)/audio_backend_null.c \
               $(RUNTIME)/dataimports.c $(RUNTIME)/profiler.c $(RUNTIME)/paths.c
RUNTIME_HDR := $(RUNTIME)/paths.h $(RUNTIME)/guest.h $(RUNTIME)/hle.h $(RUNTIME)/thread.h $(RUNTIME)/gxm.h \
               $(RUNTIME)/gxm_capture.h \
               $(RUNTIME)/memory.h $(RUNTIME)/fios.h $(RUNTIME)/np.h \
               $(RUNTIME)/ngs.h $(RUNTIME)/audio_device.h $(RUNTIME)/video.h $(RUNTIME)/audiodec.h \
               $(RUNTIME)/profiler.h

# The renderer port is C++ (Vita3K's GXM+Vulkan renderer behind a C API), so a live build links it
# through a C++ driver and takes the whole third-party list the port itself needs. `LIVE=0` keeps the
# plain C build: the live path is what the renderer work is aiming at, but a normal run does not need
# a Vulkan device to be correct. `make` builds the port and everything it needs (see "Vita3K externals and the port" above).
LIVE     ?= 0
VITA3K_BUILD_ABS := $(abspath $(VITA3K_BUILD))
# The loader by its SONAME, not by the `libvulkan.so` development symlink: that symlink belongs to
# `libvulkan-dev`, which `apt autoremove` takes with it when nothing depends on it, and the link then
# fails on a machine where the run-time loader (`libvulkan1`, `/lib/.../libvulkan.so.1`) is present
# and the binary would have loaded fine. Same shape as the swscale entry two lines up.
# VULKAN_LIBS / CRYPTO_LIBS: override on the command line, or take pkg-config's answer. The Vulkan fallback is
# the SONAME (see above); the crypto one is -lcrypto.
VULKAN_LIBS ?= $(shell pkg-config --libs vulkan 2>/dev/null || echo -l:libvulkan.so.1)
CRYPTO_LIBS ?= $(shell pkg-config --libs libcrypto 2>/dev/null || echo -lcrypto)
PORT_LINK := $(PORT_LIB) $(VULKAN_LIBS) \
             $(VITA3K_BUILD_ABS)/external/sdl/Release/libSDL3.a \
             $(VITA3K_BUILD_ABS)/external/fmt/Release/libfmt.a \
             $(VITA3K_BUILD_ABS)/external/spdlog/Release/libspdlog.a \
             $(VITA3K_BUILD_ABS)/external/Release/libglad.a \
             $(VITA3K_BUILD_ABS)/external/xxHash/cmake_unofficial/Release/libxxhash.a \
             $(VITA3K_BUILD_ABS)/external/Release/libminiz.a \
             $(VITA3K_BUILD_ABS)/external/SPIRV-Cross/Release/libspirv-cross-core.a \
             $(VITA3K_BUILD_ABS)/external/SPIRV-Cross/Release/libspirv-cross-glsl.a \
             $(VITA3K_BUILD_ABS)/external/glslang/glslang/Release/libglslang.a \
             $(VITA3K_BUILD_ABS)/external/glslang/glslang/Release/libGenericCodeGen.a \
             $(VITA3K_BUILD_ABS)/external/glslang/glslang/Release/libMachineIndependent.a \
             $(VITA3K_BUILD_ABS)/external/glslang/glslang/OSDependent/Unix/Release/libOSDependent.a \
             $(VITA3K_BUILD_ABS)/external/glslang/SPIRV/Release/libSPIRV.a \
             $(CRYPTO_LIBS) -ldl -lm -lpthread
LIVE_SRC :=

# The port's third-party libraries (SDL3, glslang, SPIRV-Cross, ...) are LLVM bitcode built by clang,
# so the live link has to be a clang++ link: GNU ld cannot read the archive members at all.
PORT_CXX ?= clang++

# The audio backends need the thread library (the pump thread) and, on Linux, `dl` for the two
# backends that load their library at run time; WASAPI needs the COM entry points and CoreAudio its
# framework. Nothing here is a *dependency* of the plain build beyond libm: a backend that cannot
# find its library refuses and the next one is tried.
UNAME_S := $(shell uname -s)
ifeq ($(OS),Windows_NT)
PLATFORM_LIBS := -lole32 -luuid
else ifeq ($(UNAME_S),Darwin)
PLATFORM_LIBS := -framework AudioToolbox -framework CoreFoundation
else
PLATFORM_LIBS := -ldl
endif

ifeq ($(LIVE),1)
RUNTIME_LINKER := $(PORT_CXX)
RUNTIME_EXTRA_SRC := $(LIVE_SRC)
# -flto: the port's libraries are LLVM bitcode (see PORT_CXX above), so the link is an LTO link.
# FFMPEG_LINK carries -Wl,--no-relax: the ffmpeg-core 7.1 objects (built with GCC 15.2) carry `push sym@GOTPCRELX`, which GNU ld
# 2.42 (Ubuntu 24.04) relaxes into `addr32 call sym` - a jump into ff_aac_scalefactor_code's data at the first
# movie open (SIGTRAP in sceMp4OpenFile). With the flag the 10600-frame hash run is identical to the old zip's
# (pinned-ffmpeg switch).
RUNTIME_EXTRA_LIBS := -flto $(PORT_LINK) $(FFMPEG_LINK) -lpthread $(PLATFORM_LIBS)
LIVE_CFLAGS := -DW2048_HAVE_LIVE
# The library is a prerequisite too: editing the port must relink the live binary, which it does not
# do by itself (the objects above are dated by the runtime's sources, not the port's).
LIVE_DEPS := $(PORT_LIB) $(EXTERNALS_STAMP) $(CACHE)/shaders-builtin
else
RUNTIME_LINKER := $(CC)
RUNTIME_EXTRA_SRC :=
RUNTIME_EXTRA_LIBS := -lm -lpthread $(PLATFORM_LIBS) $(FFMPEG_LINK)
LIVE_CFLAGS :=
LIVE_DEPS :=
endif

# LIVE changes the linker and the libraries, which make cannot see from the file list alone: the
# runtime objects live in a directory named for the flavour, so switching it recompiles and relinks
# instead of silently keeping the other binary.
# The stamp is keyed by profile as well, and other stamps are no longer removed: each flavour has its
# own object directory, so a stale stamp of another flavour can neither be used nor mislead.
$(BUILD)/.live-$(LIVE)$(PROFILE_TAG):
	@mkdir -p $(BUILD)
	@touch $@

# The runtime is compiled to objects rather than in one gcc invocation: a LIVE build links through a
# C++ driver (the renderer port is C++), and g++ must not be handed the C sources.
RUNTIME_OBJ_DIR := $(BUILD)/runtime-$(LIVE)$(PROFILE_TAG)
RUNTIME_OBJ := $(patsubst $(RUNTIME)/%.c,$(RUNTIME_OBJ_DIR)/%.o,$(RUNTIME_SRC))
LIVE_OBJ := $(patsubst $(RUNTIME)/%.cpp,$(RUNTIME_OBJ_DIR)/%.o,$(RUNTIME_EXTRA_SRC))

# --------------------------------------------------------- semantic overlays (src/overlays)
# Hand-written C for a guest function, chosen over the mechanical emission at run time (overlays.h
# has the contract). Always linked: `guest_overlays[]` is the table the dispatcher consults, and a
# build with no overlays in it is the same binary with an empty table. They are compiled at -O2 with
# a `guest.h` that the runtime also uses, and they see the generated `guest_fn_c.h` because an
# overlay delegates an interior entry point to the mechanical function.
OVERLAY_DIR := src/overlays
OVERLAY_SRC := $(filter-out $(addprefix $(OVERLAY_DIR)/,$(OVERLAY_EXCLUDE)),$(sort $(wildcard $(OVERLAY_DIR)/*.c)))
OVERLAY_OBJ_DIR := $(BUILD)/overlays$(PROFILE_TAG)$(OV_TAG)
OVERLAY_OBJ := $(patsubst $(OVERLAY_DIR)/%.c,$(OVERLAY_OBJ_DIR)/%.o,$(OVERLAY_SRC))
# PRIVATE_DIR=/path: also compile and link $(PRIVATE_DIR)/overlays/*.c (overlays that live outside the repo).
# Their basenames must differ from the in-repo ones (one object directory); OVERLAY_EXCLUDE applies to both.
# The build writes build/w2048-recomp[-live]$(PROFILE_TAG)-priv and build/overlays$(PROFILE_TAG)-priv (OV_TAG, above); the public binary is untouched.
ifneq ($(strip $(PRIVATE_DIR)),)
PRIVATE_OV_SRC := $(filter-out $(addprefix $(PRIVATE_DIR)/overlays/,$(OVERLAY_EXCLUDE)),$(sort $(wildcard $(PRIVATE_DIR)/overlays/*.c)))
OVERLAY_OBJ += $(patsubst $(PRIVATE_DIR)/overlays/%.c,$(OVERLAY_OBJ_DIR)/%.o,$(PRIVATE_OV_SRC))
endif
OVERLAY_HDR := $(OVERLAY_DIR)/overlays.h $(RUNTIME)/guest.h

$(OVERLAY_OBJ_DIR):
	@mkdir -p $@

# `guest_fn_c.h` (the batch's header) is a prerequisite: without it an overlay cannot name the
# function it delegates to. The Lane B readings in these files are behind
# `W2048_OVERLAY_READINGS`, which defaults to 0, so this build sees only the overlays; the readings
# are checked with a `-fsyntax-only` pass (the command is at the top of each file).
$(OVERLAY_OBJ_DIR)/%.o: $(OVERLAY_DIR)/%.c $(OVERLAY_HDR) $(FN_DIR)/guest_fn_c.h \
                        | $(OVERLAY_OBJ_DIR)
	$(CC) $(CFLAGS) $(RUNTIME_CFLAGS) $(PROFILE_CFLAGS) -I$(FN_DIR) -c $< -o $@

ifneq ($(strip $(PRIVATE_DIR)),)
$(OVERLAY_OBJ_DIR)/%.o: $(PRIVATE_DIR)/overlays/%.c $(OVERLAY_HDR) $(FN_DIR)/guest_fn_c.h \
                        | $(OVERLAY_OBJ_DIR)
	$(CC) $(CFLAGS) $(RUNTIME_CFLAGS) $(PROFILE_CFLAGS) -I$(FN_DIR) -I$(OVERLAY_DIR) -I$(PRIVATE_DIR)/overlays -c $< -o $@
endif

$(RUNTIME_OBJ_DIR):
	@mkdir -p $@

# The generated headers are prerequisites because the runtime includes them: a cold tree compiles
# main.c before the emitter has run otherwise, and `-j4` makes that the usual order.
$(BUILD)/atrac9/%.o: $(ATRAC9_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(RUNTIME_CFLAGS) -c $< -o $@

$(RUNTIME_OBJ_DIR)/%.o: $(RUNTIME)/%.c $(RUNTIME_HDR) $(GEN)/guest_blocks.h \
                        $(GEN)/guest_imports.h $(GEN)/.emitted-$(CHUNKS) \
                        $(BUILD)/.live-$(LIVE)$(PROFILE_TAG) | $(RUNTIME_OBJ_DIR)
	$(CC) $(CFLAGS) $(RUNTIME_CFLAGS) $(LIVE_CFLAGS) $(PROFILE_CFLAGS) -c $< -o $@

$(BINARY): $(RUNTIME_OBJ) $(LIVE_OBJ) $(OBJECTS) $(FN_OBJECTS) $(OVERLAY_OBJ) $(ATRAC9_OBJ) \
           $(GEN)/guest_blocks.h $(GEN)/guest_imports.h $(GEN)/.emitted-$(CHUNKS) \
           $(BUILD)/.live-$(LIVE)$(PROFILE_TAG) $(LIVE_DEPS) | fn-link
	$(RUNTIME_LINKER) -o $@ $(RUNTIME_OBJ) $(LIVE_OBJ) $(OBJECTS) $(FN_OBJECTS) $(OVERLAY_OBJ) \
	    $(ATRAC9_OBJ) $(RUNTIME_EXTRA_LIBS)

# ------------------------------------------------------------------------------ running

# Where the runtime looks for the guest's files, as the user's own extracted data. `make run`
# uses the development extraction; a deliverable passes the user's package directory instead.
run: $(BINARY)
	$(BINARY) $(ELF) --blocks $(BLOCKS) --trace 40 --assets $(ASSETS)

# Survey mode: step over missing blocks so one run reports a whole stretch of them, and
# append each stretch to $(ROOTS), which the next round's walk then lifts. The state is
# knowingly wrong after the first gap, so this is a survey of what to lift, not a run of
# the game. Repeat until the roots file stops growing: that is Phase 3's convergence.
#
# `--spin-limit 0` because the loading screen's display callback legitimately spins on
# sceKernelGetProcessTime: guest time runs at about 20M blocks per second there, so the
# default 200,000 x 100 backstop would stop the run on the warning screen (42M blocks) long
# before it reaches a gap worth surveying. The budget is the only stop for a survey run.
round:
	@for round in $$(seq 1 $(ROUNDS)); do \
	    echo "=== round $$round ===" >&2; \
	    $(MAKE) -j$(JOBS) $(BINARY) || exit 1; \
	    $(BINARY) $(ELF) --blocks $(BLOCKS) --trace 40 --continue --assets $(ASSETS) \
	        --missing $(ROOTS) --missing-budget 4000 --spin-limit 0 || true; \
	    sort -u $(ROOTS) -o $(ROOTS); \
	done

# Turn the user's own dumps into the decrypted ELF and the merged asset tree (tools/setup_game.py, the same code
# the Flatpak build's first module runs). `make setup ROMS="<paths>"`: the zips of the game, the 01.04 patch and the
# DLC (any names, found by their PARAM.SFO; a shell glob works), a Vita3K data directory, a directory of zips, or a
# directory with eboot.elf and data/. It builds src/importer first (a small tool from a few Vita3K sources: needs
# the fetched submodule, a C++23 compiler, cmake, ninja and the OpenSSL headers), then writes $(SETUP_GAME)/eboot.elf
# and $(SETUP_GAME)/data, validated against data/eboot.sha256 and game-data.sha256. Inputs are only read.
SETUP_GAME ?= build/game
IMPORT_BIN := $(OUT)/import/w2k48-import
$(IMPORT_BIN): src/importer/main.cpp src/importer/CMakeLists.txt
	cmake -S src/importer -B $(OUT)/import -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang -DCMAKE_BUILD_TYPE=Release -DVITA3K_DIR=$(abspath $(VITA3K_DIR))
	cmake --build $(OUT)/import
import-tool: $(IMPORT_BIN)
setup: $(IMPORT_BIN)
	@test -n "$(ROMS)" || { echo "usage: make setup ROMS=\"<zips, a Vita3K data directory, or a directory>\"" >&2; exit 1; }
	python3 -B tools/setup_game.py --tool $(IMPORT_BIN) --out $(SETUP_GAME) --game $(ROMS)
.PHONY: setup import-tool

# The runtime's own test: the guest heap is the one piece of this project whose correctness is
# not "does the game do the right thing" but a property of an algorithm, so it is checked on the
# host, without the game. `make test` runs it (and is where future runtime tests go).
TEST_SRC := $(wildcard $(RUNTIME)/tests/*.c)
TEST_BIN := $(OUT)/tests/$(notdir $(basename $(TEST_SRC)))

# Each test is linked against every runtime module except the driver, so a test can exercise
# whatever it needs without the Makefile having to know which.
TEST_LIBS := $(filter-out $(RUNTIME)/main.c,$(RUNTIME_SRC))

# Each test runs with its own empty W2048_ROOT (build/tests/root-<name>): an explicit root keeps save data
# inside it, so no test reads or writes the user's real saves (~/.local/share/w2k48-recomp/savedata).
test: $(TEST_SRC) $(RUNTIME_SRC) $(RUNTIME_HDR) $(ATRAC9_OBJ)
	@mkdir -p $(OUT)/tests
	@for source in $(TEST_SRC); do \
	    name=$$(basename $$source .c); \
	    echo "=== $$name"; \
	    $(CC) $(CFLAGS) $(RUNTIME_CFLAGS) $(PROFILE_CFLAGS) -g -o $(OUT)/tests/$$name $$source $(TEST_LIBS) \
	        $(ATRAC9_OBJ) $(FFMPEG_LINK) -lm -lpthread $(PLATFORM_LIBS) || exit 1; \
	    root=$(abspath $(OUT))/tests/root-$$name; rm -rf "$$root"; mkdir -p "$$root"; \
	    W2048_ROOT="$$root" $(OUT)/tests/$$name || exit 1; \
	done

# D71: the runtime's thread-safety test under ThreadSanitizer (gcc's libtsan, already installed). Only the
# runtime objects and this test are instrumented, never the generated code. `make test` also runs the same
# test uninstrumented.
.PHONY: test-tsan
test-tsan: $(RUNTIME)/tests/test_thread_locks.c $(RUNTIME)/tests/test_exclusives.c $(RUNTIME)/tests/test_thread_groups.c $(RUNTIME_SRC) $(RUNTIME_HDR) $(ATRAC9_OBJ)
	@mkdir -p $(OUT)/tests
	$(CC) $(CFLAGS) -O1 -g -fsanitize=thread -o $(OUT)/tests/test_thread_locks_tsan $(RUNTIME)/tests/test_thread_locks.c $(TEST_LIBS) \
	    $(ATRAC9_OBJ) $(FFMPEG_LINK) -lm -lpthread $(PLATFORM_LIBS)
	TSAN_OPTIONS="halt_on_error=1 report_signal_unsafe=0" setarch $(shell uname -m) -R $(OUT)/tests/test_thread_locks_tsan
	$(CC) $(CFLAGS) -O1 -g -fsanitize=thread -o $(OUT)/tests/test_exclusives_tsan $(RUNTIME)/tests/test_exclusives.c $(TEST_LIBS) \
	    $(ATRAC9_OBJ) $(FFMPEG_LINK) -lm -lpthread $(PLATFORM_LIBS)
	TSAN_OPTIONS="halt_on_error=1 report_signal_unsafe=0" setarch $(shell uname -m) -R $(OUT)/tests/test_exclusives_tsan
	$(CC) $(CFLAGS) -O1 -g -fsanitize=thread -o $(OUT)/tests/test_thread_groups_tsan $(RUNTIME)/tests/test_thread_groups.c $(TEST_LIBS) \
	    $(ATRAC9_OBJ) $(FFMPEG_LINK) -lm -lpthread $(PLATFORM_LIBS)
	TSAN_OPTIONS="halt_on_error=1 report_signal_unsafe=0" setarch $(shell uname -m) -R $(OUT)/tests/test_thread_groups_tsan

# `make clean` removes what the build made in build/ and keeps the user's imported game (build/game), the
# Flatpak state (build/flatpak) and the live renderer's cache (cache/: a cold shader cache is a slow start).
# `make clean-game` removes build/game; `make distclean` removes all of build/ (including the Flatpak state) and
# cache/. They are separate so none deletes by accident what takes a long time to get back (build/game: `make
# setup`; the rest of build/: about 17 minutes of compiling).
clean:
	@test ! -d $(OUT) || find $(OUT) -mindepth 1 -maxdepth 1 ! -name game ! -name flatpak -exec rm -rf {} +
clean-game:
	rm -rf $(GAME)
distclean:
	rm -rf $(OUT) $(CACHE)

# Install the live binary and its read-only program data (the Vita3K built-in shaders) under a prefix. Installed,
# the program finds them at <prefix>/share/w2k48-recomp from its own location, and keeps the game data, caches,
# logs and saves in the per-user XDG directories (src/runtime/paths.h). Needs `make LIVE=1` to have built
# the binary (this target builds it if it is out of date). The game itself is the user's own: not installed.
PREFIX  ?= /usr/local
DESTDIR ?=
install: $(CACHE)/shaders-builtin
	$(MAKE) --no-print-directory LIVE=1 $(OUT)/w2048-recomp-live$(PROFILE_TAG)$(OV_TAG)
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/w2k48-recomp
	install -m 755 $(OUT)/w2048-recomp-live$(PROFILE_TAG)$(OV_TAG) $(DESTDIR)$(PREFIX)/bin/w2048-recomp-live
	rm -rf $(DESTDIR)$(PREFIX)/share/w2k48-recomp/shaders-builtin
	cp -r $(CACHE)/shaders-builtin $(DESTDIR)$(PREFIX)/share/w2k48-recomp/shaders-builtin
.PHONY: install
