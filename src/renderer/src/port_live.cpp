// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* The runtime's side of the renderer port: create a `port::Session` (guest region + Vulkan renderer
 * + frame host) and hand the runtime the region it owns.
 *
 * This file is C++ because the port is; everything the runtime sees is the C API in `gxm_live.h`.
 * The port maps its own 4 GiB guest region (`port::GuestMemory` -> `mem::init`), and the renderer's
 * `Ptr<T>`/`Address` accesses are offsets into *that* region - so a live run has to use it rather
 * than map a second one (a second region would be a different memory that looks the same). Hence
 * `w2048_live_region`: create the session first, then load the guest image at the address it gives.
 */

#include <port/live.h>

#include <port/commands.h>
#include <port/measure.h>
#include <port/renderer_port.h>
#include <display/state.h>
#include <mutex>
#include <port/nav_protocol.h>

#include <renderer/commands.h>
#include <renderer/frame_host.h>
#include <renderer/functions.h>
#include <renderer/types.h>
#include <renderer/gxm_types.h>
#include <renderer/state.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>
#include <mem/functions.h>
#include <mem/state.h>

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <port_trace.h>

#include <csignal>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <vector>
#include <filesystem>
#include <execinfo.h>
#include <dlfcn.h>
#include <pthread.h>
#include <cxxabi.h>
#include <unordered_set>
#include <unordered_map>
#include <map>
#include <unistd.h>
#include <atomic>
#include <thread>
#include <functional>
#include <condition_variable>
#include <memory>

#include <SDL3/SDL.h>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/base_sink.h>
#include <spawn.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include "../../runtime/corrupt.h"
#include "../../runtime/paths.h"
#include <util/log.h>
extern char **environ;

namespace port {
/* Defined in port_commands.cpp: timing of the presentation path, off unless W2048_TRACE_LIVE_TIME. */
bool live_time_active();
void live_time_clear();
void live_time_report(std::FILE *out);
} // namespace port

extern "C" {
void guest_clock_pause(void);
void guest_clock_resume(void);
unsigned memory_health(char *out, size_t size);
const char *w2048_guest_diag(uint32_t *pc, uint32_t *lr, const char **hle_name, uint32_t *tid, int *tstate);
void w2048_guest_dump_threads(void);
void profiler_set_race_active(int active);
void profiler_mark_host_thread(void);
double guest_take_vblank_wait_ms(void);
size_t tt_frame(unsigned frame, double total_ms, int slow, char *buf, size_t n);
size_t tt_interval(char *buf, size_t n);
uint64_t video_get_pictures_produced(void);
uint64_t video_get_units_handed_out(void);
int video_is_playing(void);
int video_is_eof(void);
uint64_t audiodec_get_units(void);
uint64_t audiodec_get_failures(void);
void hle_audio_out_stats(uint64_t* buffers, uint64_t* bytes, uint64_t* non_silent, int32_t* peak);
extern int g_tt_on;
int64_t hle_audio_out_lag_us(void);
int64_t hle_audio_out_lag_max_take(void);
uint64_t hle_audio_out_behind(uint64_t *run_max);
uint64_t hle_audio_out_underruns(void);
uint64_t ngs_update_count(void);
uint64_t ngs_update_inflight_us(void);
void ngs_update_stats(uint64_t *last_us, uint64_t *max_take_us, uint64_t *max_all_us, uint64_t *active, uint64_t *guards);
}

namespace {
void async_start();
void async_stop();
void async_watchdog_dump();
size_t async_tt_interval(char *buf, size_t n);
void async_tt_report(std::FILE *out);
}

/* Defined in the renderer's vulkan/renderer.cpp (vita3k-buffer-coherence.patch). */
extern std::atomic<unsigned> w2048_coherence_frame;
extern std::atomic<unsigned> w2048_coherence_test_frame;

namespace {
double g_frame_submit_ms = 0.0;
/* Release profile (runtime built with -DW2048_RELEASE=1, told to us by w2048_live_set_release before
 * w2048_live_start): the per-record SubmitScopeTimer below - two steady_clock reads a record, ~10k a
 * frame - is a pure instrument. Its only readers are the pacing log's `submit` field (and the `guest`
 * field derived from it) and W2048_TRACE_SUBMIT_SPIKES, so in release it runs only when one of those
 * is asked for. The reference profile (this flag unset) always times, exactly as before. */
bool g_release_profile = false;
bool g_submit_timer_on = true;
port::Session *session = nullptr;
/* The objects the stream's typed records ask for, and the tally a live run reports: a sink that
 * silently drops commands is the failure mode this whole path exists to avoid. */
port::Resources *resources = nullptr;
/* A live run's guest region *is* the memory every address names, so the executor's readability
 * question has one answer - unlike a capture, which carries only the pages it recorded. */
bool live_readable(void * /*context*/, std::uint32_t address) {
    return address < 0x100000000ull;
}

/* The two program states are per-stream, as in the replay tool: a draw needs both to have been seen. */
bool fragment_ready = false;
bool vertex_ready = false;

/* 1 once a program state has been prepared for the renderer. A draw submitted before that asks the
 * surface path to dereference a program that was never built. */
bool program_ready = false;

struct Tally {
    unsigned submitted = 0;
    unsigned bound_failed = 0;
    unsigned failed = 0;
    unsigned threw = 0;
    unsigned silent = 0;
    unsigned presented = 0;
    unsigned frames = 0;
    unsigned skipped = 0;
    unsigned no_program = 0;
} tally;

static const char *command_opcode_name(unsigned opcode) {
    switch (opcode) {
    case 0: return "CreateContext";
    case 1: return "CreateRenderTarget";
    case 2: return "MemoryMap";
    case 3: return "MemoryUnmap";
    case 4: return "Draw";
    case 5: return "TransferCopy";
    case 6: return "TransferDownscale";
    case 7: return "TransferFill";
    case 8: return "Nop";
    case 9: return "SetState";
    case 10: return "SetContext";
    case 11: return "SyncSurfaceData";
    case 12: return "MidSceneFlush";
    case 13: return "SignalSyncObject";
    case 14: return "WaitSyncObject";
    case 15: return "SignalNotification";
    case 16: return "SetScreenFilter";
    case 17: return "NewFrame";
    case 18: return "DestroyRenderTarget";
    case 19: return "DestroyContext";
    default: return "UnknownOpcode";
    }
}

static const char *gxm_state_name(int state_id) {
    switch (state_id) {
    case 0: return "RegionClip";
    case 1: return "Program";
    case 2: return "Viewport";
    case 3: return "DepthBias";
    case 4: return "DepthFunc";
    case 5: return "DepthWriteEnable";
    case 6: return "PolygonMode";
    case 7: return "PointLineWidth";
    case 8: return "StencilFunc";
    case 9: return "Texture";
    case 10: return "StencilRef";
    case 11: return "VertexStream";
    case 12: return "TwoSided";
    case 13: return "CullMode";
    case 14: return "UniformBuffer";
    case 15: return "FragmentProgramEnable";
    case 16: return "VisibilityBuffer";
    case 17: return "VisibilityIndex";
    default: return "UnknownState";
    }
}

/* `W2048_TRACE_RECORD_COST=1`: where a live run's wall time goes, per record *kind*, which is the
 * only way to answer "the frame is slow" without guessing: a race frame is ~2,200 SetState records
 * (759 texture binds, 480 uniform buffers, 310 vertex streams) against ~450 draws, and skipping the
 * SetState opcode alone makes the same run 7.6x faster. This buckets the time spent inside
 * `submit_record` by (opcode, state id) so the expensive one is a number rather than a suspect.
 * `SetState` carries its state id in the first two payload bytes (see the runtime's emitters). */
struct RecordCost {
    unsigned opcode = ~0u;
    int state = -1;
    unsigned long long count = 0;
    double seconds = 0.0;
};
constexpr std::size_t RECORD_COST_SLOTS = 64;
RecordCost record_cost[RECORD_COST_SLOTS];
bool record_cost_on = false;

RecordCost &record_cost_slot(unsigned opcode, int state) {
    for (std::size_t i = 0; i < RECORD_COST_SLOTS; i++) {
        if (record_cost[i].opcode == opcode && record_cost[i].state == state) {
            return record_cost[i];
        }
        if (record_cost[i].opcode == ~0u) {
            record_cost[i].opcode = opcode;
            record_cost[i].state = state;
            return record_cost[i];
        }
    }
    return record_cost[RECORD_COST_SLOTS - 1];
}

void record_cost_report(std::FILE *out) {
    if (!record_cost_on) {
        return;
    }
    /* Sort by time: the table is the answer, and the biggest row is the one to look at. */
    RecordCost rows[RECORD_COST_SLOTS];
    std::memcpy(rows, record_cost, sizeof rows);
    for (std::size_t i = 0; i < RECORD_COST_SLOTS; i++) {
        for (std::size_t j = i + 1; j < RECORD_COST_SLOTS; j++) {
            if (rows[j].seconds > rows[i].seconds) {
                const RecordCost swap = rows[i];
                rows[i] = rows[j];
                rows[j] = swap;
            }
        }
    }
    std::fprintf(out, "live: record cost by kind (seconds, count, us/record, share):\n");
    double total = 0.0;
    for (const RecordCost &row : rows) {
        total += row.seconds;
    }
    for (const RecordCost &row : rows) {
        if (row.opcode == ~0u || row.count == 0) {
            continue;
        }
        std::fprintf(out, "  op %2u state %2d: %8.3f s  %9llu records  %7.1f us  %5.1f%%\n", row.opcode,
                     row.state, row.seconds, row.count,
                     row.seconds * 1e6 / static_cast<double>(row.count),
                     total > 0.0 ? 100.0 * row.seconds / total : 0.0);
    }
}

enum VitaCtrlButtons : uint32_t {
    VITA_CTRL_SELECT    = 0x00000001,
    VITA_CTRL_L3        = 0x00000002,
    VITA_CTRL_R3        = 0x00000004,
    VITA_CTRL_START     = 0x00000008,
    VITA_CTRL_UP        = 0x00000010,
    VITA_CTRL_RIGHT     = 0x00000020,
    VITA_CTRL_DOWN      = 0x00000040,
    VITA_CTRL_LEFT      = 0x00000080,
    VITA_CTRL_LTRIGGER  = 0x00000100,   /* SCE_CTRL_LTRIGGER: the Vita's L shoulder button */
    VITA_CTRL_RTRIGGER  = 0x00000200,   /* SCE_CTRL_RTRIGGER: the Vita's R shoulder button */
    VITA_CTRL_L1        = 0x00000400,   /* SCE_CTRL_L1/R1: PS TV / DS4 only; nothing maps here */
    VITA_CTRL_R1        = 0x00000800,
    VITA_CTRL_TRIANGLE  = 0x00001000,
    VITA_CTRL_CIRCLE    = 0x00002000,
    VITA_CTRL_CROSS     = 0x00004000,
    VITA_CTRL_SQUARE    = 0x00008000,
    VITA_CTRL_PSBUTTON  = 0x00010000,
};

/* The keyboard, as the frame boundary saw it. `SDL_GetKeyboardState` would be the obvious source,
 * but it has two problems here: it is only updated by SDL's *platform* path (a synthetic
 * `SDL_PushEvent` never reaches it, so the window's input cannot be tested without a human), and a
 * key held when the window loses focus stays "down" until it is pressed again. Tracking the events
 * ourselves costs one array, and it is the same data - SDL emits KEY_DOWN/KEY_UP for every real
 * press - with the two failures removed. Cleared on focus loss. */
bool key_state[SDL_SCANCODE_COUNT];

struct LiveInputState {
    uint32_t buttons = 0;
    uint8_t lx = 128;
    uint8_t ly = 128;
    uint8_t rx = 128;
    uint8_t ry = 128;
} live_input;

/* The front touch panel, driven by the left mouse button. The game's menus are built for the
 * touchscreen (WipEout 2048's campaign grid is a hexagonal board you tap), so a click has to arrive
 * as a touch, not as a cursor. Coordinates are kept in window pixels and scaled at read time, because
 * the window can be resized while the button is held. */
struct LiveTouchState {
    bool down = false;
    float x = 0.0f;
    float y = 0.0f;
} live_touch;

/* Wall-clock accounting for ANOM-019, off unless `W2048_TRACE_LIVE_TIME` is set: the run's own wall
 * time is split into the guest's execution (between frame callbacks) and the frame callback itself
 * (input, scene flush, presentation). */
struct LiveTimeTotals {
    double input = 0.0;
    double flush = 0.0;
    double frame = 0.0;
    std::chrono::steady_clock::time_point started{};
    std::chrono::steady_clock::time_point first_frame{};
    bool have_start = false;
    bool have_first_frame = false;
} live_time_totals;

/* Frame pacing, FPS and stutter instrumentation: monitors frame delivery at 60 Hz and
 * diagnoses latency bottlenecks (guest logic, Vulkan command flush, or swapchain presentation). */
struct LivePacingTracker {
    using clock = std::chrono::steady_clock;
    clock::time_point last_present_time{};
    bool have_last_present = false;
    uint32_t last_vblanks = 0;
    bool have_last_vblanks = false;
    FILE *log_file = nullptr;

    // Rolling interval metrics (every 60 frames)
    unsigned frames_in_interval = 0;
    double sum_frame_ms = 0.0;
    double min_frame_ms = 1e9;
    double max_frame_ms = 0.0;
    double sum_guest_ms = 0.0;
    double sum_flush_ms = 0.0;
    double sum_present_ms = 0.0;
    double sum_submit_ms = 0.0;
    double sum_vblank_wait_ms = 0.0;
    uint32_t interval_vblanks_start = 0;
    unsigned stutters_in_interval = 0;

    // Target FPS settings
    uint32_t target_fps = 60;
    double target_frame_ms = 1000.0 / 60.0;
    double stutter_threshold_ms = (1000.0 / 60.0) * 1.33;

    // Media telemetry tracking
    uint64_t interval_pics_start = 0;
    uint64_t interval_a_bufs_start = 0;
    uint64_t interval_a_loud_start = 0;
    uint64_t last_v_pics = 0;
    uint32_t v_pic_stall_frames = 0;

    // Aggregate lifetime metrics
    unsigned total_measured_frames = 0;
    double total_measured_ms = 0.0;
    unsigned total_stutters_gt22 = 0;
    unsigned total_stutters_gt33 = 0;
    unsigned total_stutters_gt50 = 0;
    unsigned bottleneck_guest = 0;
    unsigned bottleneck_flush = 0;
    unsigned bottleneck_present = 0;

    bool trace_fps = false;
    bool trace_stutter = false;
    bool inited = false;

    void reset_clock() {
        last_present_time = clock::now();
    }

    void set_target_fps(uint32_t fps) {
        if (fps != 30 && fps != 60 && fps != 120) return;
        target_fps = fps;
        target_frame_ms = 1000.0 / static_cast<double>(fps);
        stutter_threshold_ms = target_frame_ms * 1.33;
    }

    void init() {
        if (inited) return;
        trace_fps = (std::getenv("W2048_TRACE_FPS") != nullptr);
        trace_stutter = (std::getenv("W2048_TRACE_STUTTER") != nullptr) || trace_fps;

        /* Opt-in: W2048_PACING_LOG=<file>, or W2048_TRACE_PACING=1 for <log dir>/pacing.log. */
        const char *log_path = std::getenv("W2048_PACING_LOG");
        if (log_path == nullptr || log_path[0] == '\0') {
            const char *tp = std::getenv("W2048_TRACE_PACING");
            log_path = (tp != nullptr && tp[0] != '\0' && tp[0] != '0') ? w2048_log_path("pacing.log") : "none";
        }
        if (std::strcmp(log_path, "none") == 0 || std::strcmp(log_path, "off") == 0 ||
            std::strcmp(log_path, "0") == 0) {
            log_file = nullptr;
        } else {
            std::error_code ec;
            std::filesystem::path p(log_path);
            if (p.has_parent_path()) {
                std::filesystem::create_directories(p.parent_path(), ec);
            }
            log_file = std::fopen(log_path, "w");
            if (log_file != nullptr) {
                std::fprintf(stderr, "live: recording frame pacing and stutter log to %s\n", log_path);
                std::fprintf(log_file, "# W2048 Frame Pacing & Stutter Log\n");
                std::fflush(log_file);
            }
        }
        inited = true;
    }

    void on_frame_presented(uint32_t frame_num,
                            double input_ms, double flush_ms, double present_ms,
                            double submit_ms, double vblank_wait_ms,
                            const W2048LiveFrameTelemetry *telem) {
        init();
        const auto now = clock::now();
        if (have_last_present) {
            const double total_ms = std::chrono::duration<double, std::milli>(now - last_present_time).count();
            const double guest_ms = std::max(0.0, total_ms - (input_ms + submit_ms + flush_ms + present_ms + vblank_wait_ms));
            const double total_submit_ms = submit_ms + flush_ms;
            const uint32_t cur_vblanks = telem ? telem->vblanks : 0;
            const uint32_t delta_vblanks = (have_last_vblanks && cur_vblanks >= last_vblanks)
                                           ? (cur_vblanks - last_vblanks) : 1;

            total_measured_frames++;
            total_measured_ms += total_ms;

            const uint64_t cur_pics = video_get_pictures_produced();
            uint64_t cur_a_bufs = 0, cur_a_loud = 0;
            hle_audio_out_stats(&cur_a_bufs, nullptr, &cur_a_loud, nullptr);

            if (telem != nullptr && std::string(telem->screen) == "Boot Intro Movie" && video_is_playing() != 0 && video_is_eof() == 0) {
                if (cur_pics == last_v_pics && cur_pics > 0) {
                    v_pic_stall_frames++;
                    if (v_pic_stall_frames >= 12 && v_pic_stall_frames % 12 == 0) {
                        char stall_buf[512];
                        std::snprintf(stall_buf, sizeof(stall_buf),
                            "[media-stall] frame %u: video picture frozen for %u frames | pics=%llu, audio bufs=%llu (loud=%llu, silent=%llu)\n",
                            frame_num, v_pic_stall_frames,
                            (unsigned long long)cur_pics,
                            (unsigned long long)cur_a_bufs,
                            (unsigned long long)cur_a_loud,
                            (unsigned long long)(cur_a_bufs >= cur_a_loud ? cur_a_bufs - cur_a_loud : 0));
                        if (log_file != nullptr) {
                            std::fputs(stall_buf, log_file);
                            std::fflush(log_file);
                        }
                        if (trace_stutter) {
                            std::fputs(stall_buf, stderr);
                        }
                    }
                } else {
                    v_pic_stall_frames = 0;
                    last_v_pics = cur_pics;
                }
            }

            const bool in_movie = (telem != nullptr && std::string(telem->screen) == "Boot Intro Movie") || (video_is_playing() != 0);
            const uint32_t eff_target_fps = in_movie ? 30 : target_fps;
            const double eff_target_frame_ms = 1000.0 / eff_target_fps;
            const double eff_stutter_threshold_ms = eff_target_frame_ms * 1.333;
            const bool is_stutter = (total_ms >= eff_stutter_threshold_ms || delta_vblanks >= (eff_target_fps == 30 ? 3 : 2));
            {
                /* W2048_TRACE_THREAD_TIME: per-bucket host ms of this frame, one line per slow frame. */
                char tt_buf[1024];
                const size_t tt_len = tt_frame(frame_num, total_ms, is_stutter ? 1 : 0, tt_buf, sizeof tt_buf);
                if (tt_len != 0 && log_file != nullptr) {
                    std::fputs(tt_buf, log_file);
                    std::fflush(log_file);
                }
            }
            if (is_stutter) {
                total_stutters_gt22++;
                if (total_ms >= eff_target_frame_ms * 2.0) total_stutters_gt33++;
                if (total_ms >= eff_target_frame_ms * 3.0) total_stutters_gt50++;
                stutters_in_interval++;

                if (guest_ms >= total_submit_ms && guest_ms >= present_ms) {
                    bottleneck_guest++;
                } else if (total_submit_ms >= guest_ms && total_submit_ms >= present_ms) {
                    bottleneck_flush++;
                } else {
                    bottleneck_present++;
                }

                char stutter_buf[512];
                std::snprintf(stutter_buf, sizeof(stutter_buf),
                    "[stutter] frame %u: %.1f ms (+%u vblanks, %.1f fps) | guest: %.1f ms, submit: %.1f ms, flush: %.1f ms, vblank_wait: %.1f ms, present: %.1f ms, input: %.1f ms | draws: %u | screen: \"%s\"%s%s\n",
                    frame_num, total_ms, delta_vblanks, (total_ms > 0 ? 1000.0 / total_ms : 0.0),
                    guest_ms, submit_ms, flush_ms, vblank_wait_ms, present_ms, input_ms,
                    telem ? telem->draws : 0,
                    (telem && telem->screen[0] ? telem->screen : "unknown"),
                    (telem && telem->race_active ? " [RACE]" : ""),
                    (telem && telem->track_name[0] ? (std::string(" track: \"") + telem->track_name + "\"").c_str() : ""));

                if (log_file != nullptr) {
                    std::fputs(stutter_buf, log_file);
                    std::fflush(log_file);
                }
                if (trace_stutter) {
                    std::fputs(stutter_buf, stderr);
                }
            }

            frames_in_interval++;
            sum_frame_ms += total_ms;
            sum_guest_ms += guest_ms;
            sum_submit_ms += submit_ms;
            sum_flush_ms += flush_ms;
            sum_vblank_wait_ms += vblank_wait_ms;
            sum_present_ms += present_ms;
            if (total_ms < min_frame_ms) min_frame_ms = total_ms;
            if (total_ms > max_frame_ms) max_frame_ms = total_ms;

            if (frames_in_interval >= 60) {
                const double avg_ms = sum_frame_ms / frames_in_interval;
                const double avg_fps = (avg_ms > 0.0) ? 1000.0 / avg_ms : 0.0;
                const double avg_guest = sum_guest_ms / frames_in_interval;
                const double avg_submit = sum_submit_ms / frames_in_interval;
                const double avg_flush = sum_flush_ms / frames_in_interval;
                const double avg_vblank_wait = sum_vblank_wait_ms / frames_in_interval;
                const double avg_present = sum_present_ms / frames_in_interval;
                const double vblank_rate = (cur_vblanks >= interval_vblanks_start)
                    ? static_cast<double>(cur_vblanks - interval_vblanks_start) / frames_in_interval
                    : 1.0;

                const uint64_t delta_pics = (cur_pics >= interval_pics_start) ? (cur_pics - interval_pics_start) : 0;
                const uint64_t delta_bufs = (cur_a_bufs >= interval_a_bufs_start) ? (cur_a_bufs - interval_a_bufs_start) : 0;
                const uint64_t delta_loud = (cur_a_loud >= interval_a_loud_start) ? (cur_a_loud - interval_a_loud_start) : 0;
                const uint64_t delta_silent = (delta_bufs >= delta_loud) ? (delta_bufs - delta_loud) : 0;

                char fps_buf[512];
                std::snprintf(fps_buf, sizeof(fps_buf),
                    "[fps] frame %u: %.1f fps | avg: %.1f ms (min: %.1f, max: %.1f) | vblanks: %.2f/frame | guest: %.1f ms, submit: %.1f ms, flush: %.1f ms, vblank_wait: %.1f ms, present: %.1f ms | draws: %u | stutters: %u | media: pics=%llu (+%llu), audio=%llu (+%llu loud, +%llu silent)\n",
                    frame_num, avg_fps, avg_ms, min_frame_ms, max_frame_ms,
                    vblank_rate, avg_guest, avg_submit, avg_flush, avg_vblank_wait, avg_present,
                    telem ? telem->draws : 0, stutters_in_interval,
                    (unsigned long long)cur_pics, (unsigned long long)delta_pics,
                    (unsigned long long)cur_a_bufs, (unsigned long long)delta_loud, (unsigned long long)delta_silent);

                if (log_file != nullptr) {
                    std::fputs(fps_buf, log_file);
                    std::fflush(log_file);
                }
                {
                    static unsigned health_tick = 0;
                    if (++health_tick % 25 == 0) {
                        char mem_buf[320];
                        const unsigned broken = memory_health(mem_buf, sizeof mem_buf);
                        if (log_file != nullptr) {
                            std::fprintf(log_file, "%s (frame %u)\n", mem_buf, frame_num);
                            std::fflush(log_file);
                        }
                        if (broken != 0) {
                            std::fprintf(stderr, "[warning] guest heap structure check failed at 0x%08x (frame %u)\n",
                                         broken, frame_num);
                        }
                    }
                }
                if (trace_fps) {
                    std::fputs(fps_buf, stderr);
                }
                {
                    char tt_buf[4096];
                    size_t tt_len = tt_interval(tt_buf, sizeof tt_buf);
                    if (tt_len != 0) {
                        tt_len += async_tt_interval(tt_buf + tt_len, sizeof tt_buf - tt_len);
                    }
                    if (tt_len != 0 && log_file != nullptr) {
                        std::fputs(tt_buf, log_file);
                        std::fflush(log_file);
                    }
                }

                frames_in_interval = 0;
                sum_frame_ms = 0.0;
                sum_guest_ms = 0.0;
                sum_submit_ms = 0.0;
                sum_flush_ms = 0.0;
                sum_vblank_wait_ms = 0.0;
                sum_present_ms = 0.0;
                min_frame_ms = 1e9;
                max_frame_ms = 0.0;
                stutters_in_interval = 0;
                interval_vblanks_start = cur_vblanks;
                interval_pics_start = cur_pics;
                interval_a_bufs_start = cur_a_bufs;
                interval_a_loud_start = cur_a_loud;
            }

            last_vblanks = cur_vblanks;
        } else {
            interval_vblanks_start = telem ? telem->vblanks : 0;
            last_vblanks = interval_vblanks_start;
            have_last_vblanks = true;
            interval_pics_start = video_get_pictures_produced();
            last_v_pics = interval_pics_start;
            v_pic_stall_frames = 0;
            hle_audio_out_stats(&interval_a_bufs_start, nullptr, &interval_a_loud_start, nullptr);
            char tt_buf[16];
            tt_frame(frame_num, 0.0, 0, tt_buf, sizeof tt_buf);     // start the per-frame marks
            tt_interval(tt_buf, sizeof tt_buf);
        }
        last_present_time = now;
        have_last_present = true;
    }

    void report() {
        if (total_measured_frames < 10) {
            if (log_file != nullptr) {
                std::fclose(log_file);
                log_file = nullptr;
            }
            return;
        }
        const double overall_avg_ms = total_measured_ms / total_measured_frames;
        const double overall_fps = (overall_avg_ms > 0) ? 1000.0 / overall_avg_ms : 0.0;
        const double stutter_pct = (100.0 * total_stutters_gt22) / total_measured_frames;

        char summary[1024];
        int len = std::snprintf(summary, sizeof(summary),
            "\n================================================================================\n"
            "                     FRAME PACING & STUTTER SUMMARY\n"
            "================================================================================\n"
            "Frames Presented       : %u\n"
            "Average FPS            : %.1f fps (target: %.1f fps)\n"
            "Average Frame Duration : %.2f ms\n"
            "Stutters (>%.1f ms / drop: %u (%.2f%%)\n"
            "  Slow frames (>%.1fms): %u\n"
            "  Heavy stalls (>%.1f ms): %u\n",
            total_measured_frames, overall_fps, static_cast<double>(target_fps), overall_avg_ms,
            stutter_threshold_ms, total_stutters_gt22, stutter_pct,
            target_frame_ms * 2.0, total_stutters_gt33,
            target_frame_ms * 3.0, total_stutters_gt50);

        if (total_stutters_gt22 > 0 && len < (int)sizeof(summary)) {
            len += std::snprintf(summary + len, sizeof(summary) - len,
                "Stutter Root Causes:\n"
                "  Guest CPU execution  : %u (%.1f%%)\n"
                "  Vulkan flush / draws : %u (%.1f%%)\n"
                "  Swapchain present    : %u (%.1f%%)\n",
                bottleneck_guest, (100.0 * bottleneck_guest) / total_stutters_gt22,
                bottleneck_flush, (100.0 * bottleneck_flush) / total_stutters_gt22,
                bottleneck_present, (100.0 * bottleneck_present) / total_stutters_gt22);
        }
        const uint64_t final_pics = video_get_pictures_produced();
        uint64_t final_a_bufs = 0, final_a_loud = 0;
        hle_audio_out_stats(&final_a_bufs, nullptr, &final_a_loud, nullptr);
        const uint64_t final_a_silent = (final_a_bufs >= final_a_loud) ? (final_a_bufs - final_a_loud) : 0;
        if ((final_pics > 0 || final_a_bufs > 0) && len < (int)sizeof(summary)) {
            len += std::snprintf(summary + len, sizeof(summary) - len,
                "Media Telemetry        : %llu video pictures | %llu audio bufs (%llu loud, %llu silent)\n",
                (unsigned long long)final_pics,
                (unsigned long long)final_a_bufs,
                (unsigned long long)final_a_loud,
                (unsigned long long)final_a_silent);
        }

        if (len < (int)sizeof(summary)) {
            std::snprintf(summary + len, sizeof(summary) - len,
                "================================================================================\n\n");
        }

        std::fputs(summary, stderr);
        if (log_file != nullptr) {
            std::fputs(summary, log_file);
            std::fclose(log_file);
            log_file = nullptr;
        }
    }
};
static LivePacingTracker live_pacing_tracker;


/* ---- Long-run instruments (docs/notes/renderer-port.md "The corruption detector", docs/notes/frame-pacing.md
 * "The flight log"): the renderer-error sink, the per-frame flight log, periodic screenshots, the
 * corruption frame dumps and the stall hook. All off the hot path; the flight log row is one
 * snprintf per presented frame into a buffered FILE. */
extern bool live_quit_requested;
namespace instr {

/* The renderer's own error sites arrive as spdlog records. A sink on the default logger counts the
 * ones that mean bad input; the vendored tree is not patched (GUARDRAILS 69 does not apply). */
class RendererErrorSink : public spdlog::sinks::base_sink<std::mutex> {
protected:
    void sink_it_(const spdlog::details::log_msg &msg) override {
        if (msg.level < spdlog::level::warn) return;
        const std::string text(msg.payload.data(), msg.payload.size());
        int cls = -1;
        if (text.find("Stale trapped buffer") != std::string::npos) cls = CC_R_STALE_BUF;
        else if (text.find("Trapped buffer edge") != std::string::npos) cls = CC_R_BUF_EDGE;
        else if (text.find("Unhandled non-swizzled PVRT") != std::string::npos) cls = CC_R_PVRT;
        else if (text.find("Unnormalized texture sampled") != std::string::npos) cls = CC_R_UNNORM;
        else if (text.find("not mapped") != std::string::npos) cls = CC_R_NOTMAPPED;
        else if (text.find("Unhandled") != std::string::npos || text.find("unhandled") != std::string::npos) cls = CC_R_UNHANDLED;
        else if (text.find("nvalid") != std::string::npos) cls = CC_R_INVALID;
        if (cls < 0) return;
        const unsigned frame = tally.frames;
        const int level = corrupt_hit_begin(cls, frame);
        if (level == CORRUPT_QUIET) return;
        char state[6000];
        gxm_corrupt_state_text(state, sizeof state, 8);
        corrupt_hit_emit(cls, level, frame, text.c_str(), state);
    }
    void flush_() override {}
};

void install_sink() {
    if (!corrupt_on()) return;
    static bool done = false;
    if (done) return;
    done = true;
    auto sink = std::make_shared<RendererErrorSink>();
    sink->set_level(spdlog::level::warn);
    spdlog::default_logger()->sinks().push_back(sink);
}

/* ---- flight log ---- */
struct FlightLog {
    std::FILE *file = nullptr;
    std::mutex mutex;
    bool inited = false;
    std::chrono::steady_clock::time_point last_flush = std::chrono::steady_clock::now();
    std::uint64_t prev_guest_us = 0;
    int prev_action = 0;        /* a shot / dump / hash on the previous frame: its cost lands in this row */
    unsigned hash_every = 0;      /* off by default: the readback waits for the device (a >= 22 ms frame each time) */
    unsigned mem_every = 600;
};
FlightLog g_flight;

void flight_flush() {
    std::lock_guard<std::mutex> guard(g_flight.mutex);
    if (g_flight.file != nullptr) {
        std::fflush(g_flight.file);
        g_flight.last_flush = std::chrono::steady_clock::now();
    }
}

void flight_init() {
    if (g_flight.inited) return;
    g_flight.inited = true;
    const char *const path = std::getenv("W2048_FLIGHT_LOG");
    if (path == nullptr || path[0] == '\0') return;
    g_flight.file = std::fopen(path, "w");
    if (g_flight.file == nullptr) {
        std::fprintf(stderr, "flight: cannot open %s\n", path);
        return;
    }
    static char buffer[1 << 16];
    std::setvbuf(g_flight.file, buffer, _IOFBF, sizeof buffer);
    if (const char *v = std::getenv("W2048_FLIGHT_HASH_EVERY")) g_flight.hash_every = static_cast<unsigned>(std::strtoul(v, nullptr, 0));
    if (const char *v = std::getenv("W2048_FLIGHT_MEM_EVERY")) g_flight.mem_every = static_cast<unsigned>(std::strtoul(v, nullptr, 0));
    std::fprintf(g_flight.file,
        "# flight-log v1: f=present frame t=CLOCK_MONOTONIC s dt=guest us since the previous row draws hash=presented-surface xxh64 "
        "(every %u frames, '-' otherwise; 0 = off) ngs=sceNgsSystemUpdate count nlast/nmax=last/longest update in us since the previous row "
        "ins=1 when an instrument action (hash, shot, dump) cost this or the previous frame trk=track name nact=voices playing alag/alagmax=audio-out lag past its cadence deadline in us (last/max since previous row) abeh=late loud audio calls so far aur=audio underruns (late by over a buffer; cadence re-anchored) "
        "ngd=ngs guard hits cor=corruption detector hits race=0/1 scr=screen name; '# mem' lines every %u frames\n",
        g_flight.hash_every, g_flight.mem_every);
    std::fflush(g_flight.file);
    std::atexit([]() { flight_flush(); });
}

double mono_seconds() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

/* The surface the game handed to the display this frame, or null. */
const vkutil::Image *presented_image() {
    std::uint32_t presented_addr = 0;
    {
        std::lock_guard<std::mutex> guard(session->display->display_info_mutex);
        presented_addr = session->display->next_rendered_frame.base.address();
    }
    for (const auto &rendered : resources->frame_images) {
        if (rendered.address == presented_addr) return rendered.image;
    }
    return nullptr;
}

/* W2048_TEST_CORRUPT_RENDER_LOG_AT=<frame> (compiled out of the release runtime: the runtime returns 0): once, the
 * renderer's own LOG_ERROR macro is used with the text of ANOM-064's first line, from the presenting side, to prove the
 * sink is on the logger the renderer's macros reach and that a renderer-side hit emits and arms the dumps. */
void corrupt_test_render_log(unsigned frame) {
    static bool done = false;
    const unsigned at = corrupt_test_render_log_frame();
    if (done || at == 0 || frame < at) return;
    done = true;
    LOG_ERROR("Unhandled non-swizzled PVRT format, please report it to the developers (TEST: W2048_TEST_CORRUPT_RENDER_LOG_AT)");
}

/* Called once per presented frame from frame_render (the presenting side: the submit thread when async
 * is on): the flight log row, the periodic screenshot, and the corruption dump schedule. */
void after_present(unsigned frame, const W2048LiveFrameTelemetry *telem) {
    static const unsigned shot_every = [] () -> unsigned {
        const char *v = std::getenv("W2048_SHOT_EVERY");
        return v != nullptr ? static_cast<unsigned>(std::strtoul(v, nullptr, 0)) : 0u;
    }();
    static const std::string shot_dir = [] () -> std::string {
        const char *v = std::getenv("W2048_SHOT_DIR");
        std::string d = (v != nullptr && v[0] != '\0') ? v : w2048_log_path("shots");
        std::error_code ec;
        if (std::getenv("W2048_SHOT_EVERY") != nullptr) std::filesystem::create_directories(d, ec);
        return d;
    }();
    flight_init();
    const bool shot_due = shot_every != 0 && frame % shot_every == 0;
    unsigned dump_index = 0;
    const bool dump_due = corrupt_on() && corrupt_dump_due(frame, &dump_index);

    if (g_flight.file != nullptr) {
        std::uint64_t hash = 0;
        bool have_hash = false;
        if (g_flight.hash_every != 0 && frame % g_flight.hash_every == 0) {
            if (const vkutil::Image *img = presented_image()) {
                std::uint32_t centre = 0;
                std::string hreport;
                have_hash = port::hash_image(*session, img, hash, centre, hreport);
            }
        }
        std::uint64_t n_last = 0, n_max = 0, n_all = 0, n_act = 0, n_guard = 0, run_max = 0;
        ngs_update_stats(&n_last, &n_max, &n_all, &n_act, &n_guard);
        const std::int64_t alag = hle_audio_out_lag_us();
        const std::int64_t alag_max = hle_audio_out_lag_max_take();
        const std::uint64_t abeh = hle_audio_out_behind(&run_max);
        unsigned long long cor = 0;
        for (int c = 0; c < CC_COUNT; c++) cor += corrupt_class_count(c);
        const std::uint64_t gus = telem != nullptr ? telem->guest_us : 0;
        const std::uint64_t dt = gus >= g_flight.prev_guest_us ? gus - g_flight.prev_guest_us : 0;
        g_flight.prev_guest_us = gus;
        char row[800];
        char hashbuf[24];
        if (have_hash) std::snprintf(hashbuf, sizeof hashbuf, "%016llx", static_cast<unsigned long long>(hash));
        else std::snprintf(hashbuf, sizeof hashbuf, "-");
        std::snprintf(row, sizeof row,
            "f=%u t=%.3f dt=%llu draws=%u hash=%s ngs=%llu nlast=%llu nmax=%llu nact=%llu alag=%lld alagmax=%lld abeh=%llu aur=%llu ngd=%llu cor=%llu race=%d ins=%d trk=\"%s\" scr=\"%s\"\n",
            frame, mono_seconds(), static_cast<unsigned long long>(dt), telem != nullptr ? telem->draws : 0u, hashbuf,
            static_cast<unsigned long long>(ngs_update_count()), static_cast<unsigned long long>(n_last),
            static_cast<unsigned long long>(n_max), static_cast<unsigned long long>(n_act),
            static_cast<long long>(alag), static_cast<long long>(alag_max), static_cast<unsigned long long>(abeh), static_cast<unsigned long long>(hle_audio_out_underruns()),
            static_cast<unsigned long long>(n_guard), cor, telem != nullptr ? telem->race_active : 0,
            (have_hash || g_flight.prev_action) ? 1 : 0, telem != nullptr ? telem->track_name : "?",
            telem != nullptr ? telem->screen : "?");
        std::lock_guard<std::mutex> guard(g_flight.mutex);
        std::fputs(row, g_flight.file);
        if (g_flight.mem_every != 0 && frame % g_flight.mem_every == 0) {
            char mem[400];
            const unsigned broken = memory_health(mem, sizeof mem);
            std::fprintf(g_flight.file, "# mem frame %u t=%.3f %s%s\n", frame, mono_seconds(), mem,
                         broken != 0 ? " BROKEN" : "");
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - g_flight.last_flush > std::chrono::seconds(3)) {
            std::fflush(g_flight.file);
            g_flight.last_flush = now;
        }
    }

    g_flight.prev_action = (shot_due || dump_due) ? 1 : 0;
    if (shot_due || dump_due) {
        const auto shot_t0 = std::chrono::steady_clock::now();
        if (const vkutil::Image *img = presented_image()) {
            char name[96];
            std::string report;
            if (shot_due) {
                std::snprintf(name, sizeof name, "/shot-%07u.png", frame);
                port::measure_image(*session, img, shot_dir + name, report);
            }
            if (dump_due) {
                const std::string dir = corrupt_dump_dir();
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                std::snprintf(name, sizeof name, "/corrupt-f%u-%02u-f%u.png", corrupt_trigger_frame(), dump_index, frame);
                port::measure_image(*session, img, dir + name, report);
                std::fprintf(stderr, "[corrupt] dump %u of 21 at frame %u (trigger frame %u): %s%s\n", dump_index + 1, frame,
                             corrupt_trigger_frame(), (dir + name).c_str(), report.empty() ? "" : (" - " + report).c_str());
            }
        } else if (dump_due) {
            std::fprintf(stderr, "[corrupt] dump %u at frame %u: the presented surface was not among this frame's images\n", dump_index + 1, frame);
        }
        if (shot_due) {
            std::fprintf(stderr, "[shot] frame %u saved in %.1f ms\n", frame,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - shot_t0).count());
        }
    }
    corrupt_test_render_log(frame);
    if (corrupt_stop_due()) {
        std::fprintf(stderr, "[corrupt] W2048_CORRUPT_STOP: the dump schedule is complete at frame %u; requesting a clean quit\n", frame);
        live_quit_requested = true;
    }
}

/* ---- stall hook ---- */
std::atomic<pid_t> g_hook_child{0};

void run_stall_hook(unsigned frame) {
    const char *const cmd = std::getenv("W2048_STALL_HOOK");
    if (cmd == nullptr || cmd[0] == '\0') return;
    char pidbuf[24], framebuf[24];
    std::snprintf(pidbuf, sizeof pidbuf, "%d", static_cast<int>(getpid()));
    std::snprintf(framebuf, sizeof framebuf, "%u", frame);
    setenv("W2048_STALL_PID", pidbuf, 1);
    setenv("W2048_STALL_FRAME", framebuf, 1);
    char *const argv[] = {const_cast<char *>("sh"), const_cast<char *>("-c"), const_cast<char *>(cmd),
                          const_cast<char *>("stall-hook"), pidbuf, framebuf, nullptr};
    pid_t child = 0;
    const int rc = posix_spawn(&child, "/bin/sh", nullptr, nullptr, argv, environ);
    if (rc == 0) {
        g_hook_child.store(child);
        std::fprintf(stderr, "[watchdog-stall] stall hook started (pid %d): %s\n", static_cast<int>(child), cmd);
    } else {
        std::fprintf(stderr, "[watchdog-stall] stall hook failed to start: errno %d\n", rc);
    }
}

void reap_hook() {
    const pid_t child = g_hook_child.load();
    if (child == 0) return;
    int status = 0;
    if (waitpid(child, &status, WNOHANG) == child) {
        std::fprintf(stderr, "[watchdog-stall] stall hook finished (status %d)\n", status);
        g_hook_child.store(0);
    }
}

} // namespace instr

static std::atomic<bool> g_watchdog_running{false};
static std::thread g_watchdog_thread;
static std::atomic<uint32_t> g_watchdog_frame{0};
static std::atomic<const char *> g_watchdog_stage{"idle"};
static std::atomic<int64_t> g_watchdog_last_activity_ms{0};
static pthread_t g_main_thread_id{};
static std::atomic<unsigned long> g_submit_thread_id{0};   /* the async submit thread, 0 when there is none */
static std::atomic<unsigned> g_last_submitted_opcode{0};
static std::atomic<unsigned> g_last_submitted_kind{0};
static std::atomic<int> g_last_submitted_state_id{-1};
static std::atomic<uint64_t> g_last_submit_count{0};

static void watchdog_sigusr1_handler(int sig) {
    (void)sig;
    const char msg[] = "\n[watchdog-signal] Main thread interrupted by watchdog! Callstack:\n";
    const char msg2[] = "\n[watchdog-signal] Submit thread (w2048-submit) interrupted by watchdog! Callstack:\n";
    if (g_submit_thread_id.load(std::memory_order_relaxed) == static_cast<unsigned long>(pthread_self())) {
        (void)!write(STDERR_FILENO, msg2, sizeof(msg2) - 1);
    } else {
        (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
    }
    void *buffer[64];
    int nptrs = backtrace(buffer, 64);
    backtrace_symbols_fd(buffer, nptrs, STDERR_FILENO);
    const char done[] = "[watchdog-signal] Callstack dump complete.\n\n";
    (void)!write(STDERR_FILENO, done, sizeof(done) - 1);
}

static void watchdog_ping(const char *stage) {
    g_watchdog_stage.store(stage, std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    g_watchdog_last_activity_ms.store(ms, std::memory_order_release);
}

bool live_quit_requested = false;
SDL_Gamepad *live_gamepad = nullptr;
Uint64 next_gamepad_scan_ms = 0;
bool input_test_override_logged = false;
bool trace_input_enabled = false;
bool trace_input_inited = false;
int trace_input_count = 0;
uint32_t trace_last_buttons = 0xFFFFFFFF;
uint8_t trace_last_lx = 0xFF, trace_last_ly = 0xFF, trace_last_rx = 0xFF, trace_last_ry = 0xFF;

inline uint8_t map_sdl_axis(Sint16 val) {
    if (val == 0) return 128;
    if (val > 0) {
        int v = 128 + static_cast<int>((static_cast<int32_t>(val) * 127) / 32767);
        return static_cast<uint8_t>(v > 255 ? 255 : v);
    } else {
        int v = 128 + static_cast<int>((static_cast<int32_t>(val) * 128) / 32768);
        return static_cast<uint8_t>(v < 0 ? 0 : v);
    }
}

/* `W2048_LIVE_INPUT_PUSHKEYS=<scancode|name>@<from_frame>-<to_frame>[;...]`: press keys through the
 * *real* path (an SDL key event into the queue, which is what updates SDL's keyboard state) so the
 * window's input can be verified without a human at the keyboard. A headless check that only sets
 * `live_input.buttons` would prove the guest side and skip exactly the link that is easy to get
 * wrong - event -> scancode -> keyboard state -> button word.
 *
 * A semicolon separates entries (up to eight), which PUSHCLICK already did: reaching a screen can
 * take a press *and* a direction, and the frames that matter are only known once the screen has
 * been seen.
 *
 * Names: space enter return escape backspace tab up right down left x z c v y q e u o f h p.
 * A bare number is a scancode. */
struct PushKey {
    bool active = false;
    SDL_Scancode scancode = SDL_SCANCODE_UNKNOWN;
    Uint64 from_frame = 0;
    Uint64 to_frame = ~0ull;
    bool down = false;
};
#define PUSH_KEY_MAX 32
static PushKey push_keys[PUSH_KEY_MAX];
static bool push_keys_loaded = false;

static SDL_Scancode push_key_scancode(const char *name, size_t length) {
    struct Named {
        const char *name;
        SDL_Scancode scancode;
    };
    static const Named names[] = {
        {"space", SDL_SCANCODE_SPACE},         {"enter", SDL_SCANCODE_RETURN},
        {"return", SDL_SCANCODE_RETURN},       {"escape", SDL_SCANCODE_ESCAPE},
        {"backspace", SDL_SCANCODE_BACKSPACE}, {"tab", SDL_SCANCODE_TAB},
        {"up", SDL_SCANCODE_UP},               {"right", SDL_SCANCODE_RIGHT},
        {"down", SDL_SCANCODE_DOWN},           {"left", SDL_SCANCODE_LEFT},
        {"x", SDL_SCANCODE_X},                 {"z", SDL_SCANCODE_Z},
        {"c", SDL_SCANCODE_C},                 {"v", SDL_SCANCODE_V},
        {"y", SDL_SCANCODE_Y},                 {"q", SDL_SCANCODE_Q},
        {"e", SDL_SCANCODE_E},                 {"u", SDL_SCANCODE_U},
        {"o", SDL_SCANCODE_O},                 {"f", SDL_SCANCODE_F},
        {"h", SDL_SCANCODE_H},                 {"p", SDL_SCANCODE_P},
    };
    for (const Named &named : names) {
        if (std::strlen(named.name) == length && std::strncmp(named.name, name, length) == 0) {
            return named.scancode;
        }
    }
    return SDL_SCANCODE_UNKNOWN;
}

static void push_keys_load() {
    if (push_keys_loaded) {
        return;
    }
    push_keys_loaded = true;
    const char *const spec = std::getenv("W2048_LIVE_INPUT_PUSHKEYS");
    if (spec == nullptr || spec[0] == '\0') {
        return;
    }
    const char *cursor = spec;
    for (int index = 0; index < PUSH_KEY_MAX && cursor != nullptr && *cursor != '\0'; index++) {
        const char *const semi = std::strchr(cursor, ';');
        const char *const at = std::strchr(cursor, '@');
        if (at == nullptr || (semi != nullptr && at > semi)) {
            std::fprintf(stderr, "live: W2048_LIVE_INPUT_PUSHKEYS: want <scancode|name>@<from>[-<to>]"
                                 "[;...]\n");
            return;
        }
        SDL_Scancode scancode = push_key_scancode(cursor, static_cast<size_t>(at - cursor));
        if (scancode == SDL_SCANCODE_UNKNOWN) {
            scancode = static_cast<SDL_Scancode>(std::strtol(cursor, nullptr, 0));
        }
        if (scancode <= SDL_SCANCODE_UNKNOWN || scancode >= SDL_SCANCODE_COUNT) {
            std::fprintf(stderr, "live: W2048_LIVE_INPUT_PUSHKEYS: unknown key \"%.*s\"\n",
                         static_cast<int>(at - cursor), cursor);
            return;
        }
        PushKey &push_key = push_keys[index];
        push_key.scancode = scancode;
        push_key.from_frame = std::strtoull(at + 1, nullptr, 10);
        const char *const dash = std::strchr(at + 1, '-');
        push_key.to_frame = (dash != nullptr && (semi == nullptr || dash < semi))
                                ? std::strtoull(dash + 1, nullptr, 10)
                                : ~0ull;
        push_key.active = true;
        std::fprintf(stderr, "live: push-keys %d: scancode %d pressed for frames %llu..%llu\n", index,
                     static_cast<int>(push_key.scancode),
                     (unsigned long long)push_key.from_frame,
                     (unsigned long long)push_key.to_frame == ~0ull
                         ? (unsigned long long)0
                         : (unsigned long long)push_key.to_frame);
        cursor = (semi != nullptr) ? semi + 1 : nullptr;
    }
}

/* Called once per frame from the frame boundary, *before* the event queue is drained, so the event
 * this pushes is the one SDL processes into the keyboard state this frame's read sees. */
static void push_key_step_one(PushKey &push_key, Uint64 frame) {
    if (!push_key.active) {
        return;
    }
    const bool want_down = frame >= push_key.from_frame && frame < push_key.to_frame;
    if (want_down == push_key.down) {
        return;
    }
    SDL_Event event;
    SDL_zero(event);
    event.type = want_down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.scancode = push_key.scancode;
    event.key.key = SDL_GetKeyFromScancode(push_key.scancode, SDL_KMOD_NONE, false);
    event.key.down = want_down;
    event.key.repeat = false;
    if (!SDL_PushEvent(&event)) {
        std::fprintf(stderr, "live: push-keys: SDL_PushEvent failed: %s\n", SDL_GetError());
        push_key.active = false;
        return;
    }
    push_key.down = want_down;
    std::fprintf(stderr, "live: push-keys: frame %llu %s\n", (unsigned long long)frame,
                 want_down ? "key down" : "key up");
}

static void push_key_step(Uint64 frame) {
    push_keys_load();
    for (int index = 0; index < PUSH_KEY_MAX; index++) {
        push_key_step_one(push_keys[index], frame);
    }
}

/* `W2048_LIVE_INPUT_PUSHCLICK=<x>,<y>@<from_frame>[-<to_frame>][;<x>,<y>@...]`: left-button presses
 * through the *real* path - SDL mouse events into the queue, which is what the touch mapping reads -
 * so a click on the window can be verified without a human at the mouse. Same reason as push-keys:
 * setting `live_touch.down` directly would prove the HLE side and skip event -> window pixel ->
 * panel coordinate, which is the part that can be wrong. Coordinates are window pixels.
 *
 * A semicolon separates entries (up to eight), because reaching a screen usually takes several taps
 * and the next screen's coordinates are only known once it has been seen. One entry means exactly
 * what it always did. */
struct PushClick {
    bool active = false;
    bool parsed = false;
    float x = 0.0f;
    float y = 0.0f;
    Uint64 from_frame = 0;
    Uint64 to_frame = ~0ull;
    bool down = false;
};
#define PUSH_CLICK_MAX 32
static PushClick push_clicks[PUSH_CLICK_MAX];

static void push_click_load() {
    if (push_clicks[0].parsed) {
        return;
    }
    push_clicks[0].parsed = true;
    const char *const spec = std::getenv("W2048_LIVE_INPUT_PUSHCLICK");
    if (spec == nullptr || spec[0] == '\0') {
        return;
    }
    const char *cursor = spec;
    for (int index = 0; index < PUSH_CLICK_MAX && cursor != nullptr && *cursor != '\0'; index++) {
        char *end = nullptr;
        const float x = std::strtof(cursor, &end);
        if (end == nullptr || *end != ',') {
            std::fprintf(stderr, "live: W2048_LIVE_INPUT_PUSHCLICK: want <x>,<y>@<from>[-<to>]"
                                 "[;<x>,<y>@...]\n");
            return;
        }
        const float y = std::strtof(end + 1, &end);
        if (end == nullptr || *end != '@') {
            std::fprintf(stderr, "live: W2048_LIVE_INPUT_PUSHCLICK: want <x>,<y>@<from>[-<to>]"
                                 "[;<x>,<y>@...]\n");
            return;
        }
        PushClick &click = push_clicks[index];
        click.x = x;
        click.y = y;
        click.from_frame = std::strtoull(end + 1, nullptr, 10);
        const char *const next = end + 1;
        const char *const semi = std::strchr(next, ';');
        const char *const dash = std::strchr(next, '-');
        click.to_frame = (dash != nullptr && (semi == nullptr || dash < semi))
                             ? std::strtoull(dash + 1, nullptr, 10)
                             : ~0ull;
        click.active = true;
        std::fprintf(stderr, "live: push-click %d: %.0f,%.0f pressed for frames %llu..%llu\n", index,
                     static_cast<double>(x), static_cast<double>(y),
                     (unsigned long long)click.from_frame,
                     (unsigned long long)click.to_frame == ~0ull
                         ? (unsigned long long)0
                         : (unsigned long long)click.to_frame);
        cursor = (semi != nullptr) ? semi + 1 : nullptr;
    }
}

/* Called next to push_key_step, before the queue is drained, for the same reason. */
static void push_click_step_one(PushClick &push_click, Uint64 frame) {
    if (!push_click.active) {
        return;
    }
    const bool want_down = frame >= push_click.from_frame && frame < push_click.to_frame;
    if (want_down == push_click.down) {
        return;
    }
    SDL_Event event;
    SDL_zero(event);
    if (want_down) {
        event.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        event.button.button = SDL_BUTTON_LEFT;
        event.button.down = true;
    } else {
        event.type = SDL_EVENT_MOUSE_BUTTON_UP;
        event.button.button = SDL_BUTTON_LEFT;
        event.button.down = false;
    }
    event.button.x = push_click.x;
    event.button.y = push_click.y;
    event.button.clicks = 1;
    if (!SDL_PushEvent(&event)) {
        std::fprintf(stderr, "live: push-click: SDL_PushEvent failed: %s\n", SDL_GetError());
        push_click.active = false;
        return;
    }
    push_click.down = want_down;
    std::fprintf(stderr, "live: push-click: frame %llu %s at %.0f,%.0f\n",
                 (unsigned long long)frame, want_down ? "button down" : "button up",
                 static_cast<double>(push_click.x), static_cast<double>(push_click.y));
}

static void push_click_step(Uint64 frame) {
    push_click_load();
    for (int index = 0; index < PUSH_CLICK_MAX; index++) {
        push_click_step_one(push_clicks[index], frame);
    }
}

/* The one place events are drained: quit, key state, and focus loss. Both callers use it - the
 * frame boundary (once per guest frame) and, before the first frame exists, the pad read itself,
 * so a windowed run whose guest has not presented yet still answers the keyboard. Two copies of
 * this loop is how the key table and the quit flag drifted apart elsewhere (GUARDRAILS 54). */
/* `W2048_TRACE_INPUT=1` covers the touch path too: a click that never becomes a touch looks
 * exactly like a click that a screen ignores, and the two are one line apart. */
static void live_touch_trace(const char *what, float x, float y) {
    const char *const env = std::getenv("W2048_TRACE_INPUT");
    if (env == nullptr || env[0] == '\0' || env[0] == '0') {
        return;
    }
    std::fprintf(stderr, "input: touch %s at window %.0f,%.0f\n", what,
                 static_cast<double>(x), static_cast<double>(y));
}

/* `W2048_LIVE_INPUT_TRACE=1` writes every *real* input transition with the frame it arrived on, in
 * the syntax the push switches accept, and prints the two specs at exit. A navigation a human
 * performed once can then be replayed, which is the only way an interactive screen becomes
 * reproducible: WipEout 2048's campaign frontend is native code with no XML screen definition
 * (`NEWGUI/*.xml` has no campaign, event or ship-select screen), so which control opens the ship
 * preview could only be found by pressing it - and the automated click script did not reach it.
 * The frame number is the whole point: the same press at a different frame is a different screen
 * (GUARDRAILS 59). */
struct RecordedInput {
    bool mouse = false;
    int code = 0; /* SDL scancode for a key press */
    float x = 0.0f;
    float y = 0.0f;
    Uint64 from_frame = 0;
    Uint64 to_frame = ~0ull;
    bool held = false;
};
/* Grows without a cap (it was a 64-entry array: a recorded race needs far more than that). */
static std::vector<RecordedInput> recorded_inputs;
static unsigned recorded_input_count = 0;
static bool input_trace_loaded = false;
static bool input_trace_on = false;

static bool input_trace_enabled() {
    if (!input_trace_loaded) {
        const char *const env = std::getenv("W2048_LIVE_INPUT_TRACE");
        input_trace_on = (env != nullptr && env[0] != '\0' && env[0] != '0');
        input_trace_loaded = true;
    }
    return input_trace_on;
}

static void input_trace_record(bool mouse, int code, float x, float y, bool down, Uint64 frame) {
    if (!input_trace_enabled()) {
        return;
    }
    if (down) {
        recorded_inputs.emplace_back();
        RecordedInput &entry = recorded_inputs[recorded_input_count++];
        entry.mouse = mouse;
        entry.code = code;
        entry.x = x;
        entry.y = y;
        entry.from_frame = frame;
        entry.held = true;
        if (mouse) {
            std::fprintf(stderr, "live: input-trace: frame %llu click down %.0f,%.0f\n",
                         (unsigned long long)frame, static_cast<double>(x), static_cast<double>(y));
        } else {
            std::fprintf(stderr, "live: input-trace: frame %llu key %d down\n",
                         (unsigned long long)frame, code);
        }
        return;
    }
    /* A release closes the most recent press it belongs to; a key matches its scancode, a click is
     * whatever button was last pressed (the release arrives at the cursor's position, not the
     * press's). */
    for (unsigned index = recorded_input_count; index-- > 0;) {
        RecordedInput &entry = recorded_inputs[index];
        if (!entry.held || entry.mouse != mouse) {
            continue;
        }
        if (!mouse && entry.code != code) {
            continue;
        }
        entry.held = false;
        entry.to_frame = frame;
        /* The entry is written in the syntax the push switches take, the moment it is complete: a
         * run that crashes before its report still leaves a replayable log, and a manual navigation
         * is usually ended by the thing being investigated rather than by quitting the window. */
        if (mouse) {
            std::fprintf(stderr, "live: input-trace: click %.0f,%.0f@%llu-%llu\n",
                         static_cast<double>(entry.x), static_cast<double>(entry.y),
                         (unsigned long long)entry.from_frame, (unsigned long long)frame);
        } else {
            std::fprintf(stderr, "live: input-trace: key %d@%llu-%llu\n", code,
                         (unsigned long long)entry.from_frame, (unsigned long long)frame);
        }
        return;
    }
}

/* The specs a later run can be given verbatim. A press still held at exit is written with no end,
 * which is exactly what it did. */
static void input_trace_report() {
    if (!input_trace_enabled() || recorded_input_count == 0) {
        return;
    }
    std::string keys;
    std::string clicks;
    for (unsigned index = 0; index < recorded_input_count; index++) {
        const RecordedInput &entry = recorded_inputs[index];
        /* `to_frame` in the spec is exclusive, and it is the frame the release was *seen* on: the
         * switch pushes the up event there, so the press is down for [from, to). A press and release
         * inside one frame would otherwise write an empty range, so it keeps one frame. */
        const unsigned long long to_frame =
            (entry.to_frame > entry.from_frame) ? (unsigned long long)entry.to_frame
                                                : (unsigned long long)entry.from_frame + 1;
        char spec[64];
        if (entry.mouse) {
            if (entry.held) {
                std::snprintf(spec, sizeof spec, "%.0f,%.0f@%llu", static_cast<double>(entry.x),
                              static_cast<double>(entry.y), (unsigned long long)entry.from_frame);
            } else {
                std::snprintf(spec, sizeof spec, "%.0f,%.0f@%llu-%llu", static_cast<double>(entry.x),
                              static_cast<double>(entry.y), (unsigned long long)entry.from_frame,
                              to_frame);
            }
        } else {
            if (entry.held) {
                std::snprintf(spec, sizeof spec, "%d@%llu", entry.code,
                              (unsigned long long)entry.from_frame);
            } else {
                std::snprintf(spec, sizeof spec, "%d@%llu-%llu", entry.code,
                              (unsigned long long)entry.from_frame, to_frame);
            }
        }
        std::string &list = entry.mouse ? clicks : keys;
        if (!list.empty()) {
            list.push_back(';');
        }
        list += spec;
    }
    std::fprintf(stderr, "live: input-trace: %u presses; replay this navigation with\n", recorded_input_count);
    if (!clicks.empty()) {
        std::fprintf(stderr, "  W2048_LIVE_INPUT_PUSHCLICK=\"%s\"\n", clicks.c_str());
    }
    if (!keys.empty()) {
        std::fprintf(stderr, "  W2048_LIVE_INPUT_PUSHKEYS=\"%s\"\n", keys.c_str());
    }
}

static Uint64 live_touch_move_frame = ~0ull;

/* Window title: the present side (submit thread in async mode) formats a string about once a second
 * and parks it here; the thread that pumps SDL events (the guest thread, which also owns the nav
 * controller's title calls) applies it, so SDL_SetWindowTitle is only ever called from one thread. */
static std::mutex title_mutex;
static std::string title_pending;
static std::string title_nav_prefix;      /* set by the nav controller (recording mode); kept in front */
static bool title_dirty = false;
static bool title_trace = false;

/* SDL3 wants window calls and event pumping on the thread that created the window, which is the thread that ran
 * `w2048_live_start` (`g_main_thread_id`, set after the window exists). In runner-group mode (W2048_THREADS=rt) the frame
 * callback and touch/pad reads run on the render thread's host thread, so they must not poll or touch the window; the main
 * runner does both (`w2048_live_should_quit` is called every 65,536 blocks and whenever it has nothing to run). Cooperative
 * mode has one host thread, so this is always true there. */
static bool on_window_thread();

static void title_apply_pending() {
    if (!on_window_thread()) return;   /* stays dirty; the window thread applies it at its next poll */
    std::string t;
    {
        std::lock_guard<std::mutex> lock(title_mutex);
        if (!title_dirty) return;
        title_dirty = false;
        t = title_nav_prefix.empty() ? title_pending : title_nav_prefix + " | " + title_pending;
    }
    if (title_trace) std::fprintf(stderr, "title: %s\n", t.c_str());
    port::set_window_title(t.c_str());
}

static void title_set_nav_prefix(const char *t) {
    {
        std::lock_guard<std::mutex> lock(title_mutex);
        title_nav_prefix = t != nullptr ? t : "";
        title_dirty = true;
        if (title_pending.empty()) title_pending = "W2K48-RECOMP";
    }
    title_apply_pending();
}

/* Called per presented frame on the present side: cheap (a clock read) except once a second. */
static void title_on_presented(unsigned presented_total) {
    using tclock = std::chrono::steady_clock;
    static tclock::time_point t0 = tclock::now();
    static unsigned n0 = presented_total;
    static bool init = false;
    if (!init) { init = true; title_trace = std::getenv("W2048_TRACE_TITLE") != nullptr; t0 = tclock::now(); n0 = presented_total; return; }
    const auto now = tclock::now();
    const double dt = std::chrono::duration<double>(now - t0).count();
    if (dt < 1.0) return;
    const double fps = (presented_total - n0) / dt;
    t0 = now;
    n0 = presented_total;
    char buf[320];
    std::snprintf(buf, sizeof buf, "W2K48-RECOMP | Vulkan | %.1f FPS (%.1f ms) | %s", fps,
                  fps > 0.0 ? 1000.0 / fps : 0.0, port::graphics_summary());
    std::lock_guard<std::mutex> lock(title_mutex);
    title_pending = buf;
    title_dirty = true;
}

static bool on_window_thread() {
    return g_main_thread_id == pthread_t{} || pthread_equal(pthread_self(), g_main_thread_id);
}

static void poll_live_events() {
    if (!on_window_thread()) return;
    title_apply_pending();
    {
        static bool window_logged = false;
        if (!window_logged && tally.frames >= 30) {
            window_logged = true;
            port::log_window_size();
        }
    }
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            live_quit_requested = true;
            break;
        case SDL_EVENT_KEY_DOWN:
            /* Recording hotkeys (nav.py record): F9 is a jitter mark that halts nothing, F8 the old
             * checkpoint (a halt on replay), F10 finishes. */
            if (event.key.scancode == SDL_SCANCODE_F9) {
                nav::NavController::instance().record_marker("jitter", tally.frames);
                break;
            } else if (event.key.scancode == SDL_SCANCODE_F8) {
                nav::NavController::instance().record_marker("checkpoint", tally.frames);
                break;
            } else if (event.key.scancode == SDL_SCANCODE_F10) {
                /* Save-and-exit needs F10 twice within 2 s (online-52): one stray press only arms it. */
                static Uint64 f10_armed_ms = 0;
                const Uint64 now_ms = SDL_GetTicks();
                if (f10_armed_ms == 0 || now_ms - f10_armed_ms > 2000) {
                    f10_armed_ms = now_ms;
                    std::fprintf(stderr, "live: F10 pressed - press F10 again within 2 s to save and exit\n");
                    break;
                }
                nav::NavController::instance().record_marker("finish", tally.frames);
                live_quit_requested = true;
                break;
            }
            if (event.key.scancode < SDL_SCANCODE_COUNT) {
                key_state[event.key.scancode] = true;
                if (!event.key.repeat) {
                    input_trace_record(false, static_cast<int>(event.key.scancode), 0.0f, 0.0f, true,
                                       tally.frames);
                    nav::NavController::instance().record_input_event("key", static_cast<int>(event.key.scancode),
                                                                      0.0f, 0.0f, true, tally.frames);
                }
            }
            break;
        case SDL_EVENT_KEY_UP:
            if (event.key.scancode == SDL_SCANCODE_F8 || event.key.scancode == SDL_SCANCODE_F9 ||
                event.key.scancode == SDL_SCANCODE_F10) {
                break;
            }
            if (event.key.scancode < SDL_SCANCODE_COUNT) {
                key_state[event.key.scancode] = false;
                input_trace_record(false, static_cast<int>(event.key.scancode), 0.0f, 0.0f, false,
                                   tally.frames);
                nav::NavController::instance().record_input_event("key", static_cast<int>(event.key.scancode),
                                                                  0.0f, 0.0f, false, tally.frames);
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (event.button.button == SDL_BUTTON_LEFT) {
                live_touch.down = true;
                live_touch.x = event.button.x;
                live_touch.y = event.button.y;
                live_touch_trace("down", event.button.x, event.button.y);
                input_trace_record(true, 0, event.button.x, event.button.y, true, tally.frames);
                nav::NavController::instance().record_input_event("touch", 0, event.button.x, event.button.y,
                                                                  true, tally.frames);
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (event.button.button == SDL_BUTTON_LEFT) {
                live_touch_trace("up", event.button.x, event.button.y);
                input_trace_record(true, 0, event.button.x, event.button.y, false, tally.frames);
                nav::NavController::instance().record_input_event("touch", 0, event.button.x, event.button.y,
                                                                  false, tally.frames);
                live_touch.down = false;
            }
            break;
        case SDL_EVENT_MOUSE_MOTION:
            /* A drag is a moving touch. `SDL_EVENT_MOUSE_MOTION` also arrives with no button held,
             * which is a cursor over the window and not a touch at all. */
            if (live_touch.down) {
                live_touch.x = event.motion.x;
                live_touch.y = event.motion.y;
                /* One recorded sample per frame while the button is held: a drag is a path, and the
                 * replay (Touch.move) needs its shape, not every mouse event. */
                if (live_touch_move_frame != tally.frames) {
                    live_touch_move_frame = tally.frames;
                    nav::NavController::instance().record_input_event("touch_move", 0, event.motion.x,
                                                                      event.motion.y, true, tally.frames);
                }
            }
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            /* Without this a key held at the moment of an alt-tab stays down for ever, and the
             * guest sees a pad nobody is touching. The same applies to a click that leaves the
             * window: the button-up goes to whoever grabbed the pointer, not to us. */
            std::fprintf(stderr, "live: window focus lost at frame %llu: held keys released (a recording sees them go up)\n",
                         (unsigned long long)tally.frames);
            std::memset(key_state, 0, sizeof key_state);
            live_touch.down = false;
            break;
        default:
            break;
        }
    }
}

void update_live_input() {
    if (tally.frames == 0) {
        poll_live_events();
    }
    uint32_t buttons = 0;
    uint8_t lx = 128, ly = 128, rx = 128, ry = 128;

    /* Gamepad handling. Enumerating devices is not free (it allocates a list and may touch
     * udev), and the guest can poll input more often than frames, so a retry is throttled. */
    if (live_gamepad != nullptr && !SDL_GamepadConnected(live_gamepad)) {
        SDL_CloseGamepad(live_gamepad);
        live_gamepad = nullptr;
    }
    /* `W2048_LIVE_NO_GAMEPAD=1` (online-51): never open a real gamepad - for the extra instances of a multi-instance test, so
     * that a pad in the user's hands steers only the windowed one (a headless instance has no keyboard focus anyway). */
    static const bool no_gamepad = [] { const char *e = std::getenv("W2048_LIVE_NO_GAMEPAD"); return e != nullptr && e[0] != '\0' && e[0] != '0'; }();
    if (!no_gamepad && live_gamepad == nullptr && SDL_GetTicks() >= next_gamepad_scan_ms) {
        next_gamepad_scan_ms = SDL_GetTicks() + 1000;
        int count = 0;
        SDL_JoystickID *gamepads = SDL_GetGamepads(&count);
        if (gamepads != nullptr) {
            if (count > 0) {
                live_gamepad = SDL_OpenGamepad(gamepads[0]);
            }
            SDL_free(gamepads);
        }
    }
    /* `W2048_LIVE_GAMEPAD_FOCUS=1` (online-52): the real pad drives this window only while it has input focus (several
     * windows on one desktop, one pad). Without focus the pad reads as released. */
    static const bool pad_focus_rule = [] { const char *e = std::getenv("W2048_LIVE_GAMEPAD_FOCUS"); return e != nullptr && e[0] != '\0' && e[0] != '0'; }();
    const bool pad_unfocused = pad_focus_rule && (SDL_GetKeyboardFocus() == nullptr);   /* this process has one window */
    if (live_gamepad != nullptr && !pad_unfocused) {
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_BACK)) buttons |= VITA_CTRL_SELECT;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_START)) buttons |= VITA_CTRL_START;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_DPAD_UP)) buttons |= VITA_CTRL_UP;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) buttons |= VITA_CTRL_RIGHT;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_DPAD_DOWN)) buttons |= VITA_CTRL_DOWN;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_DPAD_LEFT)) buttons |= VITA_CTRL_LEFT;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) buttons |= VITA_CTRL_LTRIGGER;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) buttons |= VITA_CTRL_RTRIGGER;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_NORTH)) buttons |= VITA_CTRL_TRIANGLE;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_EAST)) buttons |= VITA_CTRL_CIRCLE;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_SOUTH)) buttons |= VITA_CTRL_CROSS;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_WEST)) buttons |= VITA_CTRL_SQUARE;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_GUIDE)) buttons |= VITA_CTRL_PSBUTTON;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_LEFT_STICK)) buttons |= VITA_CTRL_L3;
        if (SDL_GetGamepadButton(live_gamepad, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) buttons |= VITA_CTRL_R3;

        /* The Vita has no L2/R2: the analog triggers map to nothing (ANOM-088). */

        lx = map_sdl_axis(SDL_GetGamepadAxis(live_gamepad, SDL_GAMEPAD_AXIS_LEFTX));
        ly = map_sdl_axis(SDL_GetGamepadAxis(live_gamepad, SDL_GAMEPAD_AXIS_LEFTY));
        rx = map_sdl_axis(SDL_GetGamepadAxis(live_gamepad, SDL_GAMEPAD_AXIS_RIGHTX));
        ry = map_sdl_axis(SDL_GetGamepadAxis(live_gamepad, SDL_GAMEPAD_AXIS_RIGHTY));
    }

    /* Keyboard handling. The face-button letters follow the *shape* of the Vita's diamond rather
     * than a QWERTY game's habit, which is why the four are not the obvious WASD cluster:
     *
     *      Cross    Space (and the pad's south button)
     *      Circle   Backspace, Escape
     *      Square   X
     *      Triangle Y
     *      d-pad    Arrow keys
     *      Start    Return / Enter        Select  Tab / Right Shift
     *      L1/R1 Q/E   L2/R2 U/O   L3/R3 F/H   PS  P
     *
     * `Z`, `C` and `V` remain aliases for Square, Circle and Triangle from the first version of this
     * table; `X` moved from Cross to Square when the interactive window became a supported way to
     * play, so Cross is Space (the pad's A is the other way to press it). Escape is a Circle press,
     * not a quit: a window has a close button and SIGINT already exits (see terminate_handler).
     *
     * A key *state* is read, not an event, so a press is visible for as long as it is held - which
     * is what the guest's `sceCtrlReadBufferPositive` samples. */
    {
        auto key_down = [&](SDL_Scancode sc) -> bool {
            return static_cast<int>(sc) < SDL_SCANCODE_COUNT && key_state[sc];
        };
        if (key_down(SDL_SCANCODE_SPACE)) buttons |= VITA_CTRL_CROSS;
        if (key_down(SDL_SCANCODE_BACKSPACE) || key_down(SDL_SCANCODE_ESCAPE)) {
            buttons |= VITA_CTRL_CIRCLE;
        }
        if (key_down(SDL_SCANCODE_X) || key_down(SDL_SCANCODE_Z)) buttons |= VITA_CTRL_SQUARE;
        if (key_down(SDL_SCANCODE_Y) || key_down(SDL_SCANCODE_V)) buttons |= VITA_CTRL_TRIANGLE;
        if (key_down(SDL_SCANCODE_C)) buttons |= VITA_CTRL_CIRCLE;
        if (key_down(SDL_SCANCODE_RETURN) || key_down(SDL_SCANCODE_KP_ENTER)) buttons |= VITA_CTRL_START;
        if (key_down(SDL_SCANCODE_TAB) || key_down(SDL_SCANCODE_RSHIFT)) buttons |= VITA_CTRL_SELECT;
        if (key_down(SDL_SCANCODE_UP)) buttons |= VITA_CTRL_UP;
        if (key_down(SDL_SCANCODE_RIGHT)) buttons |= VITA_CTRL_RIGHT;
        if (key_down(SDL_SCANCODE_DOWN)) buttons |= VITA_CTRL_DOWN;
        if (key_down(SDL_SCANCODE_LEFT)) buttons |= VITA_CTRL_LEFT;
        if (key_down(SDL_SCANCODE_Q)) buttons |= VITA_CTRL_LTRIGGER;
        if (key_down(SDL_SCANCODE_E)) buttons |= VITA_CTRL_RTRIGGER;
        if (key_down(SDL_SCANCODE_F)) buttons |= VITA_CTRL_L3;
        if (key_down(SDL_SCANCODE_H)) buttons |= VITA_CTRL_R3;
        if (key_down(SDL_SCANCODE_P)) buttons |= VITA_CTRL_PSBUTTON;
    }

    /* Test override. */
    const char *const test_env = std::getenv("W2048_LIVE_INPUT_TEST");
    if (test_env != nullptr && test_env[0] != '\0' && test_env[0] != '0') {
        if (!input_test_override_logged) {
            std::fprintf(stderr, "live: input test override active (forcing CROSS)\n");
            input_test_override_logged = true;
        }
        buttons |= VITA_CTRL_CROSS;
    }

    /* Programmatic nav input injection. */
    if (nav::NavController::instance().is_active()) {
        const auto &nav_in = nav::NavController::instance().input_state();
        buttons |= nav_in.buttons;
        if (nav_in.lx != 128) lx = nav_in.lx;
        if (nav_in.ly != 128) ly = nav_in.ly;
        if (nav_in.rx != 128) rx = nav_in.rx;
        if (nav_in.ry != 128) ry = nav_in.ry;
    }

    live_input.buttons = buttons;
    live_input.lx = lx;
    live_input.ly = ly;
    live_input.rx = rx;
    live_input.ry = ry;

    /* Tracing. */
    if (!trace_input_inited) {
        const char *const env = std::getenv("W2048_TRACE_INPUT");
        trace_input_enabled = (env != nullptr && env[0] != '\0' && env[0] != '0');
        trace_input_inited = true;
    }
    if (trace_input_enabled && trace_input_count < 200) {
        if (buttons != trace_last_buttons || lx != trace_last_lx || ly != trace_last_ly || rx != trace_last_rx || ry != trace_last_ry) {
            std::fprintf(stderr, "input: buttons 0x%x sticks %u/%u/%u/%u\n", buttons, (unsigned)lx, (unsigned)ly, (unsigned)rx, (unsigned)ry);
            trace_input_count++;
            trace_last_buttons = buttons;
            trace_last_lx = lx;
            trace_last_ly = ly;
            trace_last_rx = rx;
            trace_last_ry = ry;
        }
    }
}
} // namespace

/* The host audio sink's state. It sits here, outside the `extern "C"` block below, because it is a
 * C++ type with a destructor-free but still typed stream pointer; the C API at the bottom of this
 * file is only the seam the runtime calls. */
namespace {

struct AudioSinkState {
    SDL_AudioStream *stream = nullptr;
    unsigned frequency = 0;
    unsigned channels = 0;
    unsigned frames = 0;
    unsigned long long accepted = 0;
    unsigned long long bytes = 0;
    int deepest_ms = 0;
} audio_sink;

} // namespace

extern "C" {

/* The failure address is useless without its caller, and the host has no debugger. */
static void trap_handler(int sig) {
    (void)sig;
    const char msg[] = "port: SIGTRAP, backtrace follows\n";
    if (write(STDERR_FILENO, msg, sizeof(msg) - 1) < 0) {}
    void *frames[64];
    const int count = backtrace(frames, 64);
    backtrace_symbols_fd(frames, count, STDERR_FILENO);
    std::signal(SIGTRAP, SIG_DFL);
    std::raise(SIGTRAP);
}

/* A live run has to die when it is told to. `timeout` sends SIGTERM and does not escalate on its
 * own, so a process that catches it and keeps going outlives its own timeout - and the same
 * applies to Ctrl-C and to `kill`. Exit from the handler instead: there is nothing to flush that a
 * run's report would not also print, and the replay tool already does exactly this (it learned the
 * same lesson with three orphaned replays). */
static void terminate_handler(int sig) {
    (void)sig;
    if (live_quit_requested) {
        std::_Exit(1);
    }
    live_quit_requested = true;
}

/* `W2048_LIVE_PUSH_CLOSE=<ms>`: ask the window to close from a timer, `ms` of wall time into the run.
 * That is the one path the frame boundary cannot prove - it pushes the same event the title bar's X
 * does, from outside the frame loop, on SDL's timer thread - and it is what a run needs to check that
 * the close *is seen* between frames rather than only when the guest happens to present. The
 * callback returns 0, so the timer fires once. */
static Uint32 SDLCALL push_close_timer(void *, SDL_TimerID, Uint32) {
    SDL_Event event;
    SDL_zero(event);
    event.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
    if (!SDL_PushEvent(&event)) {
        std::fprintf(stderr, "live: push-close: SDL_PushEvent failed: %s\n", SDL_GetError());
    } else {
        std::fprintf(stderr, "live: push-close: close requested\n");
    }
    return 0;
}

static void push_close_arm() {
    const char *const spec = std::getenv("W2048_LIVE_PUSH_CLOSE");
    if (spec == nullptr || spec[0] == '\0') {
        return;
    }
    const Uint32 delay = static_cast<Uint32>(std::strtoul(spec, nullptr, 10));
    if (delay == 0) {
        return;
    }
    if (SDL_AddTimer(delay, push_close_timer, nullptr) == 0) {
        std::fprintf(stderr, "live: push-close: SDL_AddTimer failed: %s\n", SDL_GetError());
        return;
    }
    std::fprintf(stderr, "live: push-close: closing the window after %u ms\n", delay);
}

void w2048_live_set_release(int release) {
    g_release_profile = release != 0;
}

/* 1 when the renderer maps guest memory (Vita3K's memory-mapping method is not Disabled), i.e. when it
 * resolves visibility queries and writes their results back into guest memory by itself. */
int w2048_live_visibility_results(void) {
    return session != nullptr && session->renderer != nullptr && session->renderer->features.enable_memory_mapping ? 1 : 0;
}

int w2048_live_start(const char *assets_dir) {
    if (session != nullptr) {
        return 1;
    }
    {
        auto on = [] (const char *name) {
            const char *const v = std::getenv(name);
            return v != nullptr && v[0] != '\0' && v[0] != '0';
        };
        /* W2048_TEST_STALE_BUF_AT=<frame>: the coherence check's own forced test (reference profile only). */
    if (!g_release_profile) {
        if (const char *const v = std::getenv("W2048_TEST_STALE_BUF_AT"); v != nullptr && v[0] != '\0') {
            w2048_coherence_test_frame.store(static_cast<unsigned>(std::strtoul(v, nullptr, 0)));
        }
    }
    g_submit_timer_on = !g_release_profile || on("W2048_TRACE_SUBMIT_SPIKES") || on("W2048_SUBMIT_TIMER");
    }
    std::signal(SIGTERM, terminate_handler);
    std::signal(SIGINT, terminate_handler);
    const char *const live_window_env = std::getenv("W2048_LIVE_WINDOW");
    const bool show_window = (live_window_env != nullptr && live_window_env[0] != '\0' && live_window_env[0] != '0');
    const char *const trace_trap_env = std::getenv("W2048_TRACE_TRAP");
    if (trace_trap_env != nullptr && trace_trap_env[0] != '\0' && std::strcmp(trace_trap_env, "0") != 0) {
        std::signal(SIGTRAP, trap_handler);
    }
    session = port::create_session(assets_dir != nullptr ? assets_dir : "", show_window, w2048_cache_dir());
    if (session == nullptr) {
        std::fprintf(stderr, "live: renderer session did not come up\n");
        return 0;
    }
    if (show_window) {
        std::fprintf(stderr, "live: window created (visible)\n");
    }
    push_close_arm();
    /* The runtime owns every byte of the region - its own loader writes the image, its own heap
     * carves it up - so the port's page allocator has to agree, or every guest page still looks
     * "free" and the renderer refuses to read vertex streams out of it ("does not fit loaded
     * pages", and a draw that uploads nothing). One allocation of the whole region says exactly
     * that: nobody else is handing these pages out. */
    resources = new port::Resources();
    resources->trust_guest_memory = true;
    record_cost_on = std::getenv("W2048_TRACE_RECORD_COST") != nullptr
                     && std::getenv("W2048_TRACE_RECORD_COST")[0] != '\0'
                     && std::getenv("W2048_TRACE_RECORD_COST")[0] != '0';
    if (port::live_time_active()) {
        port::live_time_clear();
        live_time_totals = LiveTimeTotals{};
        live_time_totals.started = std::chrono::steady_clock::now();
        live_time_totals.have_start = true;
    }
    nav::NavController::instance().init();
    g_main_thread_id = pthread_self();
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = watchdog_sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    /* SA_RESTART: an interrupted read(2)/fread in the guest thread must resume, not come back short. */
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, nullptr);
    {   /* First backtrace() call loads libgcc via dlopen (malloc); do it here, not in the handler. */
        void *warm[2];
        (void)backtrace(warm, 2);
    }
    g_watchdog_running = true;
    watchdog_ping("started");
    g_watchdog_thread = std::thread([]() {
        int stall_seconds = 0;
        bool stall_instruments_done = false;
        int stall_episodes = 0;                     /* hook + screenshot at most 5 times per run: a starvation that oscillates must not fill the disk */
        while (g_watchdog_running.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (!g_watchdog_running.load(std::memory_order_relaxed)) break;

            const uint32_t frame = g_watchdog_frame.load(std::memory_order_relaxed);
            if (frame == 0) continue;

            const auto now = std::chrono::steady_clock::now();
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
            const auto last_ms = g_watchdog_last_activity_ms.load(std::memory_order_acquire);
            if (last_ms == 0) continue;

            const auto diff_ms = now_ms - last_ms;
            if (diff_ms >= 3000) {
                stall_seconds += 1;
                const char *stage = g_watchdog_stage.load(std::memory_order_relaxed);
                if (stall_seconds % 3 == 0) {
                    std::fprintf(stderr,
                        "[watchdog-stall] STALL DETECTED! No activity for %.1f s (frame: %u, stage: \"%s\")\n",
                        diff_ms / 1000.0, frame, stage ? stage : "unknown");
                    const unsigned last_op = g_last_submitted_opcode.load(std::memory_order_relaxed);
                    const unsigned last_kind = g_last_submitted_kind.load(std::memory_order_relaxed);
                    const int last_st = g_last_submitted_state_id.load(std::memory_order_relaxed);
                    const uint64_t sub_count = g_last_submit_count.load(std::memory_order_relaxed);
                    std::fprintf(stderr,
                        "[watchdog-stall] Last submit #%llu: op %u (%s), kind %u, state %d (%s)\n",
                        (unsigned long long)sub_count, last_op, command_opcode_name(last_op),
                        last_kind, last_st, gxm_state_name(last_st));

                    uint32_t pc = 0, lr = 0, tid = 0;
                    int tstate = 0;
                    const char *hle = nullptr;
                    const char *tname = w2048_guest_diag(&pc, &lr, &hle, &tid, &tstate);
                    std::fprintf(stderr,
                        "[watchdog-stall] Guest thread \"%s\" (id %u, state %d): PC=0x%08x, LR=0x%08x, HLE=\"%s\"\n",
                        tname, tid, tstate, pc, lr, hle ? hle : "(none)");
                    w2048_guest_dump_threads();
                    async_watchdog_dump();
                    {   /* NGS state: rising updates between two reports = starvation, frozen = a hang inside one update */
                        static std::uint64_t prev_updates = 0;
                        std::uint64_t n_last = 0, n_max = 0, n_all = 0, n_act = 0, n_guard = 0, run_max = 0;
                        const std::uint64_t now_updates = ngs_update_count();
                        ngs_update_stats(&n_last, nullptr, &n_all, &n_act, &n_guard);
                        const std::uint64_t behind = hle_audio_out_behind(&run_max);
                        std::fprintf(stderr,
                            "[watchdog-stall] NGS: %llu updates (%+lld since the previous stall report: %s), last update %llu us, longest ever %llu us, "
                            "%llu voices playing, %llu guard hits; audio-out lag %lld us, %llu late loud calls (longest streak %llu); corrupt hits so far: ",
                            static_cast<unsigned long long>(now_updates), static_cast<long long>(now_updates - prev_updates),
                            prev_updates == 0 ? "first report" : (now_updates == prev_updates ? "FROZEN, no update completed" : "advancing"),
                            static_cast<unsigned long long>(n_last), static_cast<unsigned long long>(n_all),
                            static_cast<unsigned long long>(n_act), static_cast<unsigned long long>(n_guard),
                            static_cast<long long>(hle_audio_out_lag_us()), static_cast<unsigned long long>(behind),
                            static_cast<unsigned long long>(run_max));
                        unsigned long long cor = 0;
                        for (int c = 0; c < CC_COUNT; c++) cor += corrupt_class_count(c);
                        std::fprintf(stderr, "%llu\n", cor);
                        {
                            const std::uint64_t inflight = ngs_update_inflight_us();
                            if (inflight != 0) std::fprintf(stderr, "[watchdog-stall] NGS: a sceNgsSystemUpdate has been IN PROGRESS for %.1f s (reading a: a hung update)\n", inflight / 1e6);
                            else std::fprintf(stderr, "[watchdog-stall] NGS: no update in progress (reading b if the audio thread is busy elsewhere: see its lag/abeh above)\n");
                        }
                        prev_updates = now_updates;
                    }
                    std::fflush(stderr);
                    instr::flight_flush();
                    if (!stall_instruments_done && stall_episodes < 5) {
                        stall_instruments_done = true;
                        stall_episodes++;
                        instr::run_stall_hook(frame);
                        /* Opt-in: W2048_TRACE_STALL=1 (screenshots in <log dir>/stall) or W2048_STALL_DIR=<dir>. */
                        const char *ts = std::getenv("W2048_TRACE_STALL");
                        const char *sd = std::getenv("W2048_STALL_DIR");
                        const bool stall_files = (ts != nullptr && ts[0] != '\0' && ts[0] != '0') || (sd != nullptr && sd[0] != '\0');
                        if (stall_files && (std::getenv("W2048_STALL_SHOT") == nullptr || std::getenv("W2048_STALL_SHOT")[0] != '0')) {
                            /* A readback of the swapchain images on a side thread: if the stall is inside the renderer
                             * the thread may hang with it, which is why it is not the watchdog thread. */
                            std::thread([frame]() {
                                /* after the hook child has finished (its perf profile must not contain this readback), at most 60 s */
                                for (int i = 0; i < 600 && instr::g_hook_child.load() != 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                                const char *d = std::getenv("W2048_STALL_DIR");
                                const std::string dir = (d != nullptr && d[0] != '\0') ? d : w2048_log_path("stall");
                                std::error_code ec;
                                std::filesystem::create_directories(dir, ec);
                                const std::string prefix = dir + "/stall-f" + std::to_string(frame);
                                std::string report;
                                try {
                                    const bool ok = port::measure_swapchain(*session, &prefix, report, ".png");
                                    std::fprintf(stderr, "[watchdog-stall] swapchain screenshot %s.swap*.png: %s%s\n", prefix.c_str(), report.c_str(), ok ? "" : " (failed)");
                                } catch (...) {
                                    std::fprintf(stderr, "[watchdog-stall] swapchain screenshot threw\n");
                                }
                            }).detach();
                        }
                    }

                    if (g_main_thread_id) {
                        pthread_kill(g_main_thread_id, SIGUSR1);
                    }
                }
            } else {
                stall_seconds = 0;
                stall_instruments_done = false;
            }
            instr::reap_hook();
            instr::flight_flush();
        }
    });
    instr::install_sink();
    if (const char *hook = std::getenv("W2048_STALL_HOOK")) {
        if (hook[0]) prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);   /* lets the hook's gdb attach under ptrace_scope 1 (a per-process setting, not a system one) */
    }
    async_start();
    return 1;
}

/* One record, exactly as the capture writer sees it: the runtime calls this from the same place it
 * writes capture records, so a live run and a capture carry the same stream. */
/* The sync opcodes name guest sync objects, and a guest sync object in this runtime is a fabricated
 * struct, not the constructed host object the renderer expects: submitting one hands the renderer a
 * `std::mutex` made of whatever bytes are there. A replay skips them for the same reason
 * (`REPLAY_SKIP_OPCODES=13,14`, which still renders the emulator's own capture to 11.7%), so a live
 * run skips them unless asked not to. */
static bool skip_by_default(unsigned opcode) {
    return opcode == 13 /* SignalSyncObject */ || opcode == 14 /* WaitSyncObject */;
}

/* W2048_LIVE_SKIP=4,11 ...: drop opcodes from the live stream, the same instrument the replay tool has
 * (REPLAY_SKIP_OPCODES). It is how a device loss gets attributed to a command instead of guessed at. */
static bool skip_by_request(unsigned opcode) {
    static const char *const list = std::getenv("W2048_LIVE_SKIP");   /* once: this runs per record */
    if (list == nullptr) {
        return false;
    }
    char wanted[128];
    std::snprintf(wanted, sizeof wanted, "%u", opcode);
    const std::string haystack = std::string(",") + list + ",";
    return haystack.find(std::string(",") + wanted + ",") != std::string::npos;
}

static bool frame_is_listed(const char* list, unsigned frame) {
    if (list == nullptr) {
        return false;
    }
    const char* at = list;
    while (*at != 0) {
        while (*at == ',' || *at == ' ') {
            at++;
        }
        if (*at == 0) {
            break;
        }
        char* end = nullptr;
        const unsigned long value = std::strtoul(at, &end, 10);
        if (end == at) {
            break;                      /* not a number: stop rather than spin */
        }
        if (static_cast<unsigned>(value) == frame) {
            return true;
        }
        at = end;
    }
    return false;
}


/* ---- W2048_TRACE_SUBMIT_SPIKES=1 (task 15b): what is inside a slow submit.
 * Per frame, time per (opcode, state) key, the program-prepare time, and every record over 1 ms with
 * its phase split (build / submit / process_batches / post) and a description (texture size+format,
 * program address) and whether this is the first time the run saw that texture/program record.
 * A frame whose submit exceeds 10 ms prints one block to stderr. A sampler thread signals the
 * submitting thread (SIGUSR2) while one record has run for over 1.5 ms and stores backtrace()s, so
 * the time inside the vendored renderer (pipeline build, fence waits, queue submit) is attributed
 * without editing it. Off: one predictable branch per record. */
struct SpikeSlot {
    unsigned op = ~0u;
    int state = -1;
    unsigned f_count = 0; double f_ms = 0.0;      /* this frame */
    unsigned long long t_count = 0; double t_ms = 0.0;      /* all frames */
    unsigned long long s_count = 0; double s_ms = 0.0;      /* spike frames */
};
struct SpikeHeavy {
    unsigned seq; unsigned op; int state; double ms; double ph[4]; double prep; int first; char desc[120];
};
struct SpikeSample { unsigned frame; unsigned seq; unsigned op; int state; float at_ms; int n; void *pc[26]; };
static bool spike_on = false;
static SpikeSlot spike_slots[64];
static SpikeHeavy spike_heavy[40];
static unsigned spike_nheavy = 0, spike_heavy_dropped = 0;
static unsigned spike_seq = 0;
static unsigned long long spike_frames = 0, spike_spike_frames = 0;
static double spike_f_prep = 0.0, spike_t_prep = 0.0, spike_s_prep = 0.0;
static std::unordered_set<unsigned long long> spike_seen;
static std::atomic<long long> spike_start_ns{0};
static std::atomic<unsigned> spike_cur_frame{0}, spike_cur_seq{0}, spike_cur_op{0};
static std::atomic<int> spike_cur_state{-1};
static std::atomic<unsigned> spike_nsamples{0};
static SpikeSample spike_samples[1024];
static pthread_t spike_target;
static std::atomic<bool> spike_target_set{false};

static long long spike_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void spike_handler(int) {
    const long long start = spike_start_ns.load(std::memory_order_relaxed);
    if (start == 0) {
        return;
    }
    const unsigned i = spike_nsamples.fetch_add(1, std::memory_order_relaxed) % 1024;
    SpikeSample &sample = spike_samples[i];
    sample.frame = spike_cur_frame.load(std::memory_order_relaxed);
    sample.seq = spike_cur_seq.load(std::memory_order_relaxed);
    sample.op = spike_cur_op.load(std::memory_order_relaxed);
    sample.state = spike_cur_state.load(std::memory_order_relaxed);
    sample.at_ms = static_cast<float>((spike_now_ns() - start) / 1e6);
    sample.n = backtrace(sample.pc, 26);
}

static void spike_init() {
    const char *const env = std::getenv("W2048_TRACE_SUBMIT_SPIKES");
    spike_on = env != nullptr && env[0] != '\0' && env[0] != '0';
    if (!spike_on) {
        return;
    }
    port::g_submit_phase_on = true;
    void *prime[4];
    backtrace(prime, 4);
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = spike_handler;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR2, &sa, nullptr);
    std::thread([] {
        long long last = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::microseconds(250));
            const long long start = spike_start_ns.load(std::memory_order_relaxed);
            if (start == 0 || !spike_target_set.load(std::memory_order_acquire)) {
                continue;
            }
            const long long now = spike_now_ns();
            if (now - start > 1500000 && now - last > 1000000) {
                last = now;
                pthread_kill(spike_target, SIGUSR2);
            }
        }
    }).detach();
}

static SpikeSlot &spike_slot(unsigned op, int state) {
    for (SpikeSlot &slot : spike_slots) {
        if (slot.op == op && slot.state == state) return slot;
        if (slot.op == ~0u) { slot.op = op; slot.state = state; return slot; }
    }
    return spike_slots[63];
}

static void spike_symbolize(void *pc, char *out, size_t n) {
    Dl_info info;
    if (dladdr(pc, &info) != 0 && info.dli_sname != nullptr) {
        int status = 0;
        char *const dem = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &status);
        std::snprintf(out, n, "%.90s", dem != nullptr ? dem : info.dli_sname);
        std::free(dem);
    } else if (dladdr(pc, &info) != 0 && info.dli_fname != nullptr) {
        const char *base = std::strrchr(info.dli_fname, '/');
        std::snprintf(out, n, "%s+0x%llx", base != nullptr ? base + 1 : info.dli_fname,
                      static_cast<unsigned long long>(reinterpret_cast<char *>(pc) - static_cast<char *>(info.dli_fbase)));
    } else {
        std::snprintf(out, n, "%p", pc);
    }
}

static void spike_frame_end(double submit_ms, unsigned frame) {
    spike_frames++;
    const bool big = submit_ms >= 10.0;
    if (big) {
        spike_spike_frames++;
        std::fprintf(stderr, "[submit-spike] frame %u: submit %.1f ms, program-prepare %.1f ms\n", frame,
                     submit_ms, spike_f_prep);
        SpikeSlot *order[64];
        unsigned count = 0;
        for (SpikeSlot &slot : spike_slots) {
            if (slot.op != ~0u && slot.f_count) order[count++] = &slot;
        }
        std::sort(order, order + count, [](SpikeSlot *a, SpikeSlot *b) { return a->f_ms > b->f_ms; });
        for (unsigned i = 0; i < count && i < 6; i++) {
            std::fprintf(stderr, "  key %s/%s: %u rec, %.2f ms\n", command_opcode_name(order[i]->op),
                         order[i]->state >= 0 ? gxm_state_name(order[i]->state) : "-", order[i]->f_count,
                         order[i]->f_ms);
        }
        for (unsigned i = 0; i < spike_nheavy; i++) {
            const SpikeHeavy &h = spike_heavy[i];
            std::fprintf(stderr,
                         "  heavy #%u %s/%s %.2f ms (build %.2f submit %.2f process %.2f post %.2f prep %.2f) first=%d | %s\n",
                         h.seq, command_opcode_name(h.op), h.state >= 0 ? gxm_state_name(h.state) : "-",
                         h.ms, h.ph[0], h.ph[1], h.ph[2], h.ph[3], h.prep, h.first, h.desc);
        }
        if (spike_heavy_dropped) std::fprintf(stderr, "  (+%u more heavy records not listed)\n", spike_heavy_dropped);
        const unsigned total_samples = spike_nsamples.load();
        for (unsigned k = 0; k < 1024 && k < total_samples; k++) {
            const SpikeSample &sm = spike_samples[k];
            if (sm.n < 3) continue;
            std::fprintf(stderr, "  sample rec#%u %s/%s +%.1f ms:", sm.seq, command_opcode_name(sm.op),
                         sm.state >= 0 ? gxm_state_name(sm.state) : "-", sm.at_ms);
            for (int j = 2; j < sm.n && j < 16; j++) {
                char sym[160];
                spike_symbolize(sm.pc[j], sym, sizeof sym);
                std::fprintf(stderr, " < %s", sym);
            }
            std::fprintf(stderr, "\n");
        }
    }
    for (SpikeSlot &slot : spike_slots) {
        if (slot.op == ~0u) break;
        slot.t_count += slot.f_count; slot.t_ms += slot.f_ms;
        if (big) { slot.s_count += slot.f_count; slot.s_ms += slot.f_ms; }
        slot.f_count = 0; slot.f_ms = 0.0;
    }
    spike_t_prep += spike_f_prep;
    if (big) spike_s_prep += spike_f_prep;
    spike_f_prep = 0.0;
    spike_nheavy = 0; spike_heavy_dropped = 0;
    spike_nsamples.store(0);
    std::memset(spike_samples, 0, sizeof spike_samples);
}

static void spike_report(std::FILE *out) {
    if (!spike_on) return;
    std::fprintf(out, "[submit-spike-total] frames %llu, spike frames (submit >= 10 ms) %llu, prep total %.1f ms, spike %.1f ms\n",
                 spike_frames, spike_spike_frames, spike_t_prep, spike_s_prep);
    for (const SpikeSlot &slot : spike_slots) {
        if (slot.op == ~0u) break;
        std::fprintf(out, "[submit-spike-total] key %s/%s total %llu rec %.1f ms | spike %llu rec %.1f ms\n",
                     command_opcode_name(slot.op), slot.state >= 0 ? gxm_state_name(slot.state) : "-",
                     slot.t_count, slot.t_ms, slot.s_count, slot.s_ms);
    }
}

static void spike_note(const port::CommandRecord &record, unsigned opcode, int state, double ms, double prep_ms) {
    int first = -1;
    if (opcode == 9u) {
        const auto st = port::state_id(record);
        if (st == static_cast<std::uint16_t>(renderer::GXMState::Texture)
            || st == static_cast<std::uint16_t>(renderer::GXMState::Program)) {
            const unsigned long long key = XXH_INLINE_XXH3_64bits(record.data.data(), 22);
            first = spike_seen.insert(key).second ? 1 : 0;
        }
    }
    if (ms >= 1.0) {
        if (spike_nheavy < 40) {
            SpikeHeavy &h = spike_heavy[spike_nheavy++];
            h.seq = spike_seq; h.op = opcode; h.state = state; h.ms = ms; h.prep = prep_ms; h.first = first;
            for (int i = 0; i < 4; i++) h.ph[i] = port::g_submit_phase_ms[i];
            port::describe_record(record, h.desc, sizeof h.desc);
        } else {
            spike_heavy_dropped++;
        }
    }
}

} // extern "C"

/* ------------------------------------------------------------------ async submit (task 18)
 *
 * `W2048_LIVE_ASYNC=1`: the renderer half of every guest call runs on one dedicated host thread (the
 * submit thread). The guest thread builds a job (a record that owns its data and aux, a frame end, an
 * ordered function) and appends it to a single-producer single-consumer ring; the thread executes them
 * in order. `W2048_LIVE_ASYNC_LOCKSTEP=1` publishes and waits after every job, so nothing overlaps and
 * the run is the synchronous one on another thread. Without lockstep, jobs are published at
 * SyncSurfaceData (end of scene), the frame end, every 64 jobs and before any wait, and the guest may
 * run `W2048_LIVE_ASYNC_DEPTH` frames ahead of the last retired FrameEnd (default 1: the game double-buffers its vertex data, task 18 step 5). Every wait is a
 * host block (spin, then condvar) at a fixed guest point: no fiber switch (DESIGN.md section 5).
 * Off (the default): nothing here runs and the synchronous path is untouched.
 * Ownership: the thread owns every Vulkan object, `tally`, `program_ready` and the pacing tracker;
 * the guest thread never touches them while the thread is running. */
namespace {

unsigned g_guest_frames = 0;   /* guest thread: frame_telem calls so far (tally.frames is the present side) */

struct Signal {
    std::atomic<std::uint64_t> v{0};
    std::atomic<int> sleepers{0};
    std::mutex m;
    std::condition_variable cv;
    void post(std::uint64_t nv) {
        v.store(nv, std::memory_order_seq_cst);
        wake();
    }
    void wake() {
        if (sleepers.load(std::memory_order_seq_cst) != 0) {
            std::lock_guard<std::mutex> guard(m);
            cv.notify_all();
        }
    }
    /* Spin on the predicate for `spin_us` (30 us overlapped; 400 us in lockstep, where a sleep costs a
     * futex wake on the critical path of every gap between records), then block. */
    template <class Pred> void wait(Pred pred, unsigned spin_us = 30) {
        const auto t0 = std::chrono::steady_clock::now();
        for (unsigned i = 0;; i++) {
            if (pred()) {
                return;
            }
            if ((i & 63u) == 63u
                && std::chrono::steady_clock::now() - t0 > std::chrono::microseconds(spin_us)) {
                break;
            }
            __builtin_ia32_pause();
        }
        std::unique_lock<std::mutex> lock(m);
        sleepers.fetch_add(1, std::memory_order_seq_cst);
        cv.wait(lock, pred);
        sleepers.fetch_sub(1, std::memory_order_seq_cst);
    }
};

enum class JobKind : std::uint8_t { Record, Fn, FrameEnd, Stop };

struct FrameJob {
    W2048LiveFrameTelemetry telem;
    bool has_telem = false;
    double input_ms = 0.0;
    double vblank_wait_ms = 0.0;
};

/* Verify mode (W2048_LIVE_ASYNC_VERIFY=1): a range the submit thread reads late, with the hash taken at enqueue. */
enum { VC_VTX = 0, VC_IDX = 1, VC_TEX = 2, VC_COUNT = 3 };
struct VItem {
    std::uint8_t cls = 0;
    std::uint32_t addr = 0, len = 0;
    std::uint64_t hash = 0;
    std::vector<std::uint8_t> copy;      /* the bytes at enqueue (vertex/index ranges up to 4 KB), for a mismatch report */
};

struct Job {
    JobKind kind = JobKind::Record;
    bool barrier = false;
    bool has_data = false;
    port::CommandRecord rec;
    std::vector<VItem> verify;           /* verify mode only: the late reads of this record (a Draw) */
    std::uint64_t vseq = 0;              /* guest enqueue seq of this record */
    unsigned vframe = 0;                 /* guest frame at enqueue */
    std::function<void()> fn;
    std::unique_ptr<FrameJob> frame;
};

enum { WAIT_DEPTH = 0, WAIT_GATE = 1, WAIT_BARRIER = 2, WAIT_NOTIF = 3 };

/* Per-job timing for the thread-time row uses the TSC (a clock_gettime pair per job cost about as much as
 * the handoff itself at ~4,000 jobs a frame); ticks are converted with the ratio measured at start-up. */
inline std::uint64_t tsc_now() { return __builtin_ia32_rdtsc(); }
double g_tsc_ns_per_tick = 0.0;
std::chrono::steady_clock::time_point g_tsc_t0;
std::uint64_t g_tsc_c0 = 0;
void tsc_calibrate_end() {
    const std::uint64_t c1 = tsc_now();
    const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - g_tsc_t0).count();
    g_tsc_ns_per_tick = (c1 > g_tsc_c0 && ns > 0) ? ns / static_cast<double>(c1 - g_tsc_c0) : 0.0;
}

struct AsyncState {
    bool on = false;
    bool lockstep = false;
    bool lockstep_strict = false;          /* LOCKSTEP=2: wait after every job */
    bool trace = false;
    unsigned depth = 1;                   /* 2 reads vertex streams a frame late (step 5 verify mode) */
    unsigned spin_us = 30;                 /* spin budget before a wait blocks */
    std::vector<Job> ring;
    std::uint64_t mask = 0;
    std::uint64_t enq = 0;                 /* guest thread: jobs written so far (= seq of the last) */
    std::uint64_t published_local = 0;     /* guest thread: last value posted to `work` */
    std::uint64_t frames_enq = 0;          /* guest thread: FrameEnd jobs written */
    std::uint64_t last_newframe_seq = 0;   /* guest thread: seq of the last NewFrame record */
    Signal work;                           /* v = published job count */
    Signal done;                           /* v = retired job count */
    std::atomic<std::uint64_t> frames_retired{0};
    std::atomic<bool> abort{false};
    std::atomic<bool> running{false};
    pthread_t thread{};
    bool thread_started = false;
    /* barriers pushed by the guest, executed by the thread (the step-4 check compares them with the census) */
    std::uint64_t barrier_enq = 0;
    std::atomic<std::uint64_t> barrier_exec{0};
    std::atomic<std::uint64_t> notif_waits{0}, notif_drains{0}, gate_waits{0};
    /* guest-thread wait time by cause (only when a wait actually blocked) and the submit thread's row */
    std::atomic<std::uint64_t> wait_ns[4]{};     /* depth, gate, barrier, notif */
    std::atomic<std::uint64_t> wait_cnt[4]{};
    std::atomic<std::uint64_t> busy_ns[3]{};     /* records, frame ends, other jobs */
    std::atomic<std::uint64_t> idle_ns{0};
    std::atomic<std::uint64_t> jobs_run{0};
    /* watchdog: what the submit thread is doing now, and what the guest is blocked on */
    std::atomic<std::uint64_t> cur_start_tsc{0};           /* 0 = between jobs (idle) */
    std::atomic<unsigned> cur_kind{0}, cur_op{0};
    std::atomic<int> cur_state{-1};
    std::atomic<int> gw_cause{-1};
    std::atomic<std::uint64_t> gw_tsc{0};
    std::atomic<std::uint64_t> head_pub{0};                /* the thread's next job index */
    unsigned test_stall_frame = 0;                         /* W2048_LIVE_ASYNC_TEST_STALL=<present frame>: sleep 9 s there, once */
    /* notification (address, value) -> seq of the EndScene record that carried it (guest thread only) */
    struct NotifSlot { std::uint32_t addr = 0, value = 0; std::uint64_t seq = 0; };
    NotifSlot notif[64];
} async;

const char *const wait_names[4] = {"depth", "gate", "barrier", "notif"};

/* ---- verify mode (task 18 step 5): W2048_LIVE_ASYNC_VERIFY=1 ----
 * The guest thread hashes every range the submit thread will read late (vertex streams, index buffer,
 * the textures bound at a Draw) when it enqueues the Draw; the submit thread hashes the same range just
 * before the record executes (a difference = the guest rewrote it in the window: a mismatch) and again
 * right after (a difference = it changed while the renderer read it: torn). Textures are hashed through
 * a 64-sample signature gate (a full hash only when a sampled word moved), per side, so the cost stays
 * bounded; vertex and index ranges are hashed in full. The uniform class is informational: the bytes
 * are a snapshot, so a late read is impossible by construction; the check counts how often the guest's
 * live block differed from the snapshot at execution (the cases where reading late would have been wrong). */
struct TexMemo { std::uint64_t sig = 0, hash = 0; unsigned frame = ~0u; };
struct VerifyState {
    bool on = false;
    std::vector<VItem> pending;                    /* guest thread: noted since the last Draw */
    std::unordered_map<std::uint64_t, TexMemo> gmemo;   /* guest thread */
    std::unordered_map<std::uint64_t, TexMemo> ememo;   /* submit thread */
    std::atomic<std::uint64_t> checked[VC_COUNT]{}, mism[VC_COUNT]{}, torn[VC_COUNT]{}, bytes[VC_COUNT]{};
    std::atomic<std::uint64_t> notes{0}, draws{0}, draws_bad{0}, noted_bytes{0};
    std::atomic<std::uint64_t> uni_checked{0}, uni_differ{0};
    std::atomic<std::uint64_t> torn_video{0};
    std::map<std::uint32_t, unsigned> by_addr[VC_COUNT];       /* submit thread only; mismatches per start address */
    std::atomic<std::uint64_t> mism_video{0};               /* texture mismatches while the intro/attract video plays (the decoder thread writes the frame) */
    std::atomic<std::uint64_t> mism_lag[VC_COUNT][4]{};     /* mismatches by how many guest frames ahead the guest was (0, 1, 2, 3+) */
    std::atomic<unsigned> logged[VC_COUNT + 1]{};
    std::atomic<std::uint64_t> lag_sum{0}, lag_max{0}, lag_n{0};
    /* test knobs (validation of the instrument only) */
    bool weaken_gate = false, weaken_notif = false;
    unsigned delay_us = 0;
} vfy;

const unsigned verify_log_max = [] { const char *e = std::getenv("W2048_LIVE_ASYNC_VERIFY_LOG"); return (e != nullptr && std::atoi(e) > 0) ? static_cast<unsigned>(std::atoi(e)) : 10u; }();
const char *const verify_class_names[VC_COUNT] = {"vertex", "index", "texture"};

inline const std::uint8_t *verify_mem(std::uint32_t addr, std::uint32_t len) {
    static unsigned char *const base = w2048_live_region();
    if (base == nullptr || len == 0 || static_cast<std::uint64_t>(addr) + len > 0x100000000ULL) {
        return nullptr;
    }
    return base + addr;
}

std::uint64_t verify_sig(const std::uint8_t *p, std::uint32_t len) {
    std::uint64_t h = 0x9E3779B97F4A7C15ULL ^ len;
    const std::uint32_t words = len / 8;
    for (unsigned i = 0; i < 32 && words != 0; i++) {
        std::uint64_t w;
        std::memcpy(&w, p + static_cast<std::uint64_t>(i) * (words - 1) / 31 * 8, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDULL;
        h ^= h >> 29;
    }
    return h;
}

std::uint64_t verify_hash(std::unordered_map<std::uint64_t, TexMemo> &memo, int cls, std::uint32_t addr, std::uint32_t len,
                          unsigned frame) {
    const std::uint8_t *const p = verify_mem(addr, len);
    if (p == nullptr) {
        return 0;
    }
    /* Up to 16 KB (4 KB for a texture) a range is hashed in full every time: that covers the small dynamic buffers
     * and textures the game rewrites in place, which are the late-read hazard. A larger range is hashed in full once per
     * frame and re-hashed within the frame only when one of 32 sampled words moved (per side, so the cost stays
     * bounded: hashing every bound range in full was ~100 ms a race frame). A change confined to unsampled words
     * of a large range inside one frame would escape; a memo that survived across frames produced false positives
     * (the first version), so it is dropped at every frame boundary. */
    if (len <= (cls == VC_TEX ? 4096u : 16384u)) {
        return XXH64(p, len, 1);
    }
    TexMemo &m = memo[(static_cast<std::uint64_t>(cls) << 56) ^ (static_cast<std::uint64_t>(addr) << 24) ^ len];
    const std::uint64_t sig = verify_sig(p, len);
    if (m.frame != frame || m.sig != sig || m.hash == 0) {
        m.frame = frame;
        m.sig = sig;
        m.hash = XXH64(p, len, 1);
    }
    return m.hash;
}

void verify_log(const char *what, const Job &job, const VItem &it, std::uint64_t now_hash) {
    if (vfy.logged[it.cls].fetch_add(1) >= verify_log_max) {
        return;
    }
    std::fprintf(stderr,
                 "[async-verify] %s %s: enqueued in guest frame %u, executing with the guest in frame %u (%d ahead), rec %llu addr 0x%08x len %u enq %016llx exec %016llx published-ahead %lld records\n",
                 what, verify_class_names[it.cls], job.vframe, __atomic_load_n(&g_guest_frames, __ATOMIC_RELAXED),
                 static_cast<int>(__atomic_load_n(&g_guest_frames, __ATOMIC_RELAXED)) - static_cast<int>(job.vframe), (unsigned long long)job.vseq, it.addr, it.len,
                 (unsigned long long)it.hash, (unsigned long long)now_hash,
                 (long long)(static_cast<std::int64_t>(async.work.v.load(std::memory_order_relaxed)) - static_cast<std::int64_t>(job.vseq)));
    if (!it.copy.empty()) {
        if (const std::uint8_t *const p = verify_mem(it.addr, it.len)) {
            unsigned shown = 0, total = 0;
            for (std::uint32_t i = 0; i < it.len; i++) {
                if (p[i] != it.copy[i]) {
                    total++;
                    if (shown < 8) {
                        std::fprintf(stderr, "[async-verify]   byte +%u: enq %02x exec %02x\n", i, it.copy[i], p[i]);
                        shown++;
                    }
                }
            }
            std::fprintf(stderr, "[async-verify]   %u of %u bytes differ\n", total, it.len);
        }
    }
}

void execute_record_sync(port::CommandRecord &record, bool has_data);

void verify_exec(Job &job) {
    std::uint64_t pre[16];
    const std::size_t n = job.verify.size();
    bool use_pre = n <= 16;
    for (std::size_t i = 0; i < n; i++) {
        const VItem &it = job.verify[i];
        const std::uint64_t h = verify_hash(vfy.ememo, it.cls, it.addr, it.len, tally.frames);
        if (use_pre) {
            pre[i] = h;
        }
        vfy.checked[it.cls]++;
        vfy.bytes[it.cls] += it.len;
        if (h != it.hash) {
            if (it.cls == VC_TEX && video_is_playing() != 0) {
                vfy.mism_video++;
            }
            vfy.mism[it.cls]++;
            vfy.by_addr[it.cls][it.addr]++;
            {
                const int ahead = static_cast<int>(__atomic_load_n(&g_guest_frames, __ATOMIC_RELAXED)) - static_cast<int>(job.vframe);
                vfy.mism_lag[it.cls][ahead < 0 ? 0 : (ahead > 3 ? 3 : ahead)]++;
            }
            verify_log("MISMATCH", job, it, h);
        }
    }
    if (n != 0) {
        const std::int64_t lag = static_cast<std::int64_t>(async.work.v.load(std::memory_order_relaxed)) - static_cast<std::int64_t>(job.vseq);
        vfy.lag_sum += lag > 0 ? static_cast<std::uint64_t>(lag) : 0;
        vfy.lag_n++;
        std::uint64_t cur = vfy.lag_max.load();
        while (lag > static_cast<std::int64_t>(cur) && !vfy.lag_max.compare_exchange_weak(cur, static_cast<std::uint64_t>(lag))) {
        }
    }
    /* Uniform snapshot: informational. aux = { u32 address; u32 size; bytes } for a UniformBuffer state. */
    if (job.rec.opcode == 9u && job.has_data && job.rec.aux.size() > 8) {
        const unsigned sid = static_cast<unsigned>(job.rec.data[0]) | (static_cast<unsigned>(job.rec.data[1]) << 8);
        if (sid == static_cast<unsigned>(renderer::GXMState::UniformBuffer)) {
            std::uint32_t a = 0, sz = 0;
            std::memcpy(&a, job.rec.aux.data(), 4);
            std::memcpy(&sz, job.rec.aux.data() + 4, 4);
            const std::uint8_t *const p = verify_mem(a, sz);
            if (p != nullptr && sz <= job.rec.aux.size() - 8) {
                vfy.uni_checked++;
                if (std::memcmp(p, job.rec.aux.data() + 8, sz) != 0) {
                    vfy.uni_differ++;
                }
            }
        }
    }
    if (vfy.delay_us != 0 && !job.verify.empty()) {
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::microseconds(vfy.delay_us)) {
            __builtin_ia32_pause();
        }
    }
    execute_record_sync(job.rec, job.has_data);
    if (use_pre) {
        for (std::size_t i = 0; i < n; i++) {
            const VItem &it = job.verify[i];
            if (it.len > (it.cls == VC_TEX ? 4096u : 16384u)) {
                continue;                    /* a large range is only memo-checked (torn detection is for ranges hashed in full) */
            }
            const std::uint64_t h = verify_hash(vfy.ememo, it.cls, it.addr, it.len, tally.frames);
            if (h != pre[i]) {
                if (it.cls == VC_TEX && video_is_playing() != 0) {
                    vfy.torn_video++;
                }
                vfy.torn[it.cls]++;
                verify_log("TORN", job, it, h);
            }
        }
    }
}

void verify_report() {
    if (!vfy.on) {
        return;
    }
    for (int c = 0; c < VC_COUNT; c++) {
        std::fprintf(stderr, "[async-verify] %-7s: %llu reads checked (%.1f MB), %llu mismatches (guest 0/1/2/3+ frames ahead: %llu/%llu/%llu/%llu), %llu torn\n", verify_class_names[c],
                     (unsigned long long)vfy.checked[c].load(), vfy.bytes[c].load() / 1e6,
                     (unsigned long long)vfy.mism[c].load(), (unsigned long long)vfy.mism_lag[c][0].load(),
                     (unsigned long long)vfy.mism_lag[c][1].load(), (unsigned long long)vfy.mism_lag[c][2].load(),
                     (unsigned long long)vfy.mism_lag[c][3].load(), (unsigned long long)vfy.torn[c].load());
    }
    std::fprintf(stderr,
                 "[async-verify] uniform: %llu snapshots, guest block differed at execution in %llu (late read impossible: the record owns the bytes)\n",
                 (unsigned long long)vfy.uni_checked.load(), (unsigned long long)vfy.uni_differ.load());
    std::fprintf(stderr, "[async-verify] draws %llu with %llu noted ranges (%.1f MB hashed at enqueue); guest ahead of execution at check: mean %.0f max %llu records\n",
                 (unsigned long long)vfy.draws.load(), (unsigned long long)vfy.notes.load(), vfy.noted_bytes.load() / 1e6,
                 vfy.lag_n.load() ? static_cast<double>(vfy.lag_sum.load()) / static_cast<double>(vfy.lag_n.load()) : 0.0,
                 (unsigned long long)vfy.lag_max.load());
    std::fprintf(stderr, "[async-verify] texture mismatches while a video was playing: %llu (the decoder host thread writes the picture buffer in sync mode too)\n",
                 (unsigned long long)vfy.mism_video.load());
    for (int c = 0; c < VC_COUNT; c++) {
        std::vector<std::pair<unsigned, std::uint32_t>> top;
        for (const auto &kv : vfy.by_addr[c]) {
            top.emplace_back(kv.second, kv.first);
        }
        std::sort(top.rbegin(), top.rend());
        for (std::size_t i = 0; i < top.size() && i < 6; i++) {
            std::fprintf(stderr, "[async-verify] %s mismatches by address: 0x%08x x%u\n", verify_class_names[c], top[i].second, top[i].first);
        }
        if (!top.empty()) {
            std::fprintf(stderr, "[async-verify] %s: %zu distinct start addresses mismatched\n", verify_class_names[c], top.size());
        }
    }
    std::fprintf(stderr, "[async-verify] texture torn while a video was playing: %llu\n", (unsigned long long)vfy.torn_video.load());
    const std::uint64_t mm = vfy.mism[0] + vfy.mism[1] + vfy.mism[2] - vfy.mism_video.load();
    const std::uint64_t tt = vfy.torn[0] + vfy.torn[1] + vfy.torn[2] - vfy.torn_video.load();
    std::fprintf(stderr, "[async-verify] RESULT: %s (%llu mismatches excluding video, %llu torn)\n", (mm == 0 && tt == 0) ? "CLEAN" : "HAZARD",
                 (unsigned long long)mm, (unsigned long long)tt);
}

void execute_record_sync(port::CommandRecord &record, bool has_data);
void frame_render(FrameJob &fj);
void verify_exec(Job &job);

void async_run_job(Job &job) {
    switch (job.kind) {
    case JobKind::Record:
        if (vfy.on) {
            verify_exec(job);
        } else {
            execute_record_sync(job.rec, job.has_data);
        }
        break;
    case JobKind::Fn:
        if (job.barrier) {
            async.barrier_exec.fetch_add(1, std::memory_order_relaxed);
        }
        if (job.fn) {
            job.fn();
        }
        break;
    case JobKind::FrameEnd:
        if (async.test_stall_frame != 0 && tally.frames + 1 == async.test_stall_frame) {
            async.test_stall_frame = 0;
            std::fprintf(stderr, "live: async test stall: the submit thread sleeps 9 s at present frame %u\n", tally.frames + 1);
            std::this_thread::sleep_for(std::chrono::seconds(9));
        }
        frame_render(*job.frame);
        break;
    case JobKind::Stop:
        break;
    }
}

void *async_thread_main(void *) {
    pthread_setname_np(pthread_self(), "w2048-submit");
    g_submit_thread_id.store(static_cast<unsigned long>(pthread_self()));
    profiler_mark_host_thread();         /* SIGPROF samples that land here are host time, not a guest PC */
    std::uint64_t head = 0;
    for (;;) {
        const bool timed = g_tt_on != 0;
        const std::uint64_t idle0 = timed ? tsc_now() : 0;
        async.work.wait([&] {
            return async.work.v.load(std::memory_order_seq_cst) > head
                   || async.abort.load(std::memory_order_relaxed);
        }, async.spin_us);
        if (timed) {
            async.idle_ns += tsc_now() - idle0;          /* ticks; converted when printed */
        }
        if (async.abort.load(std::memory_order_relaxed)) {
            break;
        }
        const std::uint64_t avail = async.work.v.load(std::memory_order_seq_cst);
        bool stop = false;
        while (head < avail) {
            Job &job = async.ring[head & async.mask];
            if (job.kind == JobKind::Stop) {
                stop = true;
            } else {
                const std::uint64_t t0 = timed ? tsc_now() : 0;
                async.cur_kind.store(static_cast<unsigned>(job.kind), std::memory_order_relaxed);
                async.cur_op.store(job.rec.opcode, std::memory_order_relaxed);
                async.cur_state.store((job.kind == JobKind::Record && job.rec.opcode == 9u)
                                          ? static_cast<int>(static_cast<unsigned>(job.rec.data[0]) | (static_cast<unsigned>(job.rec.data[1]) << 8))
                                          : -1, std::memory_order_relaxed);
                async.head_pub.store(head, std::memory_order_relaxed);
                async.cur_start_tsc.store(tsc_now(), std::memory_order_release);
                try {
                    async_run_job(job);
                } catch (const std::exception &error) {
                    std::fprintf(stderr, "live: async job threw: %s\n", error.what());
                } catch (...) {
                    std::fprintf(stderr, "live: async job threw (unknown)\n");
                }
                if (timed) {
                    const int bucket = job.kind == JobKind::Record ? 0 : (job.kind == JobKind::FrameEnd ? 1 : 2);
                    async.busy_ns[bucket] += tsc_now() - t0;      /* ticks */
                }
                async.cur_start_tsc.store(0, std::memory_order_release);
                async.jobs_run.fetch_add(1, std::memory_order_relaxed);
            }
            const bool was_frame = job.kind == JobKind::FrameEnd;
            if (job.rec.aux.capacity() != 0) {
                std::vector<std::uint8_t>().swap(job.rec.aux);
            }
            if (job.fn) {
                job.fn = nullptr;
            }
            job.frame.reset();
            if (!job.verify.empty()) {
                job.verify.clear();
            }
            job.kind = JobKind::Record;
            job.barrier = false;
            head++;
            if (was_frame) {
                async.frames_retired.fetch_add(1, std::memory_order_seq_cst);
            }
            async.done.post(head);
            if (stop) {
                break;
            }
        }
        if (stop) {
            break;
        }
    }
    async.running.store(false);
    async.done.wake();
    return nullptr;
}

/* ---- guest-thread side ---- */
void async_publish() {
    if (async.published_local != async.enq) {
        async.published_local = async.enq;
        async.work.post(async.enq);
    }
}

/* Blocks the host thread until the submit thread retired job `seq`, accounted to `cause`.
 * Returns false if the thread is gone. */
bool async_wait_retired(std::uint64_t seq, int cause) {
    if (!async.thread_started) {
        return true;
    }
    async_publish();
    if (async.done.v.load(std::memory_order_seq_cst) >= seq) {
        return true;
    }
    const std::uint64_t t0 = tsc_now();
    async.gw_tsc.store(t0, std::memory_order_relaxed);
    async.gw_cause.store(cause, std::memory_order_release);
    async.done.wait([&] {
        return async.done.v.load(std::memory_order_seq_cst) >= seq || !async.running.load();
    }, async.spin_us);
    async.gw_cause.store(-1, std::memory_order_release);
    async.wait_ns[cause] += tsc_now() - t0;           /* ticks; converted when printed */
    async.wait_cnt[cause]++;
    return async.done.v.load() >= seq;
}

/* The next free ring slot (already reset), waiting for room if the ring is full. Fill it, then async_end(). */
Job *async_begin() {
    while (async.enq - async.done.v.load(std::memory_order_seq_cst) >= async.ring.size()) {
        async_publish();
        if (!async_wait_retired(async.enq - async.ring.size() + 1, WAIT_DEPTH)) {
            return nullptr;                            /* the thread is gone: drop */
        }
    }
    return &async.ring[async.enq & async.mask];
}

/* `waitable` is false for a record that reads no guest memory when it executes (pure scalar state): in
 * lockstep it is queued with the next waited job instead of costing a round trip of its own. The next
 * waited job (every Draw, Texture, Program, SetContext, ...) drains it first, so no guest-memory read
 * can overlap guest code. `W2048_LIVE_ASYNC_LOCKSTEP=2` waits after every job without exception. */
void async_end(bool publish_now, bool waitable = true) {
    async.enq++;
    if (async.lockstep) {
        if (waitable || async.lockstep_strict) {
            async_publish();
            async_wait_retired(async.enq, WAIT_DEPTH);
        } else if (async.enq - async.published_local >= 64) {
            async_publish();
        }
    } else if (publish_now || async.enq - async.published_local >= 64) {
        async_publish();
    }
}

void async_push(Job &&job, bool publish_now) {
    Job *const slot = async_begin();
    if (slot == nullptr) {
        return;
    }
    *slot = std::move(job);
    async_end(publish_now);
}

/* An ordered function on the thread. With `wait` the guest blocks until it ran. */
void async_fn(std::function<void()> fn, bool barrier, bool wait) {
    Job job;
    job.kind = JobKind::Fn;
    job.barrier = barrier;
    job.fn = std::move(fn);
    if (barrier) {
        async.barrier_enq++;
    }
    async_push(std::move(job), wait);
    if (wait) {
        async_wait_retired(async.enq, barrier ? WAIT_BARRIER : WAIT_NOTIF);
    }
}

/* Runs `fn` on the thread that owns the renderer: directly in sync mode, as a waited job in async. */
void on_render_thread(std::function<void()> fn) {
    if (async.on) {
        async_fn(std::move(fn), false, true);
    } else {
        fn();
    }
}

/* Watchdog (stall) dump of the async state: the ring, what the submit thread is running or waiting for, and what the
 * guest is blocked on. Called from the watchdog thread; every field is an atomic or a racy read of a counter. */
void async_watchdog_dump() {
    if (!async.on) {
        return;
    }
    const double ns = g_tsc_ns_per_tick > 0.0 ? g_tsc_ns_per_tick
        : (tsc_now() > g_tsc_c0 ? std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - g_tsc_t0).count()
                                      / static_cast<double>(tsc_now() - g_tsc_c0) : 0.0);
    const std::uint64_t now = tsc_now();
    const std::uint64_t cs = async.cur_start_tsc.load(std::memory_order_acquire);
    const int gc = async.gw_cause.load(std::memory_order_acquire);
    static const char *const kinds[] = {"Record", "Fn", "FrameEnd", "Stop"};
    std::fprintf(stderr,
                 "[watchdog-stall] async ring: enq %llu published %llu (thread-visible %llu) retired %llu; frames enq %llu retired %llu; ring %zu\n",
                 (unsigned long long)async.enq, (unsigned long long)async.published_local, (unsigned long long)async.work.v.load(),
                 (unsigned long long)async.done.v.load(), (unsigned long long)async.frames_enq,
                 (unsigned long long)async.frames_retired.load(), async.ring.size());
    if (cs != 0) {
        const unsigned k = async.cur_kind.load();
        std::fprintf(stderr, "[watchdog-stall] submit thread: running job #%llu %s op %u state %d for %.0f ms (present frame %u)\n",
                     (unsigned long long)async.head_pub.load(), kinds[k < 4 ? k : 0], async.cur_op.load(), async.cur_state.load(),
                     (now - cs) * ns / 1e6, tally.frames);
    } else {
        std::fprintf(stderr, "[watchdog-stall] submit thread: %s (next job #%llu, present frame %u)\n",
                     async.running.load() ? "between jobs or waiting for work" : "not running", (unsigned long long)async.head_pub.load(),
                     tally.frames);
    }
    if (gc >= 0) {
        std::fprintf(stderr, "[watchdog-stall] guest thread: blocked on the submit thread (%s) for %.0f ms\n", wait_names[gc & 3],
                     (now - async.gw_tsc.load(std::memory_order_relaxed)) * ns / 1e6);
    } else {
        std::fprintf(stderr, "[watchdog-stall] guest thread: not waiting on the submit thread\n");
    }
    if (const unsigned long sid = g_submit_thread_id.load(); sid != 0 && async.running.load()) {
        pthread_kill(static_cast<pthread_t>(sid), SIGUSR1);
    }
}

void async_start() {
    const char *const env = std::getenv("W2048_LIVE_ASYNC");
    if (env == nullptr || env[0] == '\0' || (env[0] == '0' && env[1] == '\0')) {
        return;
    }
    /* Instruments that read guest memory or order at command time need the synchronous sink. */
    static const char *const blockers[] = {"W2048_CAPTURE", "W2048_TRACE_DRAW", "W2048_TRACE_EXEC",
                                           "W2048_LIVE_SYNC", "W2048_LIVE_DUMP_FRAME"};
    for (const char *name : blockers) {
        if (std::getenv(name) != nullptr) {
            std::fprintf(stderr, "live: async submit off: %s is set (it needs the synchronous sink)\n", name);
            return;
        }
    }
    if (const char *const d = std::getenv("W2048_LIVE_DRAIN_MS"); d != nullptr && std::atoi(d) > 0) {
        std::fprintf(stderr, "live: async submit off: W2048_LIVE_DRAIN_MS is set\n");
        return;
    }
    if (const char *const u = std::getenv("W2048_UNIFORM_SNAPSHOT"); u != nullptr && u[0] == '0') {
        std::fprintf(stderr, "live: async submit off: W2048_UNIFORM_SNAPSHOT=0 (uniform blocks would be read late)\n");
        return;
    }
    const char *const lock = std::getenv("W2048_LIVE_ASYNC_LOCKSTEP");
    async.lockstep = lock != nullptr && lock[0] != '\0' && lock[0] != '0';
    async.lockstep_strict = lock != nullptr && lock[0] == '2';
    async.spin_us = async.lockstep ? 400u : 30u;
    if (const char *const sp = std::getenv("W2048_LIVE_ASYNC_SPIN_US"); sp != nullptr && sp[0] != '\0') {
        async.spin_us = static_cast<unsigned>(std::atoi(sp));
    }
    if (const char *const d = std::getenv("W2048_LIVE_ASYNC_DEPTH"); d != nullptr && d[0] != '\0') {
        async.depth = static_cast<unsigned>(std::atoi(d));
    }
    if (const char *const ts = std::getenv("W2048_LIVE_ASYNC_TEST_STALL"); ts != nullptr && std::atoi(ts) > 0) {
        async.test_stall_frame = static_cast<unsigned>(std::atoi(ts));
    }
    const char *const tr = std::getenv("W2048_TRACE_ASYNC");
    async.trace = tr != nullptr && tr[0] != '\0' && tr[0] != '0';
    std::size_t cap = 8192;
    if (const char *const r = std::getenv("W2048_LIVE_ASYNC_RING"); r != nullptr && std::atoi(r) >= 64) {
        cap = 64;
        while (cap < static_cast<std::size_t>(std::atoi(r)) && cap < (1u << 22)) {
            cap <<= 1;
        }
    }
    if (const char *const v = std::getenv("W2048_LIVE_ASYNC_VERIFY"); v != nullptr && v[0] != '\0' && v[0] != '0') {
        vfy.on = true;
        if (const char *const w = std::getenv("W2048_LIVE_ASYNC_WEAKEN")) {
            vfy.weaken_gate = std::strstr(w, "gate") != nullptr;
            vfy.weaken_notif = std::strstr(w, "notif") != nullptr;
        }
        if (const char *const d = std::getenv("W2048_LIVE_ASYNC_DELAY_US")) {
            vfy.delay_us = static_cast<unsigned>(std::atoi(d));
        }
    }
    async.ring.resize(cap);
    async.mask = cap - 1;
    g_tsc_t0 = std::chrono::steady_clock::now();
    g_tsc_c0 = tsc_now();
    async.running.store(true);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    const int rc = pthread_create(&async.thread, &attr, async_thread_main, nullptr);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        std::fprintf(stderr, "live: async submit off: could not start the submit thread\n");
        async.running.store(false);
        return;
    }
    async.thread_started = true;
    async.on = true;
    std::fprintf(stderr, "live: async submit on (%s, depth %u); surface sync %s (disable_surface_sync=%d, memory mapping %d)\n",
                 async.lockstep ? (async.lockstep_strict ? "lockstep strict" : "lockstep") : "overlap", async.depth,
                 (session != nullptr && session->renderer != nullptr && session->renderer->features.enable_memory_mapping
                  && !session->renderer->disable_surface_sync) ? "ON" : "off",
                 session != nullptr && session->renderer != nullptr ? (int)session->renderer->disable_surface_sync : -1,
                 session != nullptr && session->renderer != nullptr ? (int)session->renderer->features.enable_memory_mapping : -1);
    if (vfy.on) {
        std::fprintf(stderr, "live: async verify ON (ring %zu, depth %u%s%s%s, delay %u us per Draw)\n", cap, async.depth,
                     vfy.weaken_gate ? ", gate WEAKENED" : "", vfy.weaken_notif ? ", notification wait WEAKENED" : "",
                     (vfy.weaken_gate || vfy.weaken_notif) ? " (instrument validation)" : "", vfy.delay_us);
    }
}

/* Teardown: queued jobs run first, then the thread stops and is joined. On a join timeout it is
 * detached and the existing leak-and-exit path takes over. */
void async_stop() {
    if (!async.on) {
        return;
    }
    Job job;
    job.kind = JobKind::Stop;
    async_push(std::move(job), true);
    async_publish();
    const auto t0 = std::chrono::steady_clock::now();
    while (async.running.load() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    async.on = false;     /* later guest calls take the synchronous path */
    if (async.running.load()) {
        std::fprintf(stderr, "live: async submit thread did not stop in 10 s; detaching\n");
        async.abort.store(true);
        async.work.wake();
        pthread_detach(async.thread);
    } else {
        pthread_join(async.thread, nullptr);
    }
    async.thread_started = false;
    tsc_calibrate_end();
    std::fprintf(stderr,
                 "live: async submit: %llu jobs, %llu barriers pushed / %llu executed, %llu notification waits "
                 "(%llu drained), %llu display gates\n",
                 (unsigned long long)async.jobs_run.load(), (unsigned long long)async.barrier_enq,
                 (unsigned long long)async.barrier_exec.load(), (unsigned long long)async.notif_waits.load(),
                 (unsigned long long)async.notif_drains.load(), (unsigned long long)async.gate_waits.load());
    verify_report();
    async.thread_started = true;
    async_tt_report(stderr);
    async.thread_started = false;
    for (int i = 0; i < 4; i++) {
        std::fprintf(stderr, "live: async guest waits: %s %llu blocked, %.1f ms\n", wait_names[i],
                     (unsigned long long)async.wait_cnt[i].load(), async.wait_ns[i].load() * g_tsc_ns_per_tick / 1e6);
    }
}

/* W2048_TRACE_THREAD_TIME: the submit thread's own row (it never touches the guest thread's tt_* state).
 * Per-interval ms/frame of busy time by job class and idle (spin + sleep), and what the guest waited. */
size_t async_tt_interval(char *buf, size_t n) {
    if (!async.on || g_tt_on == 0 || buf == nullptr || n == 0) {
        return 0;
    }
    static std::uint64_t m_busy[3], m_idle, m_wait[4], m_frames;
    const std::uint64_t frames = async.frames_retired.load() - m_frames;
    if (frames == 0) {
        return 0;
    }
    const double fr = static_cast<double>(frames);
    tsc_calibrate_end();
    const double k = g_tsc_ns_per_tick;
    std::uint64_t busy[3], idle, wait[4];
    for (int i = 0; i < 3; i++) busy[i] = async.busy_ns[i].load();
    idle = async.idle_ns.load();
    for (int i = 0; i < 4; i++) wait[i] = async.wait_ns[i].load();
    const int len = std::snprintf(buf, n,
        "[thread-time]   submit-thread(w2048-submit): records %.2f, frame_end %.2f, other %.2f, idle %.2f ms/frame"
        " | guest waits: depth %.2f, gate %.2f, barrier %.2f, notif %.2f ms/frame\n",
        (busy[0] - m_busy[0]) * k / 1e6 / fr, (busy[1] - m_busy[1]) * k / 1e6 / fr, (busy[2] - m_busy[2]) * k / 1e6 / fr,
        (idle - m_idle) * k / 1e6 / fr, (wait[0] - m_wait[0]) * k / 1e6 / fr, (wait[1] - m_wait[1]) * k / 1e6 / fr,
        (wait[2] - m_wait[2]) * k / 1e6 / fr, (wait[3] - m_wait[3]) * k / 1e6 / fr);
    for (int i = 0; i < 3; i++) m_busy[i] = busy[i];
    m_idle = idle;
    for (int i = 0; i < 4; i++) m_wait[i] = wait[i];
    m_frames = async.frames_retired.load();
    return len > 0 ? static_cast<size_t>(len) : 0;
}

void async_tt_report(std::FILE *out) {
    if (g_tt_on == 0 || !async.thread_started) {
        return;
    }
    tsc_calibrate_end();
    std::fprintf(out, "thread-time:   submit-thread(w2048-submit) s: records %.3f, frame_end %.3f, other %.3f, idle %.3f | guest waits s:"
                      " depth %.3f (%llu), gate %.3f (%llu), barrier %.3f (%llu), notif %.3f (%llu)\n",
                 async.busy_ns[0] * g_tsc_ns_per_tick / 1e9, async.busy_ns[1] * g_tsc_ns_per_tick / 1e9,
                 async.busy_ns[2] * g_tsc_ns_per_tick / 1e9, async.idle_ns * g_tsc_ns_per_tick / 1e9,
                 async.wait_ns[0] * g_tsc_ns_per_tick / 1e9, (unsigned long long)async.wait_cnt[0].load(),
                 async.wait_ns[1] * g_tsc_ns_per_tick / 1e9, (unsigned long long)async.wait_cnt[1].load(),
                 async.wait_ns[2] * g_tsc_ns_per_tick / 1e9, (unsigned long long)async.wait_cnt[2].load(),
                 async.wait_ns[3] * g_tsc_ns_per_tick / 1e9, (unsigned long long)async.wait_cnt[3].load());
}

/* The record executor: the synchronous sink's body, run on the submit thread in async mode. */
void spike_begin(unsigned opcode, const unsigned char *data) {
    static const bool spike_inited = (spike_init(), true);
    (void)spike_inited;
    if (spike_on) {
        spike_seq++;
        spike_cur_frame.store(tally.frames, std::memory_order_relaxed);
        spike_cur_seq.store(spike_seq, std::memory_order_relaxed);
        spike_cur_op.store(opcode, std::memory_order_relaxed);
        spike_cur_state.store((opcode == 9u && data != nullptr)
                                  ? static_cast<int>(static_cast<unsigned>(data[0]) | (static_cast<unsigned>(data[1]) << 8))
                                  : -1, std::memory_order_relaxed);
        spike_target = pthread_self();
        spike_target_set.store(true, std::memory_order_release);
        spike_start_ns.store(spike_now_ns(), std::memory_order_release);
    }
}

int execute_record(port::CommandRecord &record, bool has_data) {
    const unsigned opcode = record.opcode;
    const unsigned kind = record.kind;
    const unsigned char *const data = has_data ? record.data.data() : nullptr;
    const unsigned aux_size = static_cast<unsigned>(record.aux.size());
    const auto scope_t0 = std::chrono::steady_clock::now();
    struct SpikeEnd { ~SpikeEnd() { if (spike_on) spike_start_ns.store(0, std::memory_order_release); } } spike_end;
    double spike_prep_ms = 0.0;
    static const char *const trace_live_frame_env = std::getenv("W2048_TRACE_LIVE_FRAME");
    static const bool trace_live_all = std::getenv("W2048_TRACE_LIVE") != nullptr;
    /* A program state is not self-contained: the record names the guest program, and the renderer
     * dereferences the *translated* one, so it has to be built first - exactly the step the replay
     * tool performs before submitting the same record. */
    if (record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::SetState)
        && port::state_id(record) == static_cast<std::uint16_t>(renderer::GXMState::Program)) {
        std::string why;
        const auto prep_t0 = spike_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const bool prep_ok = port::prepare_program_object(*session, live_readable, nullptr, record, fragment_ready,
                                                          vertex_ready, why);
        if (spike_on) {
            spike_prep_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - prep_t0).count();
            spike_f_prep += spike_prep_ms;
        }
        if (!prep_ok) {
            program_ready = false;
            tally.bound_failed++;
            if (tally.bound_failed <= 5) {
                std::fprintf(stderr, "live: program state not prepared: %s\n", why.c_str());
            }
            return 0;
        }
        program_ready = true;
    }
    /* Everything the renderer resolves against the current program - a draw, a uniform buffer - is
     * a null dereference while no program state has been prepared (`set_uniform_buffer`,
     * renderer/src/vulkan/scene.cpp: it reads `program->...` without a check), so those records are
     * skipped and counted until one is. They are re-sent every frame, so nothing is lost: the batch
     * that follows a prepared program is what draws. */
    if (!program_ready) {
        const bool is_draw = record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::Draw);
        const bool is_state = record.opcode == static_cast<std::uint8_t>(renderer::CommandOpcode::SetState);
        if (is_draw || is_state) {
            tally.no_program++;
            return 0;
        }
    }
    const char *const trace_live_frame = trace_live_frame_env;
    if (trace_live_all
        || (trace_live_frame != nullptr && frame_is_listed(trace_live_frame, tally.frames))) {
        /* The first four payload words as well: for a `Draw` that is the primitive and the vertex
         * or index range, and for a `SetState` the thing being set - which is the difference
         * between "the frontend draws nothing" and "the frontend draws white" (ANOM-016). */
        std::uint32_t words[4] = {0, 0, 0, 0};
        if (data != nullptr) {
            std::memcpy(words, data, sizeof words);
        }
        std::fprintf(stderr, "live: op %u kind %u data %08x %08x %08x %08x\n", opcode, kind,
                     words[0], words[1], words[2], words[3]);
    }
    port::SubmitResult result;
    const int state_id = (opcode == 9u /* SetState */ && data != nullptr)
                             ? static_cast<int>(static_cast<unsigned>(data[0]) |
                                                (static_cast<unsigned>(data[1]) << 8))
                             : -1;
    g_last_submitted_opcode.store(opcode, std::memory_order_relaxed);
    g_last_submitted_kind.store(kind, std::memory_order_relaxed);
    g_last_submitted_state_id.store(state_id, std::memory_order_relaxed);
    g_last_submit_count.fetch_add(1, std::memory_order_relaxed);
    const auto record_begin = record_cost_on ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
    /* `W2048_LIVE_DRAIN_MS` restores the emulator's blocking drain (see below) so a navigation
     * recorded before the zero-drain fix replays at the pacing it was recorded at: the guest clock is
     * the host clock, so a press keyed to a frame only lands on the same screen while a frame costs
     * what it cost then (GUARDRAILS 59, 64). Default 0 is the fix. */
    static const int drain_ms = [] {
        const char *const env = std::getenv("W2048_LIVE_DRAIN_MS");
        return (env != nullptr) ? std::atoi(env) : 0;
    }();
    try {
        /* `drain_ms` zero, not the emulator's 20: `process_batches` waits out its whole budget when
         * the command queue is empty, which for the emulator is its render thread idling until the
         * game produces the next batch. A live run submits *from* the guest's thread and presents at
         * the frame boundary, so after this record there is nothing left to wait for - and a 20 ms
         * drain per record was 30 s of a 165M-block run's 87 s (ANOM-019). */
        result = port::submit_record(*session, *resources, record, drain_ms, 0x7F5E);
    } catch (const std::exception &error) {
        /* The renderer assumes an environment the emulator builds (a frame host, a display, its own
         * thread); a live run that hits a part of it the port does not set up says so and stops
         * submitting rather than aborting the run. */
        tally.failed++;
        tally.threw++;
        if (tally.threw <= 10 || (tally.threw % 1000 == 0)) {
            std::uint32_t words[4] = {0, 0, 0, 0};
            if (data != nullptr) {
                std::memcpy(words, data, sizeof words);
            }
            if (opcode == 9u /* SetState */) {
                std::fprintf(stderr,
                             "live: frame %u op %u (%s) state %d (%s) kind %u threw (#%u): %s "
                             "[data %08x %08x %08x %08x, aux %u bytes]\n",
                             tally.frames, opcode, command_opcode_name(opcode), state_id,
                             gxm_state_name(state_id), kind, tally.threw, error.what(),
                             words[0], words[1], words[2], words[3], aux_size);
            } else {
                std::fprintf(stderr,
                             "live: frame %u op %u (%s) kind %u threw (#%u): %s "
                             "[data %08x %08x %08x %08x, aux %u bytes]\n",
                             tally.frames, opcode, command_opcode_name(opcode), kind,
                             tally.threw, error.what(), words[0], words[1], words[2], words[3],
                             aux_size);
            }
        }
        return 0;
    }
    if (spike_on) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - scope_t0).count();
        SpikeSlot &slot = spike_slot(opcode, state_id);
        slot.f_count++;
        slot.f_ms += ms;
        spike_note(record, opcode, state_id, ms, spike_prep_ms);
    }
    if (record_cost_on) {
        RecordCost &slot = record_cost_slot(opcode, state_id);
        slot.count++;
        const double record_seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - record_begin).count();
        slot.seconds += record_seconds;
        /* A single record over 30 ms is a stall, not a cost: print it where it happens, with the
         * first payload words (a texture's address, a program's id, a draw's range) so the one-off
         * work behind it - a shader or pipeline compile, a texture upload - can be named. */
        if (record_seconds > 0.030) {
            std::uint32_t words[4] = {0, 0, 0, 0};
            if (data != nullptr) {
                std::memcpy(words, data, sizeof words);
            }
            std::fprintf(stderr, "live: slow record %.0f ms: frame %u op %u (%s) state %d kind %u "
                         "data %08x %08x %08x %08x\n", record_seconds * 1000.0, tally.frames, opcode,
                         command_opcode_name(opcode), state_id, kind, words[0], words[1], words[2],
                         words[3]);
        }
    }
    tally.submitted++;
    if (!result.ran) {
        tally.bound_failed++;
        if (tally.bound_failed <= 5) {
            std::fprintf(stderr, "live: op %u kind %u not bound: %s\n", opcode, kind, result.why.c_str());
        }
        return 0;
    }
    if (result.status == 0x7F5E) {
        tally.silent++;
    } else if (result.status < 0) {
        tally.failed++;
        if (tally.failed <= 5) {
            std::fprintf(stderr, "live: op %u kind %u failed with %d\n", opcode, kind, result.status);
        }
    }
    return 1;
}

void execute_record_sync(port::CommandRecord &record, bool has_data) {
    struct SubmitScopeTimer {
        const bool on = g_submit_timer_on;
        std::chrono::steady_clock::time_point t0 = on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        ~SubmitScopeTimer() {
            if (on) {
                g_frame_submit_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            }
        }
    } submit_scope_timer;
    spike_begin(record.opcode, has_data ? record.data.data() : nullptr);
    execute_record(record, has_data);
}

/* The renderer half of a frame boundary: what the emulator's render thread does when
 * `process_batches` reports a frame. Runs on the submit thread in async mode. */
void frame_render(FrameJob &fj) {
    const W2048LiveFrameTelemetry *const telem = fj.has_telem ? &fj.telem : nullptr;
    using clock = std::chrono::steady_clock;
    /* W2048_FRAME_HASH=<path> [W2048_FRAME_HASH_FROM/_TO=<frame>]: read once, off by default. */
    static FILE *const frame_hash_file = [] () -> FILE * {
        const char *const path = std::getenv("W2048_FRAME_HASH");
        return (path != nullptr && path[0] != '\0') ? std::fopen(path, "w") : nullptr;
    }();
    static const unsigned frame_hash_from = [] () -> unsigned {
        const char *const v = std::getenv("W2048_FRAME_HASH_FROM");
        return v != nullptr ? static_cast<unsigned>(std::strtoul(v, nullptr, 0)) : 0u;
    }();
    static const unsigned frame_hash_to = [] () -> unsigned {
        const char *const v = std::getenv("W2048_FRAME_HASH_TO");
        return v != nullptr ? static_cast<unsigned>(std::strtoul(v, nullptr, 0)) : ~0u;
    }();
    static const bool frame_hash_sync = std::getenv("W2048_FRAME_HASH_SYNC") != nullptr;
    const bool timed = port::live_time_active();
    const auto frame_begin = clock::now();
    const double input_ms = fj.input_ms;
    tally.frames++;
    w2048_coherence_frame.store(tally.frames, std::memory_order_relaxed);
    g_watchdog_frame.store(tally.frames, std::memory_order_relaxed);
    watchdog_ping("frame begin");
    /* The digest instruments label their lines with this frame number; replay sets it from the
     * capture header, and a live run is the same sequence of frames. */
    port_trace::set_frame(tally.frames);
    /* The frame marker `W2048_TRACE_DRAW` puts on the draw stream, the same one the emulator's
     * recorder writes (batch.cpp) and the replay writes: an A/B trace aligns by frame instead of by
     * line number, which is the only alignment that survives the two sides' extra log lines. */
    if (std::getenv("W2048_TRACE_DRAW") != nullptr) {
        port_trace::emit("port-trace: frame %u closed\n", tally.frames);
    }
    const char *const trace_live_frame = std::getenv("W2048_TRACE_LIVE_FRAME");
    if (trace_live_frame != nullptr && frame_is_listed(trace_live_frame, tally.frames)) {
        std::fprintf(stderr, "live: frame %u trace start\n", tally.frames);
    }
    /* W2048_LIVE_NOPRESENT=1 keeps the submission but drops the frame boundary: it splits "the renderer
     * loses the device while executing the stream" from "while presenting", which are different bugs
     * with the same symptom. */
    if (std::getenv("W2048_LIVE_NOPRESENT") != nullptr) {
        resources->frame_images.clear();
        if (timed) {
            live_time_totals.frame +=
                std::chrono::duration<double>(clock::now() - frame_begin).count();
        }
        return;
    }
    if (std::getenv("W2048_TRACE_LIVE") != nullptr) {
        std::fprintf(stderr, "live: frame %u flush\n", tally.frames);
    }
    watchdog_ping("flush_scene");
    const auto before_flush = clock::now();
    try {
        port::flush_scene(*session, resources->context(0));
    } catch (const std::exception &error) {
        std::fprintf(stderr, "live: frame %u flush threw: %s\n", tally.frames, error.what());
    }
    const auto after_flush = clock::now();
    watchdog_ping("flush done");
    const double flush_ms = std::chrono::duration<double, std::milli>(after_flush - before_flush).count();
    if (timed) {
        live_time_totals.flush += flush_ms / 1000.0;
    }
    std::string report;
    if (std::getenv("W2048_TRACE_LIVE") != nullptr) {
        std::fprintf(stderr, "live: frame %u present\n", tally.frames);
    }
    watchdog_ping("present_frame");
    const auto before_present = clock::now();
    bool presented = false;
    port::frame_counter_note(tally.frames, telem != nullptr ? telem->vblanks : 0u, telem != nullptr ? telem->guest_us : 0u, telem != nullptr);
    try {
        presented = port::present_frame(*session, *resources, report);
    } catch (const std::exception &error) {
        report = error.what();
    }
    const auto after_present = clock::now();
    watchdog_ping("present done");
    const double present_ms = std::chrono::duration<double, std::milli>(after_present - before_present).count();
    const double submit_ms = g_frame_submit_ms;
    g_frame_submit_ms = 0.0;
    if (spike_on) {
        spike_frame_end(submit_ms, tally.frames);
    }
    watchdog_ping("vblank wait");
    const double vblank_wait_ms = fj.vblank_wait_ms;
    watchdog_ping("post-frame");
    if (presented) {
        tally.presented++;
        title_on_presented(tally.presented);
        live_pacing_tracker.on_frame_presented(tally.frames, input_ms, flush_ms, present_ms, submit_ms, vblank_wait_ms, telem);
        instr::after_present(tally.frames, telem);
        if (frame_hash_file != nullptr && tally.frames >= frame_hash_from && tally.frames <= frame_hash_to) {
            /* (the hash readback itself waits for the device) */
            /* W2048_FRAME_HASH: one line per presented frame. `hash` is the xxh64 of the surface the game
             * handed to the display (RGBA byte order); `all` chains the hashes of every colour surface
             * drawn this frame in draw order, and is informational: intermediate surfaces can hold
             * never-written (uninitialised) regions (private notes). */
            std::uint32_t presented_addr = 0;
            {
                std::lock_guard<std::mutex> guard(session->display->display_info_mutex);
                presented_addr = session->display->next_rendered_frame.base.address();
            }
            std::uint64_t chain = 0;
            std::uint64_t presented_hash = 0;
            bool presented_found = false;
            std::string detail;
            for (const auto &rendered : resources->frame_images) {
                std::uint64_t h = 0;
                std::uint32_t centre = 0;
                std::string hreport;
                const bool ok = port::hash_image(*session, rendered.image, h, centre, hreport);
                char part[96];
                std::snprintf(part, sizeof part, " s%08x:%s:%016llx:%08x", rendered.address,
                              ok ? hreport.c_str() : "ERR", static_cast<unsigned long long>(h), centre);
                detail += part;
                chain = chain * 1099511628211ull + h + (ok ? 0 : 0xdeadull);
                if (ok && rendered.address == presented_addr) {
                    presented_hash = h;
                    presented_found = true;
                }
            }
            std::fprintf(frame_hash_file, "frame %u guest_vblank %u hash %016llx present %s%08x all %016llx surfaces %zu%s\n",
                         tally.frames, telem != nullptr ? telem->vblanks : 0u,
                         static_cast<unsigned long long>(presented_hash), presented_found ? "s" : "missing:s",
                         presented_addr, static_cast<unsigned long long>(chain),
                         resources->frame_images.size(), detail.c_str());
            std::fflush(frame_hash_file);
        }
        else if (frame_hash_sync) {
            port::wait_device_idle(*session);
        }
        const char *const dump_frame = std::getenv("W2048_LIVE_DUMP_FRAME");
        if (dump_frame != nullptr && frame_is_listed(dump_frame, tally.frames)) {
            const char *const dump_dir_env = std::getenv("W2048_LIVE_DUMP_DIR");
            std::string dump_dir = (dump_dir_env != nullptr) ? dump_dir_env : "";
            while (!dump_dir.empty() && dump_dir.back() == '/') {
                dump_dir.pop_back();
            }
            if (!dump_dir.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(dump_dir, ec);
            }
            for (std::size_t i = 0; i < resources->frame_images.size(); i++) {
                const auto &rendered = resources->frame_images[i];
                char address[16];
                std::snprintf(address, sizeof address, "%08x", rendered.address);
                const std::string img_path = dump_dir.empty()
                    ? std::string()
                    : dump_dir + "/live.frame" + std::to_string(tally.frames) + ".surf" + address + ".ppm";
                std::string img_report;
                const bool measured =
                    port::measure_image(*session, rendered.image, img_path, img_report);
                std::fprintf(stderr, "live: frame %u image %zu (surface 0x%08x): %s%s\n",
                             tally.frames, i, rendered.address, img_report.c_str(),
                             measured ? "" : " (not measured)");
            }
            const std::string swap_prefix = dump_dir.empty()
                ? std::string()
                : dump_dir + "/live.frame" + std::to_string(tally.frames);
            const std::string *swap_prefix_ptr = dump_dir.empty() ? nullptr : &swap_prefix;
            std::string swap_report;
            const bool swapped = port::measure_swapchain(*session, swap_prefix_ptr, swap_report);
            std::fprintf(stderr, "live: frame %u swapchain: %s%s\n", tally.frames,
                         swap_report.c_str(), swapped ? "" : " (not measured)");
        }
    } else if (tally.frames <= 3) {
        std::fprintf(stderr, "live: frame %u not presented: %s\n", tally.frames, report.c_str());
    }
    resources->frame_images.clear();
    if (timed) {
        live_time_totals.frame +=
            std::chrono::duration<double>(clock::now() - frame_begin).count();
    }
}

} // namespace

extern "C" {

int w2048_live_submit(unsigned opcode, unsigned flags, unsigned kind, const unsigned char *data,
                      const unsigned char *aux, unsigned aux_size) {
    if (session == nullptr || resources == nullptr) {
        return 0;
    }
    /* The environment cannot change during a run, and `getenv` scans all of it: it was 7.7% of a
     * race profile (this runs once per record, ~2,200 times a frame). */
    static const bool live_sync = std::getenv("W2048_LIVE_SYNC") != nullptr;
    corrupt_note_cmd(opcode, flags, kind, data);
    if (!async.on) {
        struct SubmitScopeTimer {
            const bool on = g_submit_timer_on;
            std::chrono::steady_clock::time_point t0 = on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            ~SubmitScopeTimer() {
                if (on) {
                    g_frame_submit_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                }
            }
        } submit_scope_timer;
        spike_begin(opcode, data);
        struct SpikeEnd { ~SpikeEnd() { if (spike_on) spike_start_ns.store(0, std::memory_order_release); } } spike_end;
        if ((skip_by_default(opcode) && !live_sync) || skip_by_request(opcode)) {
            tally.skipped++;
            return 1;
        }
        port::CommandRecord record;
        record.opcode = static_cast<std::uint8_t>(opcode);
        record.flags = static_cast<std::uint8_t>(flags);
        record.kind = static_cast<std::uint8_t>(kind);
        record.data.fill(0);
        if (data != nullptr) {
            std::memcpy(record.data.data(), data, record.data.size());
        }
        if (aux != nullptr && aux_size > 0) {
            record.aux.assign(aux, aux + aux_size);
        }
        return execute_record(record, data != nullptr);
    }
    /* Async: the filters need no renderer state; the record owns its bytes (the caller's buffers are
     * reused as soon as this returns). */
    if ((skip_by_default(opcode) && !live_sync) || skip_by_request(opcode)) {
        tally.skipped++;
        return 1;
    }
    Job *const slot = async_begin();
    if (slot == nullptr) {
        return 1;
    }
    slot->kind = JobKind::Record;
    slot->has_data = data != nullptr;
    slot->rec.opcode = static_cast<std::uint8_t>(opcode);
    slot->rec.flags = static_cast<std::uint8_t>(flags);
    slot->rec.kind = static_cast<std::uint8_t>(kind);
    slot->rec.data.fill(0);
    if (data != nullptr) {
        std::memcpy(slot->rec.data.data(), data, slot->rec.data.size());
    }
    if (aux != nullptr && aux_size > 0) {
        slot->rec.aux.assign(aux, aux + aux_size);
    }
    if (vfy.on) {
        slot->vseq = async.enq + 1;
        slot->vframe = g_guest_frames;
        if (opcode == 4u /* Draw */) {
            vfy.draws++;
            slot->verify.swap(vfy.pending);
            vfy.pending.clear();
        }
    }
    /* End of scene (SyncSurfaceData, 11) and NewFrame (17) publish at once so the thread starts early. */
    if (opcode == 17u) {
        async.last_newframe_seq = async.enq + 1;
    }
    bool waitable = true;
    if (opcode == 9u /* SetState */ && data != nullptr) {
        const unsigned sid = static_cast<unsigned>(data[0]) | (static_cast<unsigned>(data[1]) << 8);
        waitable = sid == static_cast<unsigned>(renderer::GXMState::Program)
                   || sid == static_cast<unsigned>(renderer::GXMState::Texture)
                   || sid == static_cast<unsigned>(renderer::GXMState::VisibilityBuffer);
    }
    async_end(opcode == 11u || opcode == 17u, waitable);
    return 1;
}

/* A frame boundary. The guest half (input, quit test, nav) runs here; the renderer half is a FrameEnd job. */
void w2048_live_frame_telem(const W2048LiveFrameTelemetry *telem) {
    if (session == nullptr || resources == nullptr) {
        return;
    }
    using clock = std::chrono::steady_clock;
    const bool timed = port::live_time_active();
    const auto frame_begin = clock::now();
    if (timed && !live_time_totals.have_first_frame) {
        live_time_totals.first_frame = frame_begin;
        live_time_totals.have_first_frame = true;
    }
    push_key_step(g_guest_frames);
    push_click_step(g_guest_frames);
    poll_live_events();
    update_live_input();
    const auto after_input = clock::now();
    const double input_ms = std::chrono::duration<double, std::milli>(after_input - frame_begin).count();
    if (timed) {
        live_time_totals.input += input_ms / 1000.0;
    }

    g_guest_frames++;
    /* W2048_LIVE_QUIT_TEST=<n> asks for a quit after n frames, which is how the close path is
     * exercised without a human clicking the window. */
    const char *const quit_test = std::getenv("W2048_LIVE_QUIT_TEST");
    if (!live_quit_requested && quit_test != nullptr) {
        const unsigned limit = static_cast<unsigned>(std::atoi(quit_test));
        if (limit != 0 && g_guest_frames >= limit) {
            std::fprintf(stderr, "live: quit test: requesting quit after %u frames\n", g_guest_frames);
            live_quit_requested = true;
        }
    }
    if (async.trace) {
        std::fprintf(stderr, "[async] guest frame %u: enq %llu published %llu retired %llu frames_enq %llu frames_retired %llu\n",
                     g_guest_frames, (unsigned long long)async.enq, (unsigned long long)async.published_local,
                     (unsigned long long)async.done.v.load(), (unsigned long long)async.frames_enq,
                     (unsigned long long)async.frames_retired.load());
    }
    {
        FrameJob fj;
        fj.input_ms = input_ms;
        fj.vblank_wait_ms = guest_take_vblank_wait_ms();
        if (telem != nullptr) {
            fj.telem = *telem;
            fj.has_telem = true;
        }
        if (async.on) {
            Job job;
            job.kind = JobKind::FrameEnd;
            job.frame = std::make_unique<FrameJob>(fj);
            async.frames_enq++;
            async_push(std::move(job), true);
            if (!async.lockstep) {
                /* The in-flight cap: after this FrameEnd at most `depth` frames are unretired. The
                 * intro video rewrites its texture every frame and is not safe to read late, so it runs
                 * with no overlap. */
                const std::uint64_t cap = (video_is_playing() != 0) ? 0u : async.depth;
                async_publish();
                if (async.frames_enq - async.frames_retired.load(std::memory_order_seq_cst) > cap) {
                    const std::uint64_t t0 = tsc_now();
                    async.gw_tsc.store(t0, std::memory_order_relaxed);
                    async.gw_cause.store(WAIT_DEPTH, std::memory_order_release);
                    async.done.wait([&] {
                        return async.frames_enq - async.frames_retired.load(std::memory_order_seq_cst) <= cap
                               || !async.running.load();
                    }, async.spin_us);
                    async.gw_cause.store(-1, std::memory_order_release);
                    async.wait_ns[WAIT_DEPTH] += tsc_now() - t0;
                    async.wait_cnt[WAIT_DEPTH]++;
                }
            }
        } else {
            frame_render(fj);
        }
    }
    if (std::getenv("W2048_LIVE_NOPRESENT") != nullptr) {
        return;
    }
    if (telem != nullptr) {
        profiler_set_race_active(telem->race_active);
    }

    if (telem != nullptr && std::string(telem->screen) == "Boot Intro Movie") {
        static bool s_trace_movie = (std::getenv("W2048_TRACE_MOVIE") != nullptr) ||
                                    (std::getenv("W2048_MOVIE_DIAG") != nullptr);
        static uint64_t s_last_fail = 0;
        const uint64_t cur_fail = audiodec_get_failures();
        if (cur_fail > s_last_fail) {
            uint64_t a_bufs = 0, a_loud = 0;
            hle_audio_out_stats(&a_bufs, nullptr, &a_loud, nullptr);
            std::fprintf(stderr,
                         "[movie-diag] WARNING: audio decode failure (%llu failures) at frame %u: v_pics=%llu, demux=%llu, a_units=%llu, a_bufs=%llu (loud=%llu)\n",
                         (unsigned long long)cur_fail,
                         g_guest_frames,
                         (unsigned long long)video_get_pictures_produced(),
                         (unsigned long long)video_get_units_handed_out(),
                         (unsigned long long)audiodec_get_units(),
                         (unsigned long long)a_bufs,
                         (unsigned long long)a_loud);
            s_last_fail = cur_fail;
        } else if (s_trace_movie && (g_guest_frames % 120 == 0 || (g_guest_frames >= 4800 && g_guest_frames <= 5500 && g_guest_frames % 20 == 0))) {
            uint64_t a_bufs = 0, a_loud = 0;
            hle_audio_out_stats(&a_bufs, nullptr, &a_loud, nullptr);
            std::fprintf(stderr,
                         "[movie-diag] frame %u: v_pics=%llu, demux=%llu, a_units=%llu (fail=%llu), a_bufs=%llu (loud=%llu)\n",
                         g_guest_frames,
                         (unsigned long long)video_get_pictures_produced(),
                         (unsigned long long)video_get_units_handed_out(),
                         (unsigned long long)audiodec_get_units(),
                         (unsigned long long)cur_fail,
                         (unsigned long long)a_bufs,
                         (unsigned long long)a_loud);
        }
    }

    if (nav::NavController::instance().is_active()) {
        nav::NavFrameTelem ntelem;
        if (telem != nullptr) {
            ntelem.frame = telem->frame;
            ntelem.vblanks = telem->vblanks;
            ntelem.guest_us = telem->guest_us;
            ntelem.draws = telem->draws;
            ntelem.scene_3d = (telem->scene_3d != 0);
            ntelem.mode_id = telem->mode_id;
            ntelem.mode_name = telem->mode_name;
            ntelem.track = telem->track_name;
            ntelem.race_name = telem->race_name;
            ntelem.reversed = telem->reversed;
            ntelem.race_active = telem->race_active;
            ntelem.pad_polls = telem->ctrl_reads;
            ntelem.screen = telem->screen;
            for (int i = 0; i < telem->recent_count && i < 8; i++) {
                ntelem.fios_recent.push_back(telem->recent_opens[i]);
            }
        } else {
            ntelem.frame = g_guest_frames;
        }

        /* nav.py record: the pad state the guest reads this frame (keyboard + gamepad), sent when it changes. */
        if (nav::NavController::instance().is_recording()) {
            nav::NavController::instance().record_pad_state(ntelem.frame, tally.frames, live_input.buttons, live_input.lx,
                                                            live_input.ly, live_input.rx, live_input.ry);
        }

        auto pause_clock = []() { guest_clock_pause(); };
        auto resume_clock = []() {
            guest_clock_resume();
            if (async.on) {
                async_fn([] { live_pacing_tracker.reset_clock(); }, false, false);
            } else {
                live_pacing_tracker.reset_clock();
            }
        };
        auto show_window_fn = []() { port::show_window(); };
        auto set_title_fn = [](const char *t) { title_set_nav_prefix(t); };
        auto read_mem_fn = [](uint32_t addr) -> uint32_t {
            unsigned char *base = w2048_live_region();
            if (base != nullptr && addr < 0x100000000ull) {
                return *reinterpret_cast<const uint32_t*>(base + addr);
            }
            return 0;
        };
        auto dump_fn = [](const std::string &path, std::string &report) -> bool {
            if (session == nullptr) {
                report = "no session";
                return false;
            }
            std::string prefix = path;
            if (prefix.empty()) {
                prefix = w2048_log_path("nav_dump");
            }
            size_t dot = prefix.rfind('.');
            if (dot != std::string::npos) {
                prefix = prefix.substr(0, dot);
            }
            bool measured = false;
            on_render_thread([&] {
                /* Only the slot the last present went to: the other slots hold older frames (ANOM-096). */
                measured = port::measure_swapchain(*session, &prefix, report, ".ppm",
                                                   port::last_presented_swapchain_index());
            });
            return measured;
        };

        nav::NavController::instance().on_frame(ntelem, pause_clock, resume_clock, dump_fn,
                                               show_window_fn, set_title_fn, read_mem_fn,
                                               live_quit_requested);
    }
    watchdog_ping("guest execution");
}


void w2048_live_frame(void) {
    w2048_live_frame_telem(nullptr);
}

/* Declares a range the runtime allocated as taken in the port's allocator. See live.h. */
void w2048_live_reserve(unsigned address, unsigned size) {
    if (session == nullptr || session->memory == nullptr) {
        return;
    }
    if (const char *const trace = std::getenv("W2048_TRACE_RESERVE"); trace != nullptr && trace[0] != '0') {
        std::fprintf(stderr, "live: reserve 0x%08x + 0x%x\n", address, size);
    }
    /* The runtime reserves its zones while it initialises, before any record exists. A call after that
     * (none today) would race the submit thread's own use of the allocator, so it is an ordered job. */
    if (async.on && async.enq != 0) {
        async_fn([address, size] { session->memory->reserve(address, size); }, false, true);
        return;
    }
    session->memory->reserve(address, size);
}

/* `W2048_TRACE_NOTIF_REGION=1` (gxm.c): trap every access to the notification region. The page is protected against all
 * access; the fault handler unprotects it for good, so a helper thread re-arms it after each hit. The first 24 hits are
 * logged (guest PC, read or write); a region page that is never touched prints nothing but the totals at exit. */
namespace {
struct RegionTrap {
    std::mutex m;
    std::condition_variable cv;
    bool armed_pending = false;
    std::uint32_t address = 0, size = 0;
    std::atomic<unsigned> reads{0}, writes{0};
    std::string name;
    bool started = false;
};
RegionTrap &region_trap = *new RegionTrap;     /* never destroyed: the detached re-arm thread waits on its condition variable at exit */

void region_trap_arm() {
    add_protect(session->memory->state(), region_trap.address, region_trap.size, MemPerm::None, [](Address a, bool write) {
        const unsigned n = (write ? region_trap.writes : region_trap.reads).fetch_add(1);
        if (region_trap.reads + region_trap.writes <= 24) {
            uint32_t pc = 0, lr = 0, tid = 0;
            int tstate = 0;
            const char *hle = nullptr;
            const char *tname = w2048_guest_diag(&pc, &lr, &hle, &tid, &tstate);
            std::fprintf(stderr, "[trap-region] %s: guest %s #%u at 0x%08x, thread \"%s\" PC=0x%08x LR=0x%08x HLE=\"%s\" (present frame %u)\n",
                         region_trap.name.c_str(), write ? "WRITE" : "READ", n + 1, a, tname, pc, lr, hle ? hle : "(none)", tally.frames);
        }
        {
            std::lock_guard<std::mutex> guard(region_trap.m);
            region_trap.armed_pending = true;
        }
        region_trap.cv.notify_one();
        return true;
    });
}
}   // namespace

void w2048_live_trap_region(uint32_t address, uint32_t size, const char *label) {
    if (session == nullptr || session->memory == nullptr || region_trap.started) {
        return;
    }
    region_trap.started = true;
    region_trap.name = label != nullptr ? label : "region";
    region_trap.address = address;
    region_trap.size = size;
    session->memory->reserve(address, size);     /* the page must be one the allocator knows, or the fault is "unhandled" */
    region_trap_arm();
    std::thread([] {
        for (;;) {
            std::unique_lock<std::mutex> lock(region_trap.m);
            region_trap.cv.wait(lock, [] { return region_trap.armed_pending; });
            region_trap.armed_pending = false;
            lock.unlock();
            region_trap_arm();
        }
    }).detach();
    std::fprintf(stderr, "live: trapping %s at 0x%08x + 0x%x (W2048_TRACE_NOTIF_REGION)\n", region_trap.name.c_str(), address, size);
    std::atexit([] {
        std::fprintf(stderr, "[trap-region] %s: %u reads, %u writes in total\n", region_trap.name.c_str(),
                     region_trap.reads.load(), region_trap.writes.load());
    });
}

/* `W2048_TRACE_WRITE_RANGE=<addr>,<size>` (gxm.c, task-83): a read-only trap over a guest range that logs every
 * guest write fault (offset in the range, guest PC/LR, thread, present frame, guest time). Unlike the notification
 * trap it leaves reads alone (the renderer reads textures through the same mapping). Re-armed by a helper thread
 * after each hit, so a burst of stores logs its first store only. Note: the trap's protect segment merges with the
 * texture cache's own segments over the same pages (every callback of a merged segment fires on any fault), so it
 * can mask a missed-dirty defect; the PC list is the deliverable, not the picture. First 400 hits are logged. */
extern "C" uint64_t guest_time_us(void);
namespace {
struct WriteTrap {
    std::mutex m;
    std::condition_variable cv;
    bool armed_pending = false;
    std::uint32_t address = 0, size = 0;
    std::atomic<unsigned> hits{0};
    std::string name;
    bool started = false;
};
WriteTrap &write_trap = *new WriteTrap;

void write_trap_arm() {
    add_protect(session->memory->state(), write_trap.address, write_trap.size, MemPerm::ReadOnly, [](Address a, bool write) {
        const unsigned n = write_trap.hits.fetch_add(1);
        if (n < 400) {
            uint32_t pc = 0, lr = 0, tid = 0;
            int tstate = 0;
            const char *hle = nullptr;
            const char *tname = w2048_guest_diag(&pc, &lr, &hle, &tid, &tstate);
            std::fprintf(stderr, "[trap-write] %s: #%u %s at 0x%08x (+0x%x) thread \"%s\" PC=0x%08x LR=0x%08x HLE=\"%s\" present_frame=%u t=%llu\n",
                         write_trap.name.c_str(), n + 1, write ? "WRITE" : "READ", a, a - write_trap.address, tname, pc, lr,
                         hle ? hle : "(none)", tally.frames, static_cast<unsigned long long>(guest_time_us()));
        }
        {
            std::lock_guard<std::mutex> guard(write_trap.m);
            write_trap.armed_pending = true;
        }
        write_trap.cv.notify_one();
        return true;
    });
}
}   // namespace

void w2048_live_trap_writes(uint32_t address, uint32_t size, const char *label) {
    if (session == nullptr || session->memory == nullptr || write_trap.started) {
        return;
    }
    write_trap.started = true;
    write_trap.name = label != nullptr ? label : "range";
    write_trap.address = address;
    write_trap.size = size;
    write_trap_arm();
    std::thread([] {
        for (;;) {
            std::unique_lock<std::mutex> lock(write_trap.m);
            write_trap.cv.wait(lock, [] { return write_trap.armed_pending; });
            write_trap.armed_pending = false;
            lock.unlock();
            write_trap_arm();
        }
    }).detach();
    std::fprintf(stderr, "live: write-trapping %s at 0x%08x + 0x%x (W2048_TRACE_WRITE_RANGE)\n", write_trap.name.c_str(), address, size);
    std::atexit([] { std::fprintf(stderr, "[trap-write] %s: %u hits in total\n", write_trap.name.c_str(), write_trap.hits.load()); });
}

/* ------------------------------------------------------------------ host audio sink
 *
 * The runtime hands over what `sceAudioOutOutput` was given; this plays it. SDL is here already (the
 * window and the gamepad), so one of the runtime's audio backends lives in the port and the plain
 * build keeps no SDL dependency at all (`src/runtime/audio_backend_sdl.c` compiles to a backend
 * that refuses without W2048_HAVE_LIVE). The queue, its latency budget and the drop counter are the
 * runtime's (`src/runtime/audio_device.c`); this is only a blocking device write, so that the
 * pump thread is paced by the device instead of filling SDL's stream without limit. */
/* `W2048_LIVE_AUDIO_TEST_TONE=1`: prove the sink plays, with the guest out of the loop. One second
 * of a 440 Hz sine goes through the same queue the guest's buffers use, and then the queue depth is
 * sampled while the device drains it - a device that consumes the tone in about a second of wall
 * time is playing; one that leaves it queued is not. This exists because the guest's own buffers are
 * silence (its synthesiser, SceNgs, is not implemented - see the ANOM-044 note), so "the game made
 * no sound" cannot distinguish a broken sink from a silent producer. */
static void audio_selftest(unsigned frequency, unsigned channels) {
    const double seconds = 1.0;
    const unsigned frames = static_cast<unsigned>(frequency * seconds);
    std::vector<short> tone(static_cast<size_t>(frames) * channels);
    for (unsigned frame = 0; frame < frames; frame++) {
        const double value = std::sin(2.0 * 3.14159265358979 * 440.0 * frame / frequency);
        for (unsigned channel = 0; channel < channels; channel++) {
            tone[static_cast<size_t>(frame) * channels + channel] =
                static_cast<short>(value * 12000.0);
        }
    }
    if (!SDL_PutAudioStreamData(audio_sink.stream, tone.data(),
                               static_cast<int>(tone.size() * sizeof(short)))) {
        std::fprintf(stderr, "live: audio test tone: queue failed: %s\n", SDL_GetError());
        return;
    }
    const int frame_bytes = static_cast<int>(channels * sizeof(short));
    const int queued_before = SDL_GetAudioStreamQueued(audio_sink.stream);
    const auto started = std::chrono::steady_clock::now();
    double consumed_s = 0.0;
    double wall_s = 0.0;
    for (int step = 0; step < 40; step++) {
        SDL_Delay(50);
        const int queued = SDL_GetAudioStreamQueued(audio_sink.stream);
        const auto now = std::chrono::steady_clock::now();
        wall_s = std::chrono::duration<double>(now - started).count();
        consumed_s = static_cast<double>(queued_before - queued) / (frequency * frame_bytes);
        if (queued <= 0) {
            break;
        }
    }
    std::fprintf(stderr,
                 "live: audio test tone: pushed %.2f s of 440 Hz; device consumed %.2f s in %.2f s "
                 "of wall time (%s)\n",
                 seconds, consumed_s, wall_s,
                 consumed_s >= 0.9 * wall_s ? "playing at real time" : "NOT keeping up");
}

extern "C" int w2048_live_audio_open(unsigned frequency, unsigned channels, unsigned frames) {
    if (frequency < 8000 || frequency > 192000 || channels == 0 || channels > 2) {
        std::fprintf(stderr, "live: audio: refusing %u Hz %u channel port\n", frequency, channels);
        return 0;
    }
    if (audio_sink.stream != nullptr) {
        if (audio_sink.frequency == frequency && audio_sink.channels == channels) {
            audio_sink.frames = frames;
            return 1;
        }
        SDL_DestroyAudioStream(audio_sink.stream);
        audio_sink.stream = nullptr;
    }
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "live: audio: SDL_InitSubSystem(SDL_INIT_AUDIO) failed: %s\n",
                     SDL_GetError());
        return 0;
    }
    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_S16LE;  /* the Vita's audio out is signed 16-bit interleaved */
    spec.channels = static_cast<int>(channels);
    spec.freq = static_cast<int>(frequency);
    /* A null callback: the stream holds the samples and the device pulls them, which is the same
     * shape as the guest's own ring - the guest pushes a buffer, the device drains it. */
    audio_sink.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr,
                                                 nullptr);
    if (audio_sink.stream == nullptr) {
        std::fprintf(stderr, "live: audio: no playback device: %s\n", SDL_GetError());
        return 0;
    }
    audio_sink.frequency = frequency;
    audio_sink.channels = channels;
    audio_sink.frames = frames;
    if (!SDL_ResumeAudioStreamDevice(audio_sink.stream)) {
        std::fprintf(stderr, "live: audio: could not start the device: %s\n", SDL_GetError());
        return 0;
    }
    const char *const driver = SDL_GetCurrentAudioDriver();
    const char *const device = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    std::fprintf(stderr, "live: audio: playing %u Hz %s, %u frames per guest buffer "
                         "(driver %s, device \"%s\")\n",
                 frequency, channels == 2 ? "stereo" : "mono", frames,
                 driver != nullptr ? driver : "?", device != nullptr ? device : "?");
    const char *const tone_env = std::getenv("W2048_LIVE_AUDIO_TEST_TONE");
    if (tone_env != nullptr && tone_env[0] != '\0' && tone_env[0] != '0') {
        audio_selftest(frequency, channels);
    }
    return 1;
}

/* One device write, blocking until SDL's stream has room. The runtime's device layer owns the
 * queue and its latency budget; all this has to do is not hand SDL more than it can hold, so the
 * caller is paced by the device exactly as `snd_pcm_writei` or `pa_simple_write` paces it. */
extern "C" int w2048_live_audio_write(const short *samples, unsigned frames) {
    if (audio_sink.stream == nullptr || samples == nullptr || frames == 0) {
        return 0;
    }
    const int frame_bytes = static_cast<int>(audio_sink.channels * sizeof(short));
    if (frame_bytes <= 0 || audio_sink.frequency == 0) {
        return 0;
    }
    const int cap_bytes = static_cast<int>(audio_sink.frequency / 4) * frame_bytes;  /* 250 ms */
    for (int waited_ms = 0; SDL_GetAudioStreamQueued(audio_sink.stream) > cap_bytes;
         waited_ms++) {
        if (waited_ms > 4000) {
            std::fprintf(stderr, "live: audio: the device has not drained for 4 s\n");
            return 0;
        }
        SDL_Delay(1);
    }
    const int bytes = static_cast<int>(frames * frame_bytes);
    if (!SDL_PutAudioStreamData(audio_sink.stream, samples, bytes)) {
        std::fprintf(stderr, "live: audio: queue failed: %s\n", SDL_GetError());
        return 0;
    }
    const int queued = SDL_GetAudioStreamQueued(audio_sink.stream);
    const int queued_ms = (queued * 1000) / (static_cast<int>(audio_sink.frequency) * frame_bytes);
    if (queued_ms > audio_sink.deepest_ms) {
        audio_sink.deepest_ms = queued_ms;
    }
    audio_sink.accepted++;
    audio_sink.bytes += static_cast<unsigned long long>(bytes);
    return 1;
}

extern "C" void w2048_live_audio_close(void) {
    if (audio_sink.stream != nullptr) {
        SDL_DestroyAudioStream(audio_sink.stream);
        audio_sink.stream = nullptr;
    }
}

extern "C" void w2048_live_audio_report(void) {
    if (audio_sink.stream == nullptr) {
        return;
    }
    std::fprintf(stderr,
                 "live: audio: %llu buffers played (%.1f s of sound), deepest queue %d ms, "
                 "%d ms now\n",
                 audio_sink.accepted,
                 audio_sink.frequency != 0
                     ? static_cast<double>(audio_sink.accepted * audio_sink.frames) /
                           audio_sink.frequency
                     : 0.0,
                 audio_sink.deepest_ms,
                 (SDL_GetAudioStreamQueued(audio_sink.stream) * 1000) /
                     (static_cast<int>(audio_sink.frequency) *
                      static_cast<int>(audio_sink.channels * sizeof(short))));
}

unsigned w2048_live_get_frame(void) {
    return __atomic_load_n(&tally.frames, __ATOMIC_RELAXED);      /* written by the submit thread in async mode */
}

void w2048_live_report(void) {
    live_pacing_tracker.report();
    if (tally.threw > 0) {
        std::fprintf(stderr,
                     "live: %u records (%u silent, %u failed [%u exceptions thrown], %u not bound, %u sync skipped, "
                     "%u draws without a program), %u frames, %u presented\n",
                     tally.submitted, tally.silent, tally.failed, tally.threw, tally.bound_failed, tally.skipped,
                     tally.no_program, tally.frames, tally.presented);
    } else {
        std::fprintf(stderr,
                     "live: %u records (%u silent, %u failed, %u not bound, %u sync skipped, "
                     "%u draws without a program), %u frames, %u presented\n",
                     tally.submitted, tally.silent, tally.failed, tally.bound_failed, tally.skipped,
                     tally.no_program, tally.frames, tally.presented);
    }
    record_cost_report(stderr);
    spike_report(stderr);
    port::submit_split_report(stderr);
    input_trace_report();
    if (!port::live_time_active() || !live_time_totals.have_start) {
        return;
    }
    using clock = std::chrono::steady_clock;
    const auto now = clock::now();
    const double wall = std::chrono::duration<double>(now - live_time_totals.started).count();
    const double presented_wall = live_time_totals.have_first_frame
        ? std::chrono::duration<double>(now - live_time_totals.first_frame).count()
        : 0.0;
    std::fprintf(stderr,
                 "live: timing: wall %.1f s (load %.1f s, presenting %.1f s); frame callback %.1f s "
                 "of the presenting phase (input %.1f s, flush %.1f s); guest between frames %.1f s\n",
                 wall, wall - presented_wall, presented_wall, live_time_totals.frame,
                 live_time_totals.input, live_time_totals.flush,
                 presented_wall - live_time_totals.frame);
    port::live_time_report(stderr);
}

/* The base of the port's guest region, or null when there is no session. */
unsigned char *w2048_live_region(void) {
    if (session == nullptr || session->memory == nullptr || !session->memory->ready()) {
        return nullptr;
    }
    return session->memory->base();
}

void w2048_live_stop(void) {
    async_stop();
    g_watchdog_running = false;
    if (g_watchdog_thread.joinable()) {
        g_watchdog_thread.join();
    }
    nav::NavController::instance().shutdown();
    w2048_live_report();
    if (live_gamepad != nullptr) {
        SDL_CloseGamepad(live_gamepad);
        live_gamepad = nullptr;
    }
    /* The renderer's objects are deliberately *not* destroyed here. Once a session has presented
     * frames, `delete resources` blocks inside the Vulkan driver - measured with a trace: a run
     * with 719 frames stops at that line, a run that never reached the renderer (100M blocks, no
     * records) tears down in full. The driver parks worker threads of its own ([vkcf]/[vkrt]/[vkps]
     * on llvmpipe) and waits for them.
     *
     * A process that cannot exit is a process that must be killed, which is exactly the shape of
     * the two runs that outlived their own `timeout` by 88 and 55 minutes: `timeout` sends SIGTERM,
     * SDL's handler swallowed it, and the teardown would have waited for ever as well. Nothing here
     * is needed at exit: the guest region and the device go with the process, and the shader
     * pipeline cache has already been written by the per-frame check in `swap_window`. */
    resources = nullptr;
    session = nullptr;
}

void w2048_live_read_pad(unsigned *buttons, unsigned char *lx, unsigned char *ly, unsigned char *rx, unsigned char *ry) {
    if (session == nullptr) {
        if (buttons) *buttons = 0;
        if (lx) *lx = 128;
        if (ly) *ly = 128;
        if (rx) *rx = 128;
        if (ry) *ry = 128;
        return;
    }
    /* A guest read is the moment the state is wanted, so sample it here rather than serving the
     * last frame boundary's snapshot. Everything here runs on the same cooperative host thread as
     * the frame callback, so there is no concurrent access to update. */
    update_live_input();
    if (buttons) *buttons = live_input.buttons;
    if (lx) *lx = live_input.lx;
    if (ly) *ly = live_input.ly;
    if (rx) *rx = live_input.rx;
    if (ry) *ry = live_input.ry;
}

int w2048_live_should_quit(void) {
    /* The runtime asks this from inside its own dispatch loop, between frame boundaries, and the
     * close button only becomes `SDL_EVENT_QUIT` when the event queue is drained. Without this poll
     * the flag stayed false until the next frame, which is exactly "clicking X does nothing" for a
     * guest that is not presenting. */
    if (!live_quit_requested) {
        poll_live_events();
    }
    return live_quit_requested ? 1 : 0;
}

void w2048_live_read_touch(unsigned port, int *active, int *x, int *y, int *force) {
    if (active) *active = 0;
    if (x) *x = 0;
    if (y) *y = 0;
    if (force) *force = 0;
    if (session == nullptr) {
        return;
    }
    if (port != 0 /* SCE_TOUCH_PORT_FRONT */) {
        return;
    }
    if (nav::NavController::instance().is_active() && nav::NavController::instance().input_state().touch.active) {
        const auto &nav_touch = nav::NavController::instance().input_state().touch;
        if (active) *active = nav_touch.down ? 1 : 0;
        const float max_x = 1919.0f;
        const float max_y = 1087.0f;
        float px = nav_touch.x * max_x / 959.0f;
        float py = nav_touch.y * max_y / 543.0f;
        px = std::min(std::max(px, 0.0f), max_x);
        py = std::min(std::max(py, 0.0f), max_y);
        if (x) *x = static_cast<int>(px + 0.5f);
        if (y) *y = static_cast<int>(py + 0.5f);
        if (force) *force = nav_touch.down ? 128 : 0;
        return;
    }
    /* A click between two frame boundaries is still a touch now, so drain the queue here - the same
     * reason the pad read polls before the first frame exists. */
    poll_live_events();
    if (!live_touch.down) {
        return;
    }
    int width = 0, height = 0;
    int win_w = 0, win_h = 0;
    if (session->frame != nullptr) {
        width = session->frame->drawable_width();
        height = session->frame->drawable_height();
        port::window_size(*session, win_w, win_h);
    }
    if (width <= 0 || height <= 0) {
        return;
    }
    /* SDL mouse events are in window coordinates; the renderer's picture is placed in drawable pixels.
     * Convert, then map through the picture's letterbox rectangle (Vita3K's render_frame stores it in
     * display->viewport_*; it is zero until the first presented frame, then the whole drawable is the
     * picture). A pointer in a bar reports no touch. */
    float px = live_touch.x;
    float py = live_touch.y;
    if (win_w > 0 && win_h > 0) {
        px = live_touch.x * static_cast<float>(width) / static_cast<float>(win_w);
        py = live_touch.y * static_cast<float>(height) / static_cast<float>(win_h);
    }
    float vx = 0.0f, vy = 0.0f;
    float vw = static_cast<float>(width), vh = static_cast<float>(height);
    if (session->display != nullptr && session->display->viewport_w > 0.0f && session->display->viewport_h > 0.0f) {
        vx = session->display->viewport_x;
        vy = session->display->viewport_y;
        vw = session->display->viewport_w;
        vh = session->display->viewport_h;
    }
    const bool bars_x = vx > 0.5f || vw < static_cast<float>(width) - 0.5f;
    const bool bars_y = vy > 0.5f || vh < static_cast<float>(height) - 0.5f;
    if ((bars_x && (px < vx || px >= vx + vw)) || (bars_y && (py < vy || py >= vy + vh))) {
        return;
    }
    /* The panel's active area is 0..1919 by 0..1087 (SceTouchPanelInfo, and the panel the game is
     * told about), while the window shows the same picture at `vw` by `vh`. Clamp rather than
     * let a pointer outside the window report a coordinate off the panel. */
    const float max_x = 1919.0f;
    const float max_y = 1087.0f;
    float panel_x = (px - vx) * max_x / std::max(vw - 1.0f, 1.0f);
    float panel_y = (py - vy) * max_y / std::max(vh - 1.0f, 1.0f);
    panel_x = std::min(std::max(panel_x, 0.0f), max_x);
    panel_y = std::min(std::max(panel_y, 0.0f), max_y);
    if (active) *active = 1;
    if (x) *x = static_cast<int>(panel_x + 0.5f);
    if (y) *y = static_cast<int>(panel_y + 0.5f);
    if (force) *force = 128;
    /* `W2048_TRACE_INPUT` or `W2048_LIVE_INPUT_TRACE`: the panel coordinate the guest is told, next
     * to the window pixel the click arrived at and the drawable size the mapping used. A tap that
     * "does nothing" is either the wrong panel coordinate or no touch at all, and those are one
     * line apart (GUARDRAILS 17); the guest asks once per frame and per update, so print only when
     * the answer changes. */
    static bool verbose_loaded = false;
    static bool verbose = false;
    if (!verbose_loaded) {
        const char *const trace = std::getenv("W2048_TRACE_INPUT");
        verbose = input_trace_enabled() ||
                  (trace != nullptr && trace[0] != '\0' && trace[0] != '0');
        verbose_loaded = true;
    }
    static int traced_x = -1;
    static int traced_y = -1;
    const int reported_x = static_cast<int>(panel_x + 0.5f);
    const int reported_y = static_cast<int>(panel_y + 0.5f);
    if (verbose && (traced_x != reported_x || traced_y != reported_y)) {
        traced_x = reported_x;
        traced_y = reported_y;
        std::fprintf(stderr, "input: touch %.0f,%.0f of %dx%d (window %dx%d, picture %.0f,%.0f %.0fx%.0f) -> panel %d,%d\n",
                     static_cast<double>(live_touch.x), static_cast<double>(live_touch.y), width,
                     height, win_w, win_h, static_cast<double>(vx), static_cast<double>(vy),
                     static_cast<double>(vw), static_cast<double>(vh), traced_x, traced_y);
    }
}

static void notify_vertex_program_impl(uint32_t guest_vp_addr, uint32_t guest_gxp_addr,
                                       const void *attrs, uint32_t attr_count,
                                       const void *streams, uint32_t stream_count,
                                       uint64_t key_hash) {
    if (!session || !session->renderer) return;
    MemState &mem = session->memory->state();
    renderer::State &renderer = *session->renderer;
    auto *const program = Ptr<SceGxmVertexProgram>(guest_vp_addr).get(mem);
    const SceGxmProgram *const gxp = Ptr<SceGxmProgram>(guest_gxp_addr).get(mem);
    if (!program || !gxp) return;

    std::vector<SceGxmVertexAttribute> attributes(attr_count);
    std::vector<SceGxmVertexStream> vstreams(stream_count);
    if (attrs && attr_count > 0) {
        std::memcpy(attributes.data(), attrs, attr_count * sizeof(SceGxmVertexAttribute));
    }
    if (streams && stream_count > 0) {
        std::memcpy(vstreams.data(), streams, stream_count * sizeof(SceGxmVertexStream));
    }

    std::memset(&program->attributes, 0, sizeof program->attributes);
    std::memset(&program->streams, 0, sizeof program->streams);
    ::new (&program->attributes) std::vector<SceGxmVertexAttribute>(std::move(attributes));
    ::new (&program->streams) std::vector<SceGxmVertexStream>(std::move(vstreams));
    program->key_hash = key_hash;

    std::memset(&program->renderer_data, 0, sizeof program->renderer_data);
    ::new (&program->renderer_data) std::unique_ptr<renderer::VertexProgram>();
    if (!renderer::create(program->renderer_data, renderer, *gxp, renderer.gxp_ptr_map, program->attributes)) {
        LOG_WARN("live: could not create vertex program 0x{:08x}", guest_vp_addr);
        return;
    }
    const uint64_t prog_key = (static_cast<uint64_t>(guest_gxp_addr) << 32) | 2u;
    session->prepared_programs[guest_vp_addr] = prog_key;

    auto *vk_state = reinterpret_cast<renderer::vulkan::VKState *>(session->renderer.get());
    if (vk_state) {
        shader::Hints hints;
        hints.attributes = &program->attributes;
        for (int i = 0; i < 16; ++i) {
            hints.vertex_textures[i] = SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
        }
        vk_state->pipeline_cache.precompile_shader(program->renderer_data->hash, *gxp, hints, false);
    }
}

static void notify_fragment_program_impl(uint32_t guest_fp_addr, uint32_t guest_gxp_addr,
                                         const void *blend_state, uint32_t vertex_program) {
    if (!session || !session->renderer) return;
    MemState &mem = session->memory->state();
    renderer::State &renderer = *session->renderer;
    auto *const program = Ptr<SceGxmFragmentProgram>(guest_fp_addr).get(mem);
    const SceGxmProgram *const gxp = Ptr<SceGxmProgram>(guest_gxp_addr).get(mem);
    if (!program || !gxp) return;

    std::memset(&program->renderer_data, 0, sizeof program->renderer_data);
    ::new (&program->renderer_data) std::unique_ptr<renderer::FragmentProgram>();
    if (!renderer::create(program->renderer_data, renderer, *gxp, nullptr, renderer.gxp_ptr_map)) {
        LOG_WARN("live: could not create fragment program 0x{:08x}", guest_fp_addr);
        return;
    }
    if (blend_state) {
        auto *const pipeline = reinterpret_cast<renderer::vulkan::VKFragmentProgram *>(
            program->renderer_data.get());
        if (pipeline) {
            std::memcpy(&pipeline->blending, blend_state, sizeof pipeline->blending);
            pipeline->blending_hash = XXH_INLINE_XXH3_64bits(&pipeline->blending, sizeof pipeline->blending);
        }
    }
    const uint64_t prog_key = (static_cast<uint64_t>(guest_gxp_addr) << 32) | 1u;
    session->prepared_programs[guest_fp_addr] = prog_key;

    auto *vk_state = reinterpret_cast<renderer::vulkan::VKState *>(session->renderer.get());
    if (vk_state) {
        auto *vkfrag = reinterpret_cast<renderer::vulkan::VKFragmentProgram *>(program->renderer_data.get());
        if (vkfrag && vkfrag->textures_used.none()) {
            shader::Hints hints;
            hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
            vk_state->pipeline_cache.precompile_shader(vkfrag->hash, *gxp, hints, false);
            hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB;
            vk_state->pipeline_cache.precompile_shader(vkfrag->hash, *gxp, hints, false);
        }
    }
}

static void notify_precomputed_impl(uint32_t guest_fragment_program,
                                    const uint32_t *texture_formats,
                                    uint32_t texture_count) {
    if (!session || !session->renderer || !texture_formats || texture_count == 0) return;
    MemState &mem = session->memory->state();
    auto *const program = Ptr<SceGxmFragmentProgram>(guest_fragment_program).get(mem);
    if (!program || !program->renderer_data) return;
    const SceGxmProgram *const gxp = program->program.get(mem);
    if (!gxp) return;

    auto *vk_state = reinterpret_cast<renderer::vulkan::VKState *>(session->renderer.get());
    if (!vk_state) return;
    auto *vkfrag = reinterpret_cast<renderer::vulkan::VKFragmentProgram *>(program->renderer_data.get());
    if (!vkfrag) return;

    shader::Hints hints;
    hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ABGR;
    for (uint32_t i = 0; i < 16; ++i) {
        hints.fragment_textures[i] = (i < texture_count && texture_formats[i] != 0)
            ? static_cast<SceGxmTextureFormat>(texture_formats[i])
            : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    }
    vk_state->pipeline_cache.precompile_shader(vkfrag->hash, *gxp, hints, false);
    hints.color_format = SCE_GXM_COLOR_FORMAT_U8U8U8U8_ARGB;
    vk_state->pipeline_cache.precompile_shader(vkfrag->hash, *gxp, hints, false);
}

/* In async mode the three program hooks are ordered jobs: they build host objects inside the guest's
 * program object and must run before any record that names it, and the caller's argument buffers do
 * not outlive the call, so they are copied here. */
void w2048_live_notify_vertex_program_created(uint32_t guest_vp_addr, uint32_t guest_gxp_addr,
                                              const void *attrs, uint32_t attr_count,
                                              const void *streams, uint32_t stream_count,
                                              uint64_t key_hash) {
    if (!async.on) {
        notify_vertex_program_impl(guest_vp_addr, guest_gxp_addr, attrs, attr_count, streams, stream_count, key_hash);
        return;
    }
    std::vector<unsigned char> a, st;
    if (attrs != nullptr && attr_count > 0) {
        a.assign(static_cast<const unsigned char *>(attrs),
                 static_cast<const unsigned char *>(attrs) + attr_count * sizeof(SceGxmVertexAttribute));
    }
    if (streams != nullptr && stream_count > 0) {
        st.assign(static_cast<const unsigned char *>(streams),
                  static_cast<const unsigned char *>(streams) + stream_count * sizeof(SceGxmVertexStream));
    }
    async_fn([=] {
        notify_vertex_program_impl(guest_vp_addr, guest_gxp_addr, a.empty() ? nullptr : a.data(), attr_count,
                                   st.empty() ? nullptr : st.data(), stream_count, key_hash);
    }, false, false);
}

void w2048_live_notify_fragment_program_created(uint32_t guest_fp_addr, uint32_t guest_gxp_addr,
                                                const void *blend_state, uint32_t vertex_program) {
    if (!async.on) {
        notify_fragment_program_impl(guest_fp_addr, guest_gxp_addr, blend_state, vertex_program);
        return;
    }
    std::vector<unsigned char> b;
    if (blend_state != nullptr) {
        const std::size_t n = sizeof(renderer::vulkan::VKFragmentProgram::blending);
        b.assign(static_cast<const unsigned char *>(blend_state), static_cast<const unsigned char *>(blend_state) + n);
    }
    async_fn([=] {
        notify_fragment_program_impl(guest_fp_addr, guest_gxp_addr, b.empty() ? nullptr : b.data(), vertex_program);
    }, false, false);
}

void w2048_live_notify_precomputed_fragment_textures(uint32_t guest_fragment_program,
                                                     const uint32_t *texture_formats,
                                                     uint32_t texture_count) {
    if (!async.on) {
        notify_precomputed_impl(guest_fragment_program, texture_formats, texture_count);
        return;
    }
    if (texture_formats == nullptr || texture_count == 0) {
        return;
    }
    std::vector<uint32_t> f(texture_formats, texture_formats + texture_count);
    async_fn([=] { notify_precomputed_impl(guest_fragment_program, f.data(), texture_count); }, false, false);
}

static void note_race_start_impl() {
    if (!session || !session->renderer) return;
    auto *vk_state = reinterpret_cast<renderer::vulkan::VKState *>(session->renderer.get());
    if (vk_state) {
        vk_state->pipeline_cache.drain_async_compilations();
        vk_state->pipeline_cache.save_pipeline_cache();
    }
}

void w2048_live_note_race_start(void) {
    if (async.on) {
        /* drains the pipeline compiler and saves the cache: on the renderer's thread, and wait for it */
        async_fn([] { note_race_start_impl(); }, false, true);
        return;
    }
    note_race_start_impl();
}

void w2048_live_set_target_fps(uint32_t fps) {
    if (async.on) {
        async_fn([fps] { live_pacing_tracker.set_target_fps(fps); }, false, false);
        return;
    }
    live_pacing_tracker.set_target_fps(fps);
}

uint32_t w2048_live_get_target_fps(void) {
    return live_pacing_tracker.target_fps;
}


/* ---- async API for the runtime (gxm_live.c) ---- */
int w2048_live_async_on(void) { return async.on ? 1 : 0; }

/* Drain: every job pushed so far has run on return. Counted as a barrier on both sides. */
void w2048_live_async_barrier(void) {
    if (!async.on) {
        return;
    }
    async_fn(nullptr, true, true);
}

uint64_t w2048_live_async_seq(void) { return async.on ? async.enq : 0; }
uint64_t w2048_live_async_newframe_seq(void) { return async.on ? async.last_newframe_seq : 0; }

/* Block (host thread, no fiber switch) until job `seq` retired. kind 0 = display gate, 1 = notification. */
void w2048_live_async_wait(uint64_t seq, int kind) {
    if (!async.on || seq == 0) {
        return;
    }
    if (kind == 0) {
        async.gate_waits++;
        if (vfy.weaken_gate) {
            return;                       /* instrument validation: the display gate is off */
        }
    } else if (vfy.weaken_notif) {
        return;
    }
    async_wait_retired(seq, kind == 0 ? WAIT_GATE : WAIT_NOTIF);
}

/* EndScene carried notifications (address, value): remember which job set them. */
void w2048_live_async_note_notification(uint32_t addr, uint32_t value) {
    if (!async.on || addr == 0) {
        return;
    }
    AsyncState::NotifSlot &slot = async.notif[(addr >> 2) & 63u];
    slot.addr = addr;
    slot.value = value;
    slot.seq = async.enq;
}

/* sceGxmNotificationWait(addr, value): drain only to the EndScene that set it (DESIGN.md section 13).
 * An (addr, value) that was never set is a full drain, counted. */
void w2048_live_async_notification_wait(uint32_t addr, uint32_t value) {
    if (!async.on) {
        return;
    }
    async.notif_waits++;
    if (vfy.weaken_notif) {
        return;
    }
    const AsyncState::NotifSlot &slot = async.notif[(addr >> 2) & 63u];
    if (slot.addr == addr && slot.value == value && slot.seq != 0) {
        async_wait_retired(slot.seq, WAIT_NOTIF);
    } else {
        async.notif_drains++;
        async_wait_retired(async.enq, WAIT_NOTIF);
    }
}

uint64_t w2048_live_async_barrier_count(void) { return async.barrier_exec.load(); }

/* Verify mode (gxm.c, at a Draw): a range the submit thread will read when it executes this Draw. Hashed now. */
int w2048_live_verify_on(void) { return (async.on && vfy.on) ? 1 : 0; }

void w2048_live_verify_note(int cls, uint32_t addr, uint32_t len) {
    if (!async.on || !vfy.on || cls < 0 || cls >= VC_COUNT || len == 0) {
        return;
    }
    VItem it;
    it.cls = static_cast<std::uint8_t>(cls);
    it.addr = addr;
    it.len = len;
    it.hash = verify_hash(vfy.gmemo, cls, addr, len, g_guest_frames);
    if (cls != VC_TEX && len <= 4096) {
        if (const std::uint8_t *const p = verify_mem(addr, len)) {
            it.copy.assign(p, p + len);
        }
    }
    vfy.pending.push_back(it);
    vfy.notes++;
    vfy.noted_bytes += len;
}

} // extern "C"
