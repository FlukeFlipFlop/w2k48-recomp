# Vita3K automation reference

How to run Vita3K programmatically, capture logs, and compare outputs — without
touching the user's `~/.local/share/Vita3K`.

## Binary

`third_party/Vita3K/build/linux-ninja-clang/bin/Debug/Vita3K`

- Version: `Vita3K v0.2.1 4182-53b9cdd2` (verified via `--version`, runs headless, exit 0).

## Relevant CLI flags (from `vita3k/config/src/config.cpp`)

| Flag | Meaning |
|---|---|
| `--console,-z` | Start in console mode (no GUI). |
| `--frontend <qt\|sdl>` | `qt` = full GUI; `sdl` = plain window that runs the app from `-r` and quits with it. |
| `--installed-path,-r <path>` | Path to an installed app to run. |
| `--self,-S <path>` | Path to a SELF/ELF to run inside a title ID. |
| `--archive-log,-A` | Write a duplicate log named `<TITLE_ID> - [title].log`. |
| `--log-level,-l <n>` | `0`=TRACE … `5`=CRITICAL, `6`=OFF (default INFO=2). |
| `--config-location,-c <path>` | Use a config from a given location (`.yml` file or directory). |
| `--load-config,-f` / `--keep-config,-w` | Load a config / do not overwrite it. |
| `--recompile-shader,-s <gxp>` | Recompile one GXP shader to GLSL/SPIR-V and quit. |
| `--log-active-shaders` | Log active shaders (very useful for shader census). |
| `--log-uniforms,-U` | Log shader uniforms. |
| `--color-surface-debug,-C` | Save color surfaces (framebuffer dumps). |
| `--backend-renderer,-B <name>` | Renderer backend (Vulkan/OpenGL). |
| `--pkg <path> --zrif <key>` | Install a .pkg from CLI. |
| `--firmware <pup>` | Install firmware from CLI. |

Run `Vita3K --help` for the full list.

## Log locations

- Logs print to stdout/stderr when run from a terminal.
- On disk (verified with isolated `XDG_CACHE_HOME`): `$XDG_CACHE_HOME/Vita3K/vita3k.log`,
  plus `shaderlog/` and `texturelog/` subdirectories. Default is `~/.cache/Vita3K/`.
- With `-A`, a per-title log is also written to `<log_path>/logs/<TITLE_ID> - [title].log`.

## Isolating a run (don't touch user data)

Three mechanisms, most → least isolated:

1. **Portable mode:** create a `portable/` directory next to the binary
   (`.../bin/Debug/portable/`). Vita3K then uses `portable/fs`, `portable/config`,
   `portable/cache`, etc., instead of the user dirs. (Source: `vita3k/app/src/app_init.cpp`.)
2. **Redirect XDG dirs:** run with
   `XDG_DATA_HOME=<tmp> XDG_CONFIG_HOME=<tmp> XDG_CACHE_HOME=<tmp> Vita3K ...`.
3. **`-c <path>`** to point config elsewhere (less complete than 1–2).

⚠️ **Redirecting only `XDG_CACHE_HOME` is not enough.** Verified 2026-10-14:
running the installed game that way still (a) rewrites
`~/.config/Vita3K/config.yml` (including persisting `archive-log: true` from
`-A`) and (b) writes normal runtime data into
`~/.local/share/Vita3K/Vita3K/ux0/user/…` (trophy/save metadata) when the game
boots. The game itself can be run read-only via `-r PCSA00015`; the writes around
it are Vita3K's, not the game's. For a production A/B harness, use portable mode
or redirect `XDG_DATA_HOME` **and** `XDG_CONFIG_HOME` (an isolated data dir needs
its own firmware + installed app, so copy them once).

Note `-r/--installed-path` takes the **title ID** (`-r PCSA00015`), not a
filesystem path — passing a path fails with "CLI parsing error ... not in
{PCSA00015}".

Verified command that boots the game and logs everything
(`<scratch>/vita3k-run/run2.log`):

```bash
XDG_CACHE_HOME=$PWD/work/vita3k-run \
  Vita3K/build/linux-ninja-clang/bin/Debug/Vita3K \
  --frontend sdl -r PCSA00015 -A -l 1
```

`--frontend` picks the window: `qt` is the full interface, `sdl` is "a plain window that runs the app
given by `-r` and quits with it" (its own help text, `vita3k/config/src/config.cpp`). **Input only
works in the Qt frontend**, so anything driven by hand — the recorder's manual navigation to a race,
for example — has to use `qt`. The recorder hooks the renderer (`batch.cpp`, `scene.cpp`), so it is
frontend-independent; only the driving changes.

It logs module loads with load addresses
(`Loaded module segment 0 @ [0x81000000 - 0x81504914]`), the module NID, every
resolved/unresolved variable import with its address, and any load errors. The
log is the cheapest cross-check for anything we derive from the binaries
(e.g. it confirmed the module info address `0x813F2108` and NID `0x5063D7C9`).

## Future output comparison

What we can capture per run to diff against later (e.g. our recomp runtime):

- console/archived logs (`-A -l TRACE`) — module loads, GXM calls, errors
- active shaders (`--log-active-shaders`) and uniforms (`-U`)
- the shader log: every registered GXP program is dumped as
  `<cache|log path>/shaderlog/<TITLE_ID>/<module>/vk13-<hash>.gxp` (exactly
  `SceGxmProgram.size` bytes, so it hashes against the static census — see
  [shader-translation-spike.md](shader-translation-spike.md))
- framebuffer/color-surface dumps (`-C`)
- frametimes (Vita3K performance overlay / external `MangoHud` if present)

## Notes

- The SDL frontend runs without Qt, so it needs no display server; the Qt
  frontend needs one. Prefer SDL + `-r` for headless-ish automation where a
  display is unavailable.
- `--recompile-shader` is a direct hook into Vita3K's GXP→GLSL recompiler —
  useful reference when building our own shader translation (Gemini Phase 4.4).

## Opt-in diagnostic environment variables of the reference build (task 55)

The reference Vita3K is stock by default. Two patches change behaviour only on request
(`vita3k-a12-timing.patch`, `vita3k-vulkan-hang-diagnostics.patch`):

| Variable | Effect | Default (unset) |
|---|---|---|
| `W2048_V3K_IMMEDIATE_PRESENT=1` | swapchain present mode forced to Immediate (log `Present mode: Immediate`) | stock preference mailbox > fifo-relaxed > fifo |
| `VITA3K_A12_HZ=<1..1000>` | emulated display refresh (vblank tick) | 60 |
| `W2048_V3K_FENCE_TIMEOUT_MS=<n>` (`1` = 3000) | bounds the Vulkan fence/condvar waits (`context.cpp`, `texture.cpp`, `screen_renderer.cpp`); on timeout logs `[vulkan-hang]` and fence status | wait forever (stock) |

## The patch series is behind the tree (2026-10-29)

The vendored tree now carries changes that no patch file contains yet, because the patches overlap
by file and cannot be regenerated independently (`vita3k-recorder.patch` and
`vita3k-shader-cache-key.patch` own the same four files; `vita3k-recorder.patch` and
`vita3k-zero-drain-no-wait.patch` both own `renderer/src/batch.cpp`). They still apply cleanly to a
pristine index (`git -C Vita3K apply --check --cached`, exit 0), so the series is *valid*, only
incomplete:

- `renderer/src/batch.cpp` - the race capture trigger (`W2048_CAPTURE_ON_RACE`,
  `W2048_CAPTURE_MIN_DRAWS`, `W2048_CAPTURE_AFTER`, `W2048_TRACE_RACE_TRIGGER`,
  `W2048_DIGEST_FOLLOW_CAPTURE`), the page budget raised from 65,536 to 131,072 pages with a one-shot
  warning, and `port_capture_trigger::note_path`.
- `renderer/src/port_trace.h` - `mutable_digest_range()` and `follow_capture()`.
- `io/src/io.cpp` - the `TrackProfiles` report, as `renderer::port_capture_trigger::note_path` (the
  definition is inside `namespace renderer` in `batch.cpp`, so the declaration has to be too).

Regenerating the series means rebuilding it order by order (apply each patch to the index, diff, and
carry the result forward) rather than hand-editing hunks - GUARDRAILS 69 is what hand-editing costs.

## Reference patches on the workspace `Vita3K/` (2026-11-13)

The workspace `Vita3K/` is pristine upstream (`d83c0bf6`, build via `<private>/tools/build_vita3k.sh`, which carries the C++23 shim). The
four patches tagged `reference` in `src/renderer/patches/series` (`calltrace`, `libc-rand`, `auto-press`, `adhoc-reuseaddr`) are rebased
onto it but applied only when an investigation needs them: `git -C Vita3K apply --whitespace=nowarn <project>/src/renderer/patches/<name>.patch`
(each applies alone to pristine `d83c0bf6`, checked 2026-11-13). Ad-hoc cross-play needs `adhoc-reuseaddr`. Rebuild and check the binary's mtime (GUARDRAILS 8).

