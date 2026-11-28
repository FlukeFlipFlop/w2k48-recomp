# Audio: the sceAudioOut contract, the NGS engine and the host device

What the game does with sound, what the runtime does with it, and what is still missing. The guest
now produces **real PCM** - the engine that mixes it (`SceNgs`) is implemented in the runtime, and
the device that plays it is an extensible backend layer. DECISIONS D66 (the engine), D67 (the
device) and D68 (the SceAudio ports).

## 1. The two halves

```
guest sound engine (SceNgs imports)
    voices -> patches -> master buss --(sceNgsVoiceGetStateData)--> guest audio thread
                                                                        |
                                        sceAudioOutOutput(port, pcm)    v
                                              src/runtime/hle.c  (ports, volume, drain time)
                                                                        |
                                              src/runtime/audio_device.c  (queue, pump thread,
                                                                              latency budget)
                                                                        |
                                    alsa | pulse | sdl | wasapi | coreaudio | null
```

`SceNgs` *produces* the samples, `SceAudioOut` *plays* them. They fail differently and are worth
keeping separate: "0 non-silent buffers" is the producer, "buffers submitted, none played" is the
device.

## 2. `SceAudioOut` (vita-headers `psp2/audioout.h`, `psp2common/audioout.h`; Vita3K `SceAudio.cpp`)

| call | signature | notes |
|---|---|---|
| `sceAudioOutOpenPort` | `(type, len, freq, mode)` -> port handle | `type` MAIN 0 / BGM 1 / VOICE 2; `len` is **frames**, `SCE_AUDIO_MIN_LEN` 64 .. `SCE_AUDIO_MAX_LEN` 65472 in multiples of 64; MAIN must be 48,000 Hz; `mode` 0 = mono, 1 = stereo; samples are interleaved s16 |
| `sceAudioOutOutput` | `(port, const void *buf)` -> 0 | **there is no length argument**: the length is the port's. Blocks until the buffer is accepted. `NULL` waits for the queue to finish |
| `sceAudioOutSetVolume` | `(port, ch, int *vol)` | Q15, left then right, both words read even for a mono port; `ch` is `L_CH 1 | R_CH 2` |
| `sceAudioOutReleasePort` | `(port)` | releases the slot |
| `sceAudioOutGetAdopt` | `(type)` | 1 for MAIN/BGM/VOICE here (the reference emulator answers 1 for all three) |

Error codes are the SDK's own and were once invented here - the old port answered `0x80260001`
for "invalid port type" and `0x80260002` for "invalid sample rate". The real set is
`NOT_OPENED 0x80260001`, `BUSY 0x80260002`, `INVALID_PORT 0x80260003`, `INVALID_POINTER
0x80260004`, `PORT_FULL 0x80260005`, `INVALID_SIZE 0x80260006`, `INVALID_FORMAT 0x80260007`,
`INVALID_SAMPLE_FREQ 0x80260008`, `INVALID_VOLUME 0x80260009`, `INVALID_PORT_TYPE 0x8026000A`.

Ports are the guest's side of the platform contract: sixteen slots in `hle.c` (more than FW 3.60's
eight MAIN + one BGM + one VOICE), each with its own length, rate, channel count and Q15 volume.
The **device** is the machine's: it follows the first port's rate and plays stereo, and a port
opened at another rate or channel count is converted on the way in.

The drain time is guest time, not wall time: `sceAudioOutOutput` spends `len / freq` of the guest
clock, which is what the hardware spends. That is why an unimplemented-but-returning output turned
the game's audio thread into a spin loop (ANOM-034) and why the length being read from the *pointer*
gave 660 s per buffer (the pointer `0x890e72dc` truncated into a sample count).

## 3. `SceNgs`: the engine (`src/runtime/ngs.c`)

The console's NGS runs on the audio DSP (the codec engine), so there is no ARM code to recompile:
a game that wants sound needs a host implementation of what the DSP does. This one is a port of
Project Nativ's `runtime/audio/ngs.c` - the same engine, developed against this title's data -
adapted to this runtime's flat guest memory, its import ABI and its growing object tables.

**What it implements.** A system (granularity and system rate from `SceNgsSystemInitParams`), racks
of voices built from a voice definition, patches routing one voice's output into another's input
through a 2x2 gain matrix, per-module parameter blocks found by their descriptor ids, and
`sceNgsSystemUpdate` rendering one granule: every playing voice's player reads its buffers, the
sample-rate converter brings it to the system rate, the voice's module chain runs, and the result
is routed into the buses. The master buss's accumulator *is* the output - `sceNgsVoiceGetStateData`
on a master voice copies the s16 granule out, which is exactly what the game's fill callback does.

| piece | where |
|---|---|
| voice definitions (`MasterBuss`, `Scream`, `ScreamAtrac9`, `ReverbBuss`, `CompressorBuss`, `CompressorSideChainBuss`, `SimpleVoice`) | `defn()` - a 16-byte guest record whose first word is the kind |
| handles | guest addresses of small records; the state behind them is host-side and grows with the rack (`voice_new`, `patches`) |
| player (PCM and ADPCM), ATRAC9 player | `render_player`, `fetch_pcm`, `fetch_adpcm`, `render_at9`, `fetch_at9` |
| resampler | `rs_init`/`rs_read`: 16-tap Kaiser-windowed sinc, five cutoff bands for pitched-up voices |
| modules after the player | `voice_stages`: envelope (0x5CE3), distortion (0x5CE2, dry only), equalizer (0x5CEC), filter (0x5CE4) |
| reverb bus | `reverb_settings`/`reverb_run`: Freeverb-style combs + allpasses + early reflections, from the I3DL2 parameter block (0x5CE7) |
| master limiter | `master_limit`: -1 dBFS ceiling, 1 ms look-ahead inside the granule, fast attack, 80 ms release |
| callbacks | `player_event`, `voice_finished`, delivered from `SystemUpdate` through `hle_guest_call_sync` |
| ATRAC9 decode | `libatrac9` (MIT, vendored unmodified, `third_party/libatrac9`) |

**Guest layouts are the SDK's, not the implementation's** (`SceNgsPlayerParams`,
`SceNgsAT9Params`, `SceNgsPlayerStates`, `SceNgsVoiceInfo`, `SceNgsPatchSetupInfo`,
`SceNgsCallbackInfo`, `SceNgsAT9SkipBufferInfo`). One difference from the nativ source was found
this way and fixed: the player's start-buffer byte is `nStartBuffer` at **+81** (the SDK's
`pcm_player.h`); nativ read +80, which is `reserved`, so a game that asked a voice to start at a
buffer other than its first silently got buffer 0.

**Threading and re-entry.** The engine is under a mutex, but this runtime's guest threads are
cooperative coroutines on one host thread, so there is no scheduler interaction: the mixing is not
given a run slot, and the guest callbacks run on the thread that called `SystemUpdate`, as on the
console. A callback that itself calls NGS re-enters (the lock is released before delivery).

**What it does not model:** the compressor's dynamics (a pass-through), distortion's wet path, the
pauser's ramps, the side-chain compressor's gain reduction, and the modules this game never builds
(pitch shift, delay, generator). Each is noted at the point in the source where it would go.

## 4. The host device (`src/runtime/audio_device.c` + `audio_backend_*.c`)

A backend is a name and three calls:

```c
typedef struct AudioBackend {
    const char* name;
    int (*open)(uint32_t rate);                             /* stereo s16 */
    int (*write)(const int16_t* frames, uint32_t count);    /* blocks while the device is full */
    void (*close)(void);
} AudioBackend;
```

| backend | how | state |
|---|---|---|
| `alsa` | `libasound.so.2` via `dlopen`; `snd_pcm_writei` blocks | verified here: paced 0.5 s tone in 0.50 s, 0 dropped, 10 ms queue |
| `pulse` | `libpulse-simple.so.0` via `dlopen`; `pa_simple_write` blocks | verified here, same numbers |
| `sdl` | the renderer port's SDL3 stream (`W2048_HAVE_LIVE`); the write blocks on SDL's queue depth | live builds only |
| `wasapi` | Windows shared-mode `IAudioClient`; blocks while the endpoint buffer is full | written against the SDK, **not verified on this machine** |
| `coreaudio` | macOS `AudioQueue` with a free-buffer wait | written against the SDK, **not verified on this machine** |
| `null` | counts and discards | the default for a plain build and what the host tests run against |

Selection: `--audio-backend NAME` (env alias `W2048_AUDIO_BACKEND`; the flag wins), `auto` by default: try `alsa, pulse, sdl, wasapi, coreaudio`
in order and fall back to `null`. A name that is not built into the binary is fatal at startup (the built names are listed).
`null` by name is always the paced sink (below); the unpaced one is internal (`null-unpaced`, used by `test_audio.c`). `W2048_AUDIO=0` keeps the device shut; `W2048_AUDIO=1` forces it
open in a plain (unpaced) build, where it is off by default because the run is not in real time.
`--audio-device NAME` (env alias `W2048_AUDIO_DEVICE`) names an ALSA PCM (`aplay -L`) or a PulseAudio sink (`pactl list short sinks`); sdl, wasapi, coreaudio and null ignore it with one warning.

**The queue, its cushion and its budget.** Instead of multiplexing multiple audio ports into a single shared ring, `audio_device.c` provides per-port ring buffers (`AudioPortState ports[AUDIO_PORT_MAX]`, 32,768 stereo frames each, ~682 ms @ 48 kHz) with per-port rate/channel converters. The host pump thread takes up to 1,024 frames at a time (~21.3 ms @ 48 kHz) and sums active, non-empty ports with saturation clipping into the host backend. This prevents multi-port interleaving artefacts where Port 0 (NGS silence) and Port 1 (movie AAC audio) previously took turns appending to one queue, causing 10.6 ms silence slices at 50 Hz and pushing ALSA into overflow with thousands of dropped buffers.

In live realtime mode (`guest_time_is_realtime()`), `sceAudioOutOutput` paces each port against its own queue depth (`W2048_AUDIO_TARGET_MS`, default 60 ms) via `audio_device_port_queue_ms(handle)`. When the port queue is below the target cushion, it returns immediately so the guest audio thread can produce granules and catch up without starving the host backend; once the cushion is satisfied, it yields the CPU to the game and render threads. Measured in live play: 60-74 ms steady cushion, 0 dropped buffers, 0 underruns across 14,492+ frames of continuous video and game audio.


**ALSA underrun count is not an audible-stutter count (2026-11-22, task-106).**
`recipe_attract_loop` to frame 15000 (~250 s) on 4 cores: 55 underruns threads off, 48 threaded; menus-only runs 28 / 25,
with only 3-5 slow frames, so they are not frame-pacing starvation. The user heard no stutter on the Steam Deck with the
threaded kit the same day. Unverified hypothesis: idle-device EPIPE recoveries (the device runs dry while the guest
sends silence or drops buffers; ~40k of ~61k guest buffers dropped). Missing to tell: a timestamp per underrun (frame,
queue depth, idle time) and the HLE `audio_out_underruns` counter in the exit summary (it has no print today).

### The null sink (`--audio-backend null`, online-52 / online-57, 2026-11-24)

`--audio-backend null` selects the `null` backend in its **paced** mode (`audio_device.c` `pick_backend()`,
`audio_backend_null.c`): nothing is played, but `write` keeps a device clock (the instant the frames written so far would have been
played, restarted after an underrun) and sleeps until that instant minus 60 ms (the lead the ALSA buffer allows). The ring queues,
the `sceAudioOutOutput` cushion pacing (`W2048_AUDIO_TARGET_MS`) and the drop budget therefore behave as with a real device; an
unpaced null drains at once and lets the guest's audio thread run ahead of real time (GUARDRAILS 52). Picking `null` by name never
gives the unpaced sink (online-57; before, only `--audio-null` did). With the backend on `auto`, a live build with `W2048_LIVE_WINDOW`
unset or 0 (a headless live run; a headless instance next to a windowed one must not open a second stream) uses the paced null, a
windowed run plays. `--audio-null` and `W2048_AUDIO_NULL` were removed in online-57. The plain (non-live) build keeps its unpaced null default.
`tools/online/hold4.sh` gives instances 2-4 `--audio-backend null` and leaves the host on the real device.

Verification (30 s attract run each, `W2048_TRACE_AUDIO=1 W2048_TRACE_FPS=1`; A windowed
default, B windowed + the paced null (then `W2048_AUDIO_NULL=1`), C headless live):
- Routing (`pactl list sink-inputs` at 20 s): A has one `PipeWire ALSA [w2048-recomp-live]` sink input; B and C have none. The log's
  first audio line says `alsa` for A and `null` for B and C.
- Pacing: the guest-visible frame rate is the check, because the audio thread blocks the guest. A and B match frame for frame:
  60.0 fps from frame 121 to 721 in both, the same drop to 41.3 / 41.2 fps at frame 781 (the game's own switch to 30 fps) and 30.0 fps
  after it; stutter lines 9 vs 6 (both within the noise of a 30 s run). C (headless, no window, no present sync) runs 58-59 fps; its
  own pacing differs from a windowed run for reasons other than audio (no present wait: `present` 13 ms in its fps lines). The audio
  trace has no timestamps and stops after 512 buffers, so the per-buffer period itself was not measured; "same period" rests on the
  frame rate and on all 512 traced outputs being consumed in the same wall time. A timestamped period trace would close that
  (GUARDRAILS-style invariant: not added).

## 5. Verification

**Host tests** (`make test`):

- `src/runtime/tests/test_ngs.c` - system sizing, a 600-voice rack (the table grows; a fixed one refused an id),
  a mono 48 kHz player patched into a master buss with the output **sample-exact** at the master's
  state data, the player's `SceNgsPlayerStates`, `VoiceGetInfo`, key-off, `AT9GetSectionDetails`
  against the "skips plus request equal the returned range" invariant, and a stale handle.
- `src/runtime/tests/test_audio.c` - backend selection and fallback, mono to stereo and 24 kHz to 48 kHz
  conversion read back through the device's own capture (`W2048_AUDIO_TEST_CAPTURE=1`), the Q15
  port volume, every SceAudio refusal, a full port table, and the latency budget's drop counter
  (`W2048_AUDIO_TEST_STALL_US`).
- `src/runtime/tests/test_libc.c` - the five voice-definition getters answer a non-null, distinct definition;
  the SceAudio port's error code for a wrong MAIN rate.

**Runs** (400M blocks, `W2048_TRACE_AUDIO=1 W2048_NGS_WAV_DIR=<dir>`):

```
audio out       : 1 port, 2323 buffers (4757504 bytes), 1543 non-silent, peak 12542, 48000 Hz 2ch granularity 512
audio device    : alsa, 48000 Hz stereo, 1327 buffers played (14.03 s) ... (live headless: deterministic is 3x real time)
ngs             : 140 voices, 276 patches, 2323 granules rendered, 1543 with sound, peak 12542, 48000 Hz granularity 512
```

The WAV dump's `master1.wav` is 24.78 s of 48 kHz stereo at -22 dBFS RMS, peak 0.38 full scale, **0
samples over full scale before the limiter**, silent for the first ~8 s (the boot screens) and then
continuous (the title music, from a `ScreamAtrac9` voice: 790,016 source frames decoded, 16.46 s).
Not compared with the emulator's audio yet - see "What is missing".

## 6. Instruments

| switch | where | what it shows |
|---|---|---|
| `W2048_TRACE_AUDIO=1` | `hle.c` | each port open with its parameters and the device, the volume, and the first 512 buffers (address, frames, channels, peak, non-silent count) |
| the run report | `hle.c`, `ngs.c`, `audio_device.c` | ports and buffers; the device's backend, buffers played, seconds, dropped, deepest queue; the engine's voices, patches, granules and how many carried sound |
| `W2048_AUDIO=0/1` | `audio_device.c` | device off / on |
| `W2048_AUDIO_BACKEND`, `W2048_AUDIO_DEVICE` | `audio_device.c` | which backend, which PCM/sink |
| `W2048_AUDIO_LATENCY_MS` | `audio_device.c` | the drop budget (default 80) |
| `W2048_AUDIO_ALSA_LATENCY_US` | `audio_backend_alsa.c` | the ALSA device buffer (default 60 ms) |
| `W2048_AUDIO_TEST_CAPTURE=1` | `audio_device.c` | keep the converted frames so a test can read them (`audio_device_test_capture`) |
| `W2048_AUDIO_TEST_STALL_US` | `audio_backend_null.c` | make the null write take N us, to exercise the drop budget |
| `W2048_NGS_WAV_DIR=<dir>` | `ngs.c` | every master bus's granule (`master<i>.wav`, f32 before the clip), every player voice's output (`v<i>_out.wav`) and decoded source (`v<i>_src.wav`), `voices.log` with each play's parameters and the buffer events, and a per-voice report of the decoders' oddities |
| `W2048_NGS_DEBUG=1` | `ngs.c` | voices, players, bypasses and callbacks as they happen; `=2` also prints a bus's parameters on unlock |
| `W2048_NGS_AT9_LOG=1`, `W2048_NGS_VO_LOG=1/2` | `ngs.c` | ATRAC9 buffer swaps/ends and the dialogue voices' timeline (play/key-off/kill, first audible granule, `GetStateData` polls by caller) |
| `W2048_NGS_RESAMPLE=hold`, `W2048_NGS_LIMITER=0`, `W2048_NGS_NO_STAGES=1`, `W2048_NGS_REVERB_RAW=1`, `W2048_NGS_REVERB_UNBOUNDED=1` | `ngs.c` | the engine's own A/B knobs: nearest-sample resampling, hard clip instead of the limiter, the module chain off, the raw reverb bank, an unbounded reverb tail |

## 7. What is missing

1. **Comparing with the emulator.** Vita3K's NGS runs behind `ngs_enable`; a sample-level comparison
   of the same moment's master buss would be the same shape as D65's renderer differential and has
   not been done. The engine's own tuning (reverb levels, the limiter, the resampler) came from the
   ported source, not from a measurement against the reference.
2. **`SceAudiodec`.** The eboot imports `sceAudiodecInitLibrary`/`CreateDecoder`/`Decode` and the
   runtime still answers -1. The music reaches NGS as ATRAC9 packets in this title's flow (the
   `ScreamAtrac9` voice decodes them), so nothing is silent because of it - but if a code path
   decodes ATRAC9 *itself* first, it would get nothing. `libatrac9` is already in the tree if that
   turns out to matter.
3. **WASAPI and CoreAudio** are unverified (this machine is Linux). The first person to build on
   Windows or macOS should run `W2048_AUDIO_BACKEND=wasapi` / `=coreaudio` with a paced tone before
   believing them.
4. **Sample format.** The device is stereo s16 at the first port's rate. A BGM or voice port at
   another rate is resampled by a linear read; that is honest but not what the console does
   (a hardware sample-rate converter).
