# Import inventory — the HLE work list (Gemini plan 1.6)

**Deliverable: `data/imports-eboot.csv`** (regenerate with
`python3 tools/analysis/vita_imports.py build/game/eboot.elf --csv data/imports-eboot.csv --check`).

This runs the same parse Vita3K's loader does (`kernel/src/load_self.cpp`): the
SCE module info is located from `e_entry`, its import table walked, and every NID
resolved against **three independent databases**, first hit winning so the CSV
stays stable:

| Source | NIDs | What only it has |
|---|---|---|
| Vita3K `nids.inc` | 7,360 | 14 of our imports (late-firmware `sceNp*`/`sceMp4*`/… names) |
| vitasdk `vita-headers/db/360/*.yml` (156 files) | 9,464 | 9 of our imports — the libc **variables** (`_Stdin`, `_Stdout`, `_Stderr`, `_Tolype`…) and libstdc++ **vtables** |
| SDK **stub libraries**, `$VITASDK/arm-vita-eabi/lib/lib*_stub*.a` → `<scratch>/nid-db/toolchain-stubs.json` | 8,949 | nothing new here, but a third opinion |

The stub libraries are read by a private tool (each stub object's
`.vitalink.fstubs.<Library>` section holds the library NID at +4 and the function
NID at +8). Comparing all three (private tooling):
**0 name disagreements** across the 565 NIDs that more than one source names, so
the databases cross-validate each other. No Ghidra needed, so Gemini plan 1.5
(Ghidra/scripted resolution) is only required for *code* analysis, not for the
inventory.

## Result

- **47 libraries, 607 imported function/variable symbols.**
- The CSV's `nid` column reaches the recompilation: `src/recompiler/emit_c.py` writes it as
  `GuestImport.nid` in `generated/guest_imports.h`, and the runtime prints it in the
  `W2048_TRACE_IMPORT_CALLS` line (`[nid=0x...]`, docs/notes/recompiler-runtime.md), so the two build
  traces can be diffed by NID without a CSV lookup.
- **19 NIDs unresolved (3.1%)**, and they are unresolved by **all three**
  sources: `SceNearUtil` 12, `SceMp4` 6, `SceGxm` 1 (`0x1AA394BA`, `0x1AE3EC1C`,
  `0x49A97D5F`, `0x69EE6FB3`, `0x76C4807C`, `0x8095FDEF`, `0x88540CEC`,
  `0x8FF68274`, `0x94E1305D`, `0x9B3F2DCE`, `0x9FB9277B`, `0xA412E9CA`,
  `0xA870587F`, `0xBF2BBE1F`, `0xCB91CEBC`, `0xD2871F1C`, `0xDDEB6C8C`,
  `0xE608000B`, `0xEFE299C9`). The SDK shipped with this toolchain has no stub for
  any of them either, so they are undocumented everywhere we can check; they are
  optional/NP features plus one `SceGxm` entry, and they will get names when the
  Phase 4 HLE runtime implements them. Gemini plan 1.6's "resolve later" is
  therefore closed as *not resolvable from available data*.
### How a variable import is resolved (found the hard way)

The nine variable imports are not stubs to intercept: the guest *reads* the slot as data
(`_Ctype` is a `const short *`, `_Stdout` is a `FILE *`, a vtable import is the vtable), so the
loader has to leave a usable address in it. Resolution has **two** halves and skipping the
second produces wrong *data* with correct *control flow*, which is the hardest kind of bug to
see:

1. write the address of a runtime-provided object into the slot (`dataimports.c`);
2. rewrite the *literals* in the loaded image that name the slot. The compiler caches such an
   address in a data word (`0x813f4064` held `0x813f4cbc`, the `_Touptab` slot), and the real
   loader's variable relocation is what fixes those up. Without it the guest takes the slot's
   *address*, indexes it as a table, and reads whatever the module format put there.

Symptom when both halves are missing: a locale-aware character classifier replaced characters
that should not have matched, so the game asked for `app0:P/P2/data.p/ar/` instead of
`app0:PSP2/data.psarc`, and an exception message printed as a row of pointer bytes. Evidence
that the fix is right: exactly one literal per variable (nine of each).

- The **9 variable imports** are named now (they were `nid_*` before): libc's
  `_Stdin`/`_Stdout`/`_Stderr`/`_Ctype`/`_Tolotab`/`_Touptab` and the
  `_ZTVSt12length_error`/`_ZTVSt11logic_error`/`_ZTVSt12out_of_range` vtables —
  i.e. exactly the "no function at address" rows in the Ghidra import step
  ([ghidra-types.md](ghidra-types.md)).

Top libraries by symbol count:

| Library | Symbols |
|---|---|
| SceGxm | 118 |
| SceLibc | 74 |
| SceLibKernel | 47 |
| SceNet | 36 |
| SceNgs | 34 |
| SceFios2 | 25 |
| SceCommonDialog | 24 |
| SceLibm | 22 |
| SceMp4 | 19 |
| SceThreadmgr | 16 |

Plus 37 smaller libraries (SceAppUtil, SceNetCtl, SceLibstdcxx, SceNearUtil,
SceCamera, SceNp*, SceVideodecUser, SceAudiodecUser, SceJpegEncUser, SceFiber,
SceAudio, SceIofilemgr, SceCodecEngineUser, SceMotion, SceTouch, …).

The graphics + file-IO + audio + threading set is exactly what D11/D12 and the
Phase 4 HLE runtime must cover.

## Assumption checks turned into facts

- **A06 (expected imports: libc, fios2, ult + system libs): confirmed.** The
  bundled `sce_module/` trio is present, and the sysmodule set is the usual
  Sony runtime.
- **A28 (no runtime code generation): supported.** No
  `sceKernelAllocMemBlockForVM`-family imports; nothing in the inventory needs
  the D08 fallback interpreter for generated code (it is still needed for
  indirect branches, which is a separate question).
- **A29 (no extra modules loaded from the app): mostly confirmed.**
  `sceSysmoduleLoadModule` *is* imported, so the game does load system modules;
  they come from `vs0:sys/external/` (no `.suprx`/`.prx` strings in the eboot),
  i.e. not from the app directory. The modules still to account for are the
  decrypted system ones under `vs0:sys/external/` in the Vita3K firmware
  install; check the run log's module list before Phase 3 to size the recompile
  set.
- **A21/A23/A24 (library-scope assumptions):** now measurable per library from
  the CSV, e.g. how much of each library the game actually calls.
- **A07 (NID resolution without Ghidra):** 96.9% resolved straight from
  Vita3K's database; no patched loader was needed for this step.

## Module exports — what the bundled modules provide

Running the same tool on the decrypted modules shows the eboot's imports are
served almost entirely by the three bundled `sce_module/` PRXs (important for
Gemini D11 — recompile them rather than reimplement):

| Module | Module NID | Exports | Imports |
|---|---|---|---|
| `libc.suprx` (`SceLibc`) | `0xA81E8411` | `SceLibc` 269 f / 22 v, `SceLibm` 198 f, `SceLibstdcxx` 379 f / 566 v | 7 libs, 43 symbols (1 unresolved) |
| `libfios2.suprx` (`SceLibFios2`) | `0xB702658B` | `SceFios2` 149 f | 7 libs, 80 symbols |
| `libult.suprx` (`SceUlt`) | `0xCB8CD7AD` | `SceUlt` 53 f | 4 libs, 24 symbols |

So `SceLibc`/`SceLibm`/`SceLibstdcxx`/`SceFios2`/`SceUlt` imports in the eboot all
resolve inside the modules we already have; only the kernel/user system libraries
(`SceGxm`, `SceLibKernel`, `SceNet`, `SceNgs`, …) need HLE.

## Related

- Module info of the eboot: name `WO_Game`, type PRX, version 0x0101,
  module NID `0x5063D7C9`, `module_start` `0x812E38B8`, one export library with
  1 function + 2 variables (the module-info/process-param exports).
- The third program header (`0x6FFFFF01`, 0x3E00 bytes at file offset 0x531320)
  is Sony **`PT_SCE_VERSION`** — unloaded linker metadata, not a relocation table.
  It lists 727 stub-library names (`libSceCtrl_stub:`, `crt0_main_snc:`, …) whose
  **order matches this inventory exactly**, so it is a second, independent view of
  the import order — but its per-library counts differ from ours (727 entries
  against 598 function stubs + 9 variables), so it is not 1:1. Since the segment is
  never loaded it cannot affect the image; the details are in
  [relocations.md](relocations.md).

## Online-mode imports (online-33)

Answered only with `--online <IPv4>`; offline each still returns -1 (the image stub). Source `src/runtime/np.c` unless noted; ABI and semantics: hle-abi.md "NP ticket chain and online gates (online-33)".

| import (library) | online answer | first caller (01.04) |
|---|---|---|
| sceNpAuthCreateStartRequest (SceNpCommon) | id from 1, ticket built, callback queued | 0x813055bf |
| sceNpCheckCallback (SceNpManager) | delivers `cb(id, ticketLength, cbArg)` via hle_guest_call3 | 0x81305a56 |
| sceNpAuthGetTicket / GetTicketParam / GetEntitlementIdList / GetEntitlementById | ticket copy, param union, 0 entitlements | 0x81305c9a, 0x813051d0.., 0x813052e4 |
| sceNpAuthDestroyRequest / sceNpAuthTerm / sceNpTerm | 0 | 0x81305a28.. |
| sceNpBasicInit / Term / CheckCallback / GetFriendListEntryCount | 0 (count 0) | 0x8130572f, 0x81305a5a, 0x813057cb |
| sceHttpInit/Term, sceSslInit/Term | 0 (init-only; the game uses its own libcurl + CyaSSL) | 0x81258ea1, 0x81258e61 |
| sceNetTerm | 0 | 0x8130739d |
| sceNetCtlInetGetResult | 0, *err = 0 | 0x81258efa, 0x813074a1 |
| sceNetCtlInetGetInfo (hle.c) | per-code SceNetCtlInfo (IP, mask, DNS, MAC, link ...) | 0x81013269, 0x81306be5.. |
| sceNetCtlCheckCallback (hle.c) | IPOBTAINED once per inet callback | not called by the game so far |
| sceKernelGetOpenPsId (SceLibKernel) | 16 bytes from the user name | not reached yet |
| sceNetCheckDialogGetResult (hle.c) | mode 3: psnModeSucceeded 1 | 0x813072db path |

## Resolver, epoll, errno, RTC (online-35)

Source `src/runtime/net.c` (np.c for the NpManager flags); ABI and semantics: hle-abi.md "Resolver, epoll, libc errno, RTC ticks (online-35)".

| import (library) | answer | first caller (01.04) |
|---|---|---|
| _sceLibcErrnoLoc (SceLibc) | per-thread cell `tls + 0x10000 - 8` | 0x813184cf (live, boot) |
| sceRtcGetCurrentTick / sceRtcSetTick (SceRtcUser) | u64 tick (online host clock, offline fixed epoch + guest clock) / SceDateTime | 0x81318443 / 0x8131851d (live, boot) |
| sceNetResolverCreate / Destroy / GetError (SceNet) | id from 0x7000 / 0 / last result | 0x8131837x (libcurl), 0x8138e712 (rt_socket): not reached live |
| sceNetResolverStartNtoa | online: every name -> the `--online` address; offline: 0x804101E1 | same |
| sceNetResolverStartAton | online 0x804101E6 (ENOHOST), offline 0x804101E1 | 0x81306578 (not reached live) |
| sceNetEpollCreate / Control / Wait / Destroy | poll() over net.c sockets, non-blocking guest sleeps | 0x8138e7b0 (rt_socket), 0x81317e90 (libcurl): not reached live |
| sceNpManagerGetChatRestrictionFlag / GetContentRatingFlag (SceNpManager) | online: 0 / (0, 21); offline -1 | 0x81247b47 / 0x81247b93 (live, after the ticket) |

