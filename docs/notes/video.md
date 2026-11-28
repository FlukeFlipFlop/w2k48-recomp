# Video: the intro movie

Status: the demuxer, the audio decoder and the codec-memory API are implemented and run; the
player's own threads do not yet decode a frame. This note records what was measured, what the
guest's player actually asks of each library, and the check that is next.

## Who plays the movie

There is no `SceAvPlayer` in this title. The movie is played by the game's **own** module, recompiled
guest code at `0x81347000-0x81349200` (about 2.5 KB), which drives three system libraries:

| Library | Imports | What the player does with it |
|---|---|---|
| `SceMp4` | 19 (5 NIDs unknown) | open file, stream info, enable stream, next unit, release, close |
| `SceVideodec`/`SceAvcdec` | 9 | H.264: query sizes, create decoder, decode one AU into a guest picture |
| `SceAudiodec` | 8 | AAC: context size, create decoder, decode one AU into guest PCM |
| `SceCodecEngine` | 4 | the unmap-memory blocks both decoders allocate their contexts from |

The player creates four threads of its own, and their entries are worth writing down because they
are what a thread report names:

| Thread name | Entry |
|---|---|
| `avPlayer Demux` | `0x81344ba5` -> `0x813446c0` |
| `avPlayer VideoDec` | `0x8134a2b5` -> `0x81349dc0` |
| `avPlayer AudioDec` | `0x8134a2a1` -> `0x81349dc0` |
| `VideoAudio` (frontend) | `0x8125c69e` |

### Decompiled Player Subroutines

- **`0x8125c69e` (`VideoAudio` loop)**:
  ```c
  void VideoAudio_Thread(VideoAudioContext* ctx) {
      while (ctx->running == 1) { /* *(ctx + 0xcc) == 1 */
          void* pcm_buf = NULL;
          int ok = VideoAudio_FetchBuffer(ctx->stream, &pcm_buf); /* 0x813445de */
          if (ok && ctx->mute == 0) {                             /* *(ctx + 0x100) == 0 */
              sceAudioOutOutput(ctx->port, pcm_buf);              /* 0x813f2940 (Port 1, 1024 frames) */
          } else {
              sceAudioOutOutput(ctx->port, ctx->silence_buf);     /* 0x813f2940 */
          }
      }
  }
  ```
- **`0x813445de` (`VideoAudio_FetchBuffer`)**:
  Checks if decoded AAC frames are available (`*(stream + 0x5c) > 0`). If present, calls `0x8134676a` / `0x8134747a` (AvSync status check) to verify audio timestamp alignment against master clock before handing the PCM buffer over.
- **`0x8134676a` / `0x8134747a` (AvSync Controller)**:
  Maintains A/V synchronization. Compares audio PTS against master clock (`0x813493e4`: `sceKernelGetProcessTimeWide() / 100`, which operates at 10 kHz; PTS / 9 scales 90 kHz PTS to 10 kHz). If drift between audio PTS and video presentation exceeds threshold, `0x8134747a` returns 0, causing `VideoAudio` to output silence buffers or sleep (`sceKernelDelayThread(8000)`), logging `"AvSync Reset performed"` and `"Waiting for both Audio & Video to end rendering for resync"`.
- **`0x8134a2b5` -> `0x81349dc0` (`avPlayer VideoDec`)**:
  Fetches H.264 access units demuxed by `0x813446c0`, passes `SceAvcdecAu` to `sceAvcdecDecode`, and stores output frames across 5 `VideoPlayer_PSP2` texture buffers (`0x9f255000`–`0x9f552000`).
- **`0x8134a2a1` -> `0x81349dc0` (`avPlayer AudioDec`)**:
  Fetches AAC access units, passes them to `0x81348508` -> `sceAudiodecDecode` to decode into 1024-sample stereo PCM.

`W2048_TRACE_THREAD=1` prints every thread create with its name, id, entry and stack size: a name in
a report without an entry is a name nothing can be looked up by.

The movie the game opens is `data/Videos/intro.mp4` (99.5 s, H.264 960x544 29.97 fps plus AAC-LC
48 kHz stereo) - not the `introAS.mp4` that sits beside it.

## What each library must answer

### `SceMp4` (implemented, `src/runtime/video.c`)

No public header exists anywhere (Vita3K loads Sony's own `libscemp4.suprx` as guest code and its
`SceMp4.cpp` is entirely UNIMPLEMENTED), so the structures are read off the guest's own call sites:

- `sceMp4OpenFile(path, ...)` returns a **handle**, not a status (`0x81347ebe`).
- `sceMp4StartFileStreaming(handle, out)` writes the **stream count** to `out[0]`.
- `sceMp4GetStreamInfo(handle, index, buf)`: `buf+0` is the stream type (0 audio, 1 video), `buf+4`
  the codec (audio 1 = AAC, video 2 = H.264); a caller rejects anything else
  (`0x81347f6c`). The audio path copies `buf+8` (rate), `buf+0xc` (channels), `buf+0x10`/`buf+0x14`
  (u16), `buf+0x18`/`buf+0x1c` (u8) and `buf+0x20` into its descriptor; the video path reads
  `buf+0x38`, `buf+0x4c` (u16 frame-rate numerator) and continues at `0x8134805e`.
- **Stream order matters.** The player numbers the streams it is told about and then creates a
  decoder per number, assuming video first: `0x81348310` only accepts a descriptor whose kind is 2
  (video) before it opens the **AAC** decoder, which is only coherent if the player's index 0 is the
  video track. The demuxer therefore hands out video streams first and audio after, whatever order
  the container's packets are in.
- A unit record is read by `0x81348132` with the unit pointer the player keeps at `self+0x28`:
  `+0x08` size, `+0x10` PTS (u64), `+0x18` DTS (u64), `+0x28` ES data pointer, `+0x2c` stream index
  (byte), `+0x30` keyframe (byte). "A unit is present" is the data *pointer* being non-zero, so the
  data pointer must be a real guest allocation; `sceMp4ReleaseBuffer` frees it. An earlier draft of
  this note had size at `+0x04` and a separate "present" flag at `+0x2c`, and the player read a zero
  size.
- The return value names three branches, and the player's own log strings say which
  (`0x814fd490` "Looping back to start of the file", `0x814fd4cc` "SKIP DATA", `0x814fd528` " End of
  Stream reached "): `0` = a unit was written, `>0` = rewind (or, with no loop, drop this unit and
  carry on), `<0` = end of stream. Answering "success, no unit" is a demux loop that never finishes.

### `SceVideodec`/`SceAvcdec` (implemented, `src/runtime/video.c`)

`vita-headers`' `psp2/videodec.h` is the contract; Vita3K's `SceVideodecUser.cpp` and
`codec/src/h264.cpp` are the reference for the pixel layouts. `sceAvcdecDecode` takes one access
unit and at most one picture (the console has a one-picture latency, as does libavcodec's
send/receive pair). YUV420 is written as `0x20` packed (interleaved U/V) or `0x10` planar; Y rows go
at the picture's own pitch.

The two `QueryMemSize` answers are deliberately generous fixed sizes (2 MB/2 MB/1 MB/1 MB and
1 MB/1 MB): the decoder's state is host memory here, so the guest's block only has to hold what the
guest itself writes into it. Those are the numbers this runtime has answered since before the
decoder existed, and the committed host tests pin them.

### `SceAudiodec` (implemented, `src/runtime/audiodec.c`)

The contract is `vita-headers` psp2/audiodec.h: a 0x28-byte `SceAudiodecCtrl`, the info union, the
`0x807Fxxxx` error codes. `sceAudiodecGetContextSize(&ctrl, SCE_AUDIODEC_TYPE_AAC)` answers
**0x18000** (Vita3K publishes the same number, and the guest's own block arithmetic - round up to a
1 MB-aligned block - matches it). The ES the player passes is one raw AAC access unit with no length
of its own, so an AAC *parser* says where the unit ends, and the AudioSpecificConfig libavcodec needs
is synthesised from the info the player filled in.

A caution about that info: the player builds `SceAudiodecInfoAac` from fields of a descriptor, and at
run time the values it produced were `1 Hz, 30000 channels` - the *video* stream's numbers. The
decoder therefore validates the info and, when it is not a rate/channel pair at all, opens the
stream the demuxer itself reports (`video_audio_params`), logging the disagreement. The guest's copy
is a copy; the demuxer is the authority on what the file holds.

### `SceCodecEngine` (implemented, `src/runtime/video.c`)

`sceCodecEngineOpenUnmapMemBlock(base, size)` -> uid,
`sceCodecEngineAllocMemoryFromUnmapMemBlock(uid, size, alignment)` -> a vaddr inside that block,
free/close. Vita3K answers the allocation with a fabricated `0xDEADBEAF + n`, which is enough there
because its decoders keep their state on the host; here the same is true, but a guest that wrote its
context would fault, so this hands back a real aligned address inside the block the guest itself
opened. The block is guest RAM already: there is nothing to unmap.

## What the run does now

With the runtime as it stands, a 420M-block run of the boot shows the whole movie being demuxed
correctly:

```
video: open 0x00000001 "data/Videos/intro.mp4": 2 stream(s), video 0, audio 1
video: start streaming 1 -> 2 stream(s)
video: stream 0: video 960x544 30000/1001 fps codec 27
video: stream 1: audio 48000 Hz 2 ch codec 86018
audiodec: GetContextSize(AAC) -> 0x18000
audiodec: create -> handle 0x71, 48000 Hz 2 ch, adts 0, sbr 0, es max 0x600, pcm max 0x1000
video: stream 0 enabled
video: GetNextUnit: unit stream 0 341 bytes pts 0 dts 0 key 1 -> 0x89210f20
...
video: GetNextUnit: end of stream
video           : 1 movie(s), 2 stream(s), 960x544, 7648 units, 0 AUs decoded into 0 picture(s)
```

7,648 units is the whole 99.5 s movie (about 2,850 video frames plus its AAC packets), so the
demuxer and the stream bookkeeping are right end to end.

The queue push that was the open question has since been answered: the player does hand units to its
decode threads and does call `sceAudiodecDecode` - 220 times in the current build - but the ES it
hands over is **zeroes**, and the demux stalls at 569 units with its ring buffer full. The reason is
that the copy from the pending unit into the ring slot, `vtable[0x28]` = `0x81348161` =
`sceMp4GetNextUnitData(handle, dst)`, is still a no-op in `src/runtime/video.c`. That function is
the next change; the measured state, the remaining order of work and the open questions are in the private notes.

## The `--skip-video` flag (disabled)

The CLI flag is disabled (ANOM-079): `W2048_SKIP_VIDEO=1` answers `sceMp4OpenFile` with failure and
hides the movie, but the guest still waits its full duration. Use the navigation harness, which skips
by pulsing Cross in boot_to_title.

## Instruments

| Switch | What it prints |
|---|---|
| `W2048_TRACE_VIDEO=1` | every `SceMp4`/`SceVideodec`/`SceCodecEngine` call with its arguments, the stream info exchanged, and the first 40 units |
| `W2048_TRACE_AUDIODEC=1` | every `SceAudiodec` call, the info it read, the AudioSpecificConfig it built, the PCM it produced |
| `W2048_TRACE_THREAD=1` | every thread create: name, id, entry, stack size |
| `W2048_TRACE_SYNC=1` | every heavyweight mutex/cond create, lock, unlock and wait, with the caller's link register |
| `--trace-threads` | the run report adds each waiting thread's object, its holder, where the holder took it, and the thread's last four blocks |

The last two exist because the movie path deadlocked twice and both times the answer was in the lock
sequence: a mutex locked by one library's export and unlocked by another's (GUARDRAILS 78).

## The intro movie green screen and black screen investigation (HLE mipCount wrapping)

During intro playback (`data/Videos/intro.mp4`), the renderer was showing a solid green screen instead of video.
Tracing the pipeline through `SceAvcdec` -> `SceVideodec` -> GXM texture upload revealed:
1. SceAvPlayer ring buffer textures are linear NV12/YUV420 textures (`SCE_GXM_TEXTURE_LINEAR`, format `SCE_GXM_TEXTURE_BASE_FORMAT_YUV420P2`), 960x544.
2. The game calls `sceGxmTextureInitLinear` with `mipCount = 0`.
3. Vita3K's HLE reference (`SceGxm.cpp:1493`) computes `texture->mip_count = std::min<std::uint32_t>(15, mipCount - 1)`. For `mipCount = 0`, unsigned subtraction wraps to `0xFFFFFFFF`, which clamps to `15` (`0xF`). Vita3K's renderer (`cache.cpp:388`) checks `gxm_texture.mip_count == 0xF && texture_type == SCE_GXM_TEXTURE_LINEAR` to take the unpadded path (`layout_width = width, layout_height = height`).
4. Our HLE runtime in `src/runtime/gxm.c` previously special-cased `mip_count == 0` to `0` (`t->mip_count = mip_count > 0 ? ... : 0`). Because `0 != 0xF`, `cache.cpp` treated the texture as mipmapped and rounded 960x544 up to powers of two (`1024x1024`).
5. In `Vita3K/vita3k/renderer/src/texture/yuv.cpp`, the chroma (UV) plane offset was computed as `src + layout_width * layout_height` (i.e. `src + 1024 * 1024 = src + 1,048,576`). Because the allocated 960x544 NV12 buffer is only 783,360 bytes, this read past the buffer into zeroed guest memory ($U=0, V=0$). Combined with standard video black luma ($Y \approx 16$) during the opening frames of `intro.mp4`, $(Y=16, U=0, V=0)$ mathematically converts to flat green $(R=0, G=135, B=0)$.
6. Measurements confirmed that:
   - `sceMp4GetNextUnitData` feeds non-zero H.264 access units into `sceAvcdecDecode`.
   - The decoder decodes them into pictures 1–5 at `0x9f255000`, `0x9f314400`, `0x9f3d3800`, `0x9f492c00`, `0x9f552000` (pitch 960, packed type 0x20).
   - The opening decoded frames legitimately have $Y \in [14, 16], UV = 128$ (standard legal black).
   - At draw time, texture `0x82787e54` samples `data_addr = 0x9f255000` (flat black $Y \in [14, 16], UV = 128$).
   - The boot navigation recipe previously pulsed Cross repeatedly to skip screens, skipping the intro movie during its initial black frames.

The fix:
- `src/runtime/gxm.c`: corrected `init_texture_guest` and `gxm_texture_set_mip_count` to wrap `mip_count = 0` to `0xF` (`(mip_count - 1u) < 15u ? (mip_count - 1u) : 15u`), exactly matching Vita3K's HLE.
- Reverted all changes to `Vita3K/vita3k/renderer/src/texture/cache.cpp` and `yuv.cpp`, preserving Vita3K as an unmodified behavioral reference.
- Playback stall resolution (`src/runtime/video.c`):
  - In `eboot.elf`, `0x81347228` divides PTS by 90 to convert 90 kHz ticks to milliseconds, and `0x813493fc` divides PTS by 9 to convert 90 kHz ticks to 10 kHz player clock units. `SceMp4` access units require PTS/DTS timestamps scaled to 90 kHz (`AVRational{1, 90000}`).
  - Rescaled packet PTS and DTS in `mp4_next_unit` using `av_rescale_q(pts, stream->time_base, (AVRational){1, 90000})`, and set `decoder->context->pkt_timebase = (AVRational){1, 90000}`.
  - Corrected 64-bit word ordering across ARM little-endian conventions:
    - `SceMp4` unit records: `unit + 0x10` is lower 32 bits, `unit + 0x14` is upper 32 bits.
    - `SceAvcdecAu`: `au + 0x00` is upper 32 bits, `au + 0x04` is lower 32 bits (and DTS at `+0x08` upper, `+0x0c` lower).
    - `SceAvcdecPicture`: `picture + 0x44 + 0x18` is upper 32 bits, `picture + 0x44 + 0x1c` is lower 32 bits.
  - Confirmed active video playback: pictures 1..39+ decode and rotate across all 5 `VideoPlayer_PSP2` GXM textures (`0x9f255000`–`0x9f552000`). Frame dump measurements (`intro_movie_300.frame1476.png`) verify 100% non-black pixels with mean RGB (147.2, 134.7, 113.1) and max (255, 253, 254).
  - Fixed scheduler lifetime idle freeze (`src/runtime/thread.c`): `guest_threads_idle()` previously used a static lifetime counter (`static u32 idles`), hitting 100,000 idle passes and exiting after ~73 s (8,285 frames) with `"stopped: no thread can run any more"`. Converted to `consecutive_idles` (reset upon any thread scheduling or CPU retention) and ensured realtime mode never aborts on idle while threads have pending future deadlines.
  - Full playback verification (`tools/navigation/segments/boot_to_title_testing_movie.py`): verified the complete 99.53 s intro video (2,983 video pictures) running all 14,492 frames from start to finish, passing automated statistical checkpoints at beginning (`frame 1474`, mean lum 135.74, std 55.38), middle (`frame 2554`, mean lum 132.71, std 52.32), late (`frame 3634`, mean lum 106.98, std 54.20), and successfully transitioning to `TitleScreen` (`frame 14492`, mean lum 249.68, std 22.99) with 0 dropped audio buffers. Fails fast if movie was skipped (e.g. via `--skip-video`).
- Container demux interleaving and AvSync jitter resolution (`src/runtime/video.c`, `src/runtime/hle.c`):
  - `intro.mp4` clusters packets into bursts of 10 video packets followed by 16 audio packets. When the guest demuxer received 10 video units in sequence, its video AU FIFO filled up and blocked in `FUN_81348fac` (`sceKernelWaitCond`), preventing audio packets from being fetched.
  - Audio queue starvation caused `VideoAudio_Thread` to emit silence buffers (`ctx->silence_buf`), which in turn caused AvSync drift in `FUN_81349476` and held back video picture presentation for 133 ms every 10 pictures (~21.4 fps stutter).
  - Resolution:
    1. `Mp4File` in `src/runtime/video.c` now buffers packets in a prefetch queue (`MP4_PREFETCH_MAX = 64`) and pops packets ordered by DTS (`dts_90k`). This smoothly interleaves video and audio units (~1 video : ~1.5 audio) regardless of MP4 muxer cluster sizes.
    2. `src/runtime/hle.c`: implemented cumulative cadence pacing without drift, yielding on silent buffer underruns without distorting audio PTS.
    3. `src/renderer/src/port_live.cpp`: added media picture stall telemetry (`[media-stall]`) and per-interval stats (`media: pics=... (+delta), audio=... (+loud, +silent)`).
    4. Acceptance test `tools/navigation/segments/boot_to_title_testing_movie.py` passed all 13,492 frames through `TitleScreen` with 0 heavy stalls and 0 media picture stalls at a solid 120.1 fps.

## The ffmpeg-core libraries and the link (2026-11-25)

The decoder is Vita3K's prebuilt ffmpeg-core (FFmpeg 7.1: libavcodec 61.19.101), fetched by
`tools/fetch_deps.sh` and pinned in `data/deps.sha256` (sha256 bb935f11..., built 2026-10-31).
The zip this tree used before (0b47cc50..., built 2026-09-12) has the same versions, configure flags and
file list; the release asset at the same tag was rebuilt. Verified: the 10600-frame presented-hash run
(boot and intro movie, `tools/perf_bench.sh framehash`) is identical between the two.

The 2026-10-31 build was made with GCC 15.2 and carries `push sym@GOTPCRELX`; GNU ld 2.42 (Ubuntu 24.04)
relaxes it into `addr32 call sym`, a call into `ff_aac_scalefactor_code`'s data, and the first
`sceMp4OpenFile` dies (SIGTRAP, `Unhandled access`). `FFMPEG_LINK` carries `-Wl,--no-relax` for that
reason (layer: our build; verified with objdump - no `addr32 call ff_*` in either binary - and by the hash
run). A change of link flags does not make the binary out of date: remove it to relink.

## Sources

- `vita-headers/include/psp2/videodec.h`, `psp2/audiodec.h` - the two contracts that are public.
- `Vita3K/vita3k/modules/SceVideodec/SceVideodecUser.cpp`, `SceAudiodec/SceAudiodecUser.cpp`,
  `codec/src/h264.cpp`, `codec/src/aac.cpp` - behaviour reference. `SceMp4.cpp` is all UNIMPLEMENTED
  and `sceVideodecQueryMemSize` answers a fabricated 53, so neither is usable as a contract.
- `nativ/dump/decrypted/PCSA00015/recomp/game.c` - Project Nativ's stub table names every one of
  these imports; it answers all of them with failure, so it never played this movie either.
- The guest's own disassembly (`build/game/eboot.elf`, `llvm-objdump-18 -d
  --triple=thumbv7-linux-gnueabihf`) - every structure offset above names the instruction that reads
  it.
- The earlier survey of what the movie path needs is in the private notes.

## The 30 fps present lock follows the intro, not "a file is open" (ANOM-081, task-63)

- The guest does close the intro on a Cross skip (`sceMp4CloseFile`, traced: `video: close 1` at the skip frame). The
  file that held races at 30 fps was the in-race billboard movie `data/Videos/bb2048.mp4` (768x512, video only, no audio
  stream), opened when the race loads and decoded for the whole race.
- `video_is_playing()` (any open file) is still used by the renderer; the present-mode override in
  `gxm_display_queue_add_entry` now uses `video_is_lockstep()`: an open movie that carries an audio stream (the intro),
  because the lock exists to keep picture decoding in step with the audio PTS. Races run at 60 fps with the billboard
  playing; the full intro still locksteps at ~32.9 fps (recipe_boot_to_title_testing_movie passes).
- Vita3K has no SceMp4 implementation (`SceMp4.cpp` is all `UNIMPLEMENTED()`), and no present-rate override.
