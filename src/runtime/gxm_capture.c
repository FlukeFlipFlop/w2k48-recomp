// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* Runtime GXM capture writer for WipEout 2048 recompilation.
 *
 * Implements the version 3 capture format described in
 * `src/renderer/include/port/capture.h` and reproduces the recorder behaviour
 * of `Vita3K/vita3k/renderer/src/batch.cpp`.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L   /* clock_gettime under -std=c11 (the unit tests) */
#endif
#include "gxm_capture.h"
#include "gxm_live.h"
#include "thread.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TOTAL_PAGES 1048576u
/* A captured frame is a whole scene's inputs: render targets, depth, uniform rings, programs, vertex
 * and index streams, and now the texture images. The old 64 Ki budget (256 MB) was reached before
 * the world pass had asked for anything, and `gxm_capture_page` returned silently when it was full -
 * so a capture looked complete and carried none of the world's textures. 128 Ki is 512 MB of address
 * space, resident only where a page is written, and the exhaustion warning below makes the next
 * ceiling a number in the log instead of a silent gap. */
#define MAX_CAPTURED_PAGES 131072u
#define MAX_COMMANDS 65536u
#define AUX_ARENA_SIZE (32 * 1024 * 1024u)

typedef struct {
    uint8_t opcode;
    uint8_t flags;
    uint8_t kind;
    uint8_t reserved;
    uint8_t data[32];
    uint32_t aux_size;
    uint32_t aux_offset;
} CapturedCmd;

/* A capture is a snapshot, so a page keeps its bytes and not its address: the emulator's recorder
 * learned this the hard way (a page read at flush time was gone by then) and with
 * `W2048_CAPTURE_FRAMES > 1` the same shape is wrong here even though the memory stays mapped - the
 * bytes would be a later frame's. 64 Ki pages of 4 KiB is 256 MB of address space, resident only
 * where written. */
typedef struct {
    uint32_t address;
    uint8_t bytes[4096];
} CapturedPage;

static uint8_t *guest_mem = NULL;
static bool capture_enabled = false;
static bool capture_finished = false;
static char capture_path[512] = {0};
static uint32_t first_frame = 1;
static uint32_t frames_to_record = 1;
static uint32_t frames_seen = 0;
static uint32_t frames_recorded = 0;

static uint64_t *page_bitset = NULL;
static CapturedPage *captured_pages = NULL;
static uint32_t captured_page_count = 0;
static bool page_budget_reported = false;

/* `W2048_CAPTURE_ON_FORMAT=<hex>`: do not record anything until a draw targets a colour surface
 * whose base format matches, then record `W2048_CAPTURE_FRAMES` frames starting
 * `W2048_CAPTURE_AFTER` frames later (default 0).
 *
 * A frame number cannot name a moment across runs - the frontend's own duration depends on how fast
 * the presses arrive, so the same race lands on a different frame each time and a capture keyed to an
 * index lands on a menu card (measured: frame 2850 was the "EMPIRE CLIMB" event card, not the race).
 * A colour surface's format is a property of *what is being rendered*: this game's 3D scene renders
 * into an HDR surface (`SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10`, 0x41000000) while every frontend
 * target is 0x00100000, so "a draw targets an HDR surface" means "the world is on screen" and it does
 * not care what frame it happens on. The same switch and the same rule exist in the emulator's
 * recorder, so both sides capture the same moment. */
static uint32_t trigger_format = 0;
static uint32_t trigger_after = 0;
static bool trigger_armed = false;

/* `W2048_CAPTURE_ON_RACE=1`: the anchor is the engine asking for a track profile (the same moment
 * `W2048_TRACE_RACE` reports as `race: profile=... track=... [ok]`), and the capture itself starts at
 * the first frame *after* that whose draw count reaches `W2048_CAPTURE_MIN_DRAWS` (default 200). Two
 * stages, because either alone is wrong: the profile request happens seconds before anything is drawn
 * (asset loading), and a draw count alone is reached by the boot screens too - the HDR-format trigger
 * measured that by firing at frame 1. The count is taken from the records the capture already sees,
 * so no frame index is involved and click speed cannot move it. */
static bool race_pending = false;
static uint32_t race_min_draws = 200;
static uint32_t frame_draws = 0;
static int race_probe_lines = 0;

static CapturedCmd *captured_cmds = NULL;
static uint32_t captured_cmd_count = 0;
static uint8_t *aux_arena = NULL;
static uint32_t aux_arena_used = 0;

void gxm_capture_init(uint8_t *guest_memory) {
    guest_mem = guest_memory;
    const char *path = getenv("W2048_CAPTURE");
    if (path == NULL || *path == '\0') {
        capture_enabled = false;
        return;
    }

    strncpy(capture_path, path, sizeof(capture_path) - 1);
    capture_path[sizeof(capture_path) - 1] = '\0';
    capture_enabled = true;
    capture_finished = false;
    first_frame = 1;
    frames_to_record = 1;
    frames_seen = 0;
    frames_recorded = 0;
    captured_page_count = 0;
    page_budget_reported = false;
    captured_cmd_count = 0;
    aux_arena_used = 0;

    const char *start_env = getenv("W2048_CAPTURE_START");
    if (start_env != NULL && *start_env != '\0') {
        long val = strtol(start_env, NULL, 10);
        if (val > 0) {
            first_frame = (uint32_t)val;
        }
    }

    const char *format_env = getenv("W2048_CAPTURE_ON_FORMAT");
    if (format_env != NULL && *format_env != '\0') {
        trigger_format = (uint32_t)strtoul(format_env, NULL, 0) & 0xF1800000u;
        const char *after_env = getenv("W2048_CAPTURE_AFTER");
        if (after_env != NULL && *after_env != '\0') {
            const long value = strtol(after_env, NULL, 10);
            if (value > 0) {
                trigger_after = (uint32_t)value;
            }
        }
        /* Nothing is recorded until the trigger fires: the boot is minutes of frontend frames, and
         * the command and page budgets are what a capture of it would spend. */
        first_frame = 0xFFFFFFFFu;
        fprintf(stderr, "gxm-capture: waiting for a draw into colour format 0x%08x, then %u "
                        "frame(s) later\n", (unsigned)trigger_format, (unsigned)trigger_after);
    }

    const char *race_env = getenv("W2048_CAPTURE_ON_RACE");
    if (race_env != NULL && *race_env != '\0' && race_env[0] != '0') {
        const char *min_env = getenv("W2048_CAPTURE_MIN_DRAWS");
        if (min_env != NULL && *min_env != '\0') {
            const long value = strtol(min_env, NULL, 10);
            if (value > 0) {
                race_min_draws = (uint32_t)value;
            }
        }
        const char *after_env = getenv("W2048_CAPTURE_AFTER");
        if (after_env != NULL && *after_env != '\0') {
            const long value = strtol(after_env, NULL, 10);
            if (value > 0) {
                trigger_after = (uint32_t)value;
            }
        }
        first_frame = 0xFFFFFFFFu;
        trigger_format = 0xFFFFFFFFu; /* "armed by the race", distinguished from a format trigger */
        fprintf(stderr, "gxm-capture: waiting for the race (track profile, then a frame with >= %u "
                        "draws), then %u frame(s) later\n", (unsigned)race_min_draws,
                (unsigned)trigger_after);
    }

    const char *frames_env = getenv("W2048_CAPTURE_FRAMES");
    if (frames_env != NULL && *frames_env != '\0') {
        long val = strtol(frames_env, NULL, 10);
        if (val > 0) {
            frames_to_record = (uint32_t)val;
        }
    }

    if (page_bitset == NULL) {
        page_bitset = (uint64_t *)calloc(TOTAL_PAGES / 64, sizeof(uint64_t));
    } else {
        memset(page_bitset, 0, (TOTAL_PAGES / 64) * sizeof(uint64_t));
    }

    if (captured_pages == NULL) {
        captured_pages = (CapturedPage *)malloc(MAX_CAPTURED_PAGES * sizeof(CapturedPage));
    }

    if (captured_cmds == NULL) {
        captured_cmds = (CapturedCmd *)malloc(MAX_COMMANDS * sizeof(CapturedCmd));
    }

    if (aux_arena == NULL) {
        aux_arena = (uint8_t *)malloc(AUX_ARENA_SIZE);
    }

    atexit(gxm_capture_finish);

    fprintf(stderr, "gxm-capture: enabled (%s), capturing %u frame(s) from frame %u\n",
            capture_path, frames_to_record, first_frame);
}

bool gxm_capture_is_active(void) {
    return capture_enabled && !capture_finished;
}

void gxm_capture_page(uint32_t address, int depth) {
    if (!capture_enabled || guest_mem == NULL) {
        return;
    }
    const uint32_t page = address & 0xFFFFF000u;
    const uint32_t page_idx = page >> 12;
    if (page_idx >= TOTAL_PAGES) {
        return;
    }
    if (page_bitset[page_idx / 64] & (1ULL << (page_idx % 64))) {
        return;
    }
    if (captured_page_count >= MAX_CAPTURED_PAGES) {
        if (!page_budget_reported) {
            page_budget_reported = true;
            fprintf(stderr,
                    "gxm-capture: page budget exhausted at %u pages (%.0f MB) - everything asked for "
                    "from here on is missing from the capture\n",
                    MAX_CAPTURED_PAGES, MAX_CAPTURED_PAGES * 4096.0 / 1e6);
        }
        return;
    }
    page_bitset[page_idx / 64] |= (1ULL << (page_idx % 64));
    {
        CapturedPage *const captured = &captured_pages[captured_page_count++];
        captured->address = page;
        memcpy(captured->bytes, guest_mem + page, sizeof(captured->bytes));
    }

    if (depth > 0) {
        const uint32_t *const words = (const uint32_t *)(guest_mem + page);
        for (int i = 0; i < 64; i++) {
            const uint32_t val = words[i];
            if (val >= 0x60000000u) {
                gxm_capture_page(val, depth - 1);
            }
        }
    }
}

/* Called from the FIOS path when the engine asks for a track profile: stage one of the race trigger. */
void gxm_capture_note_race_start(void) {
    if (!capture_enabled || trigger_format != 0xFFFFFFFFu || race_pending || trigger_armed) {
        return;
    }
    race_pending = true;
    fprintf(stderr, "gxm-capture: track profile requested; waiting for a frame with >= %u draws\n",
            (unsigned)race_min_draws);
    fflush(stderr);
}

/* Called from `gxm_begin_scene` with the colour surface's format: the first match arms the capture. */
void gxm_capture_note_colour_format(uint32_t format) {
    if (!capture_enabled || trigger_armed || trigger_format == 0) {
        return;
    }
    if ((format & 0xF1800000u) != trigger_format) {
        return;
    }
    trigger_armed = true;
    first_frame = frames_seen + 1 + trigger_after;
    fprintf(stderr, "gxm-capture: armed by colour format 0x%08x at frame %u; recording %u frame(s) "
                    "from frame %u\n", (unsigned)format, (unsigned)(frames_seen + 1),
            (unsigned)frames_to_record, (unsigned)first_frame);
}

void gxm_capture_range(uint32_t address, uint32_t size, int depth) {
    if (!capture_enabled || size == 0 || size > 64u * 1024u * 1024u ||
        (uint64_t)address + size > 0x100000000ULL) {
        return;
    }
    const uint32_t start_page = address & 0xFFFFF000u;
    const uint32_t end_page = (address + size - 1) & 0xFFFFF000u;
    for (uint32_t page = start_page; page <= end_page; page += 4096) {
        gxm_capture_page(page, depth);
        if (page == 0xFFFFF000u) {
            break;
        }
    }
}

/* ---- texture images -------------------------------------------------------------------------
 *
 * A `SetState(Texture)` payload carries the whole `SceGxmTexture`, whose data address is packed into
 * a bitfield, so `look_at_payload`'s "a payload word above 0x60000000 is a pointer" heuristic cannot
 * see it (`data_addr` holds the address shifted right by two). Without this the capture had no
 * texture pixels at all: of the 105 PVRTC-II textures one race frame binds, 86 were absent, 15
 * partly present and 2 complete, which is why a replay of that frame came out black.
 *
 * The size is the renderer's own, not a second derivation: `capture_mip_bytes` mirrors
 * `gxm::texture_size_first_mip` (Vita3K `gxm/src/textures.cpp`), the function that decides how far
 * the decode reads. ANOM-045 is what a re-derived size costs when it disagrees with the consumer.
 *
 * Depth 0: texture pixels are arbitrary bytes in which roughly one word in 2^3 looks like a guest
 * pointer, so following them would spend the whole page budget on addresses that were never objects.
 */

#define SCE_GXM_TEXTURE_BASE_FORMAT_MASK 0x9F000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U8 0x00000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_S8 0x01000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4 0x02000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2 0x03000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U16 0x04000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_S16 0x05000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_F16 0x06000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U8U8 0x07000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_S8S8 0x08000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U16U16 0x09000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_S16S16 0x0A000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_F16F16 0x0B000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8 0x0C000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8 0x0D000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10 0x0E000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U16U16U16U16 0x0F000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_S16S16S16S16 0x10000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16 0x11000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U32 0x12000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_S32 0x13000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_F32 0x14000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_F32M 0x15000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8 0x16000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_X8U24 0x17000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_F32F32 0x18000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U32U32 0x19000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9 0x1A000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10 0x1B000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10 0x1C000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP 0x80000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP 0x81000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP 0x82000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP 0x83000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 0x85000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 0x86000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_UBC3 0x87000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_P4 0x94000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_P8 0x95000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8 0x98000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8 0x99000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_UBC4 0x9A000000u
#define SCE_GXM_TEXTURE_BASE_FORMAT_UBC5 0x9B000000u

static uint32_t capture_bits_per_pixel(uint32_t base) {
    switch (base) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P8:
        return 8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8:
        return 24;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8S8S8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2U10U10U10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8S8S8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
    case SCE_GXM_TEXTURE_BASE_FORMAT_SE5M9M9M9:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F11F11F10:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U2F10F10F10:
        return 32;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16U16U16U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16S16S16S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16F16F16F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U32U32:
        return 64;
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
        return 2;
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
        return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
        return 8;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U4U4U4U4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U3U3U2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F16:
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8S8:
        return 16;
    default:
        return 0;
    }
}

static void capture_block_size(uint32_t base, uint32_t *block_width, uint32_t *block_height) {
    switch (base) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII2BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT2BPP:
        *block_width = 8;
        *block_height = 4;
        return;
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRT4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_PVRTII4BPP:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC1:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC2:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC3:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC4:
    case SCE_GXM_TEXTURE_BASE_FORMAT_UBC5:
    case SCE_GXM_TEXTURE_BASE_FORMAT_P4:
        *block_width = 4;
        *block_height = 4;
        return;
    default:
        *block_width = 1;
        *block_height = 1;
        return;
    }
}

static uint32_t capture_align(uint32_t value, uint32_t to) {
    return (to <= 1) ? value : ((value + to - 1) / to) * to;
}

static uint32_t capture_next_power_of_two(uint32_t value) {
    uint32_t result = 1;
    while (result < value && result < (1u << 31)) {
        result <<= 1;
    }
    return result;
}

/* One mip, `width` x `height` after the alignment the texture type applies. */
static uint32_t capture_mip_bytes(uint32_t base, uint32_t width, uint32_t height, uint32_t type) {
    uint32_t block_width = 1;
    uint32_t block_height = 1;
    capture_block_size(base, &block_width, &block_height);

    if (type == 4 || type == 5) { /* SWIZZLED_ARBITRARY, CUBE_ARBITRARY */
        width = capture_next_power_of_two(width);
        height = capture_next_power_of_two(height);
    } else if (type == 6) { /* TILED */
        width = capture_align(width, 32);
        height = capture_align(height, 32);
    } else if (type == 0) { /* LINEAR */
        width = capture_align(width, 8);
    }
    width = capture_align(width, block_width);
    height = capture_align(height, block_height);

    const uint32_t bits = capture_bits_per_pixel(base);
    if (bits == 0) {
        return 0;
    }
    const uint32_t block_bytes = (block_width * block_height * bits) / 8;
    const uint32_t block_shift = (block_width * block_height <= 1) ? 0
        : (block_width * block_height <= 2)  ? 1
        : (block_width * block_height <= 4)  ? 2
        : (block_width * block_height <= 8)  ? 3
        : (block_width * block_height <= 16) ? 4
        : (block_width * block_height <= 32) ? 5
                                             : 6;
    return ((uint64_t)width * height >> block_shift) * block_bytes;
}

/* The guest range (address, bytes) a `SceGxmTexture` descriptor names, all mips of it; 0 when it names none. */
int gxm_texture_range(const void *texture_bytes, uint32_t *out_address, uint32_t *out_bytes) {
    if (texture_bytes == NULL) {
        return 0;
    }
    uint32_t words[4] = {0, 0, 0, 0};
    memcpy(words, texture_bytes, sizeof words);
    const uint32_t control0 = words[0];
    const uint32_t control1 = words[1];
    const uint32_t control2 = words[2];

    const uint32_t base = (((control1 >> 24) & 0x1Fu) << 24) | ((control0 >> 31) << 31);
    const uint32_t base_format = base & SCE_GXM_TEXTURE_BASE_FORMAT_MASK;
    const uint32_t type = (control1 >> 29) & 0x7u;
    const uint32_t base2 = (type == 1 || type == 2); /* SWIZZLED, CUBE */
    const uint32_t width = base2 ? (1u << ((control1 >> 16) & 0xFu)) : ((control1 & 0xFFFu) + 1u);
    const uint32_t height = base2 ? (1u << (control1 & 0xFu)) : (((control1 >> 12) & 0xFFFu) + 1u);
    const uint32_t address = ((control2 >> 2) & 0x3FFFFFFFu) << 2;
    if (address == 0 || width == 0 || height == 0) {
        return 0;
    }

    if (type == 3) { /* LINEAR_STRIDED: one level, the stride lives in the filter bits */
        const uint32_t mip_filter = (control0 >> 9) & 0x1u;
        const uint32_t min_filter = (control0 >> 10) & 0x3u;
        const uint32_t mip_count = (control0 >> 17) & 0xFu;
        const uint32_t lod_bias = (control0 >> 21) & 0x3Fu;
        const uint32_t stride = ((mip_filter | (min_filter << 1) | (mip_count << 3) | (lod_bias << 7)) + 1) * 4;
        *out_address = address;
        *out_bytes = stride * height;
        return 1;
    }

    uint32_t levels = ((control0 >> 17) & 0xFu) + 1;
    levels &= 0xFu;
    if (levels == 0) {
        levels = 1;
    }
    uint32_t total = 0;
    uint32_t level_width = width;
    uint32_t level_height = height;
    for (uint32_t level = 0; level < levels; level++) {
        total += capture_mip_bytes(base_format, level_width == 0 ? 1 : level_width,
                                   level_height == 0 ? 1 : level_height, type);
        level_width >>= 1;
        level_height >>= 1;
        if (total > 64u * 1024u * 1024u) {
            break;
        }
    }
    *out_address = address;
    *out_bytes = total;
    return total != 0;
}

/* Capture the pixels a `SceGxmTexture` names, all mips of it. */
void gxm_capture_texture(const void *texture_bytes) {
    uint32_t address = 0, bytes = 0;
    if (!capture_enabled || guest_mem == NULL || texture_bytes == NULL) {
        return;
    }
    if (gxm_texture_range(texture_bytes, &address, &bytes)) {
        gxm_capture_range(address, bytes, 0);
    }
}

/* ---- uniform blocks ---------------------------------------------------------------------------
 *
 * A uniform block is carried in the *record*, not as a page snapshot, and the reason is measured:
 * a capture keeps one snapshot per 4 KiB page with the first write winning, and the vertex block
 * ring is eight pages rewritten on every draw. A race frame therefore captured with 935 distinct
 * uniform blocks, of which **907 were all zero** - the contents the ring happened to hold when the
 * frame opened - and a replay of it transformed every vertex with zeros and drew nothing, on every
 * surface, with no error anywhere.
 *
 * Geometry and textures never had this problem: vertex and index streams already travel inline
 * (`TypedKind::DrawStreams`) and a texture is written once and then only read. The uniform block is
 * the one input a draw reads that the guest rewrites between draws.
 *
 * The aux is `{ u32 address; u32 size; u8 bytes[size] }`, the same shape as a draw stream, and the
 * executor writes it into guest memory before submitting the command, so a replay needs no page.
 */
#define CAPTURE_UNIFORM_BLOCK_MAX (64u * 1024u)

static int uniform_snapshot_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *env = getenv("W2048_UNIFORM_SNAPSHOT");
        on = !(env != NULL && env[0] == '0');
    }
    return on;
}

void gxm_capture_uniform_block(const void *payload, uint32_t address, uint32_t size) {
    if (payload == NULL) {
        return;
    }
    /* Live without a capture used to push the bare record and let the renderer read the block from guest
     * memory at execution. It now carries the bytes like a capture does (a snapshot taken at bind time);
     * W2048_UNIFORM_SNAPSHOT=0 restores the old record for an A/B. */
    if (!capture_enabled && gxm_live_armed() && !uniform_snapshot_enabled()) {
        gxm_capture_push_raw(9, 0, payload);
        return;
    }
    if (guest_mem == NULL || size == 0 || size > CAPTURE_UNIFORM_BLOCK_MAX ||
        (uint64_t)address + size > 0x100000000ULL) {
        gxm_capture_push_raw(9, 0, payload);
        return;
    }
    static uint8_t *aux = NULL;
    if (aux == NULL) {
        aux = (uint8_t *)malloc(CAPTURE_UNIFORM_BLOCK_MAX + 8);
        if (aux == NULL) {
            gxm_capture_push_raw(9, 0, payload);
            return;
        }
    }
    memcpy(aux + 0, &address, 4);
    memcpy(aux + 4, &size, 4);
    memcpy(aux + 8, guest_mem + address, size);
    gxm_capture_push_typed(9, 0, 9 /* TypedKind::UniformBlockBytes */, payload, aux, 8 + size);
}

static void look_at_payload(const void *data) {
    if (data == NULL) {
        return;
    }    const uint8_t *bytes = (const uint8_t *)data;
    for (int i = 0; i + 4 <= 32; i += 4) {
        uint32_t val = 0;
        memcpy(&val, bytes + i, 4);
        if (val >= 0x60000000u) {
            gxm_capture_page(val, 1);
        }
    }
}

void gxm_capture_push_raw(uint8_t opcode, uint8_t flags, const void *data) {
    gxm_capture_push_typed(opcode, flags, 0, data, NULL, 0);
}

/* `W2048_TRACE_UBO=1`: the two gated composition draws upload their vertex block with
 * `sceGxmSetUniformDataF` from one static game block, and in a 12M-block run that block reads as
 * `-1` sentinels where the emulator's holds the ortho matrix. Printing its checksum whenever it
 * changes tells "the engine never writes it" from "it writes it later, or somewhere else" without
 * a debugger attached. */
#define MATRIX_CACHE_COUNT 2
/* The engine keeps one command buffer per display parity, and the cache the composition draws
 * upload from is the command buffer's own `+0x30`: 0x816b9908 (even) and 0x816c3e80 (odd) are the
 * two buffers in APP_VER 01.04, so these are their matrix slots. (APP_VER 01.00 had 0x816aaec8 and
 * 0x816b5440, matrices at 0x816aaef8 and 0x816b5470; ANOM-075. The 01.04 pair was read as `r0` at
 * the ortho builder FUN_812f2140 under W2048_TRACE_MATRIX: the composition calls pass 960/544 and
 * leave `3b088888` (2/960) at +0x30, and the two buffers are 0xa578 apart in both images.)
 * Watching both is what tells "the fill writes the other parity" from "the fill never runs". */
static const uint32_t matrix_caches[MATRIX_CACHE_COUNT] = { 0x816b9938u, 0x816c3eb0u };
static void matrix_global_watch(unsigned frame) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("W2048_TRACE_UBO");
        enabled = (env != NULL && *env != '\0' && env[0] != '0') ? 1 : 0;
    }
    if (!enabled || guest_mem == NULL) {
        return;
    }
    /* The addresses above belong to one image: arm only if the ortho builder FUN_812f2140 (01.04)
     * is where it should be, else say so once and stay off (ANOM-075). */
    static int image_ok = -1;
    if (image_ok < 0) {
        static const uint8_t expect[] = { 0x00, 0xb5, 0x2d, 0xed, 0x02, 0x8a, 0x89, 0xb0 };
        image_ok = memcmp(guest_mem + 0x812f2140u, expect, sizeof expect) == 0 ? 1 : 0;
        if (!image_ok) {
            fprintf(stderr, "W2048_TRACE_UBO: matrix-global disabled, the code at 0x812f2140 is not "
                            "the ortho builder this trace was keyed to (APP_VER 01.04 expected; "
                            "see ANOM-075)\n");
        }
    }
    if (!image_ok) {
        return;
    }
    static uint32_t last_hash[MATRIX_CACHE_COUNT];
    static int have[MATRIX_CACHE_COUNT];
    for (int cache = 0; cache < MATRIX_CACHE_COUNT; cache++) {
        const uint32_t base = matrix_caches[cache];
        uint32_t hash = 2166136261u;
        for (unsigned i = 0; i < 64; i++) {
            hash = (hash ^ guest_mem[base + i]) * 16777619u;
        }
        if (have[cache] && hash == last_hash[cache]) {
            continue;
        }
        have[cache] = 1;
        last_hash[cache] = hash;
        uint32_t w0 = 0, w5 = 0, w9 = 0;
        memcpy(&w0, guest_mem + base + 0, 4);
        memcpy(&w5, guest_mem + base + 20, 4);
        memcpy(&w9, guest_mem + base + 36, 4);
        fprintf(stderr, "ubo-trace: matrix-global[%s] frame=%u addr=0x%08x hash=%08x w0=%08x w5=%08x w9=%08x\n",
                cache == 0 ? "even" : "odd", frame, base, hash, w0, w5, w9);
    }
}

/* 1 when records are being produced at all: a capture file, a live renderer, or both. The emitters
 * in gxm.c ask this rather than "is a capture being written", because the *stream* is the same
 * either way and only its consumer differs. */
bool gxm_emit_active(void) { return (capture_enabled && !capture_finished) || gxm_live_armed(); }

void gxm_capture_push_typed(uint8_t opcode, uint8_t flags, uint8_t kind, const void *data,
                            const void *aux, uint32_t aux_size) {
    /* The live renderer gets the record first, in exactly the form the file would have carried it:
     * same opcode, same kind, same payload, same aux. That is the whole point of the seam. */
    if (gxm_live_armed()) {
        gxm_live_submit(opcode, flags, kind, data, aux, aux_size);
        if (opcode == 17 /* NewFrame */) {
            gxm_live_frame();
        }
    }

    const bool is_frame_boundary = (opcode == 17 /* NewFrame */);
    if (is_frame_boundary) {
        frames_seen++;
        static int trace_frame_time = -1;
        if (trace_frame_time < 0) {
            const char *env = getenv("W2048_TRACE_FRAME_TIME");
            trace_frame_time = (env != NULL && *env != '\0') ? 1 : 0;
        }
        if (trace_frame_time) {
            /* wall_us (host CLOCK_MONOTONIC) is appended after the fields dt.py parses: the guest clock is
             * quantised to the vblank, the wall clock is what a paced A/B needs (task-100). */
            struct timespec wall_ts;
            clock_gettime(CLOCK_MONOTONIC, &wall_ts);
            fprintf(stderr, "frame-time: frame %u guest_us %" PRIu64 " vblank %u wall_us %" PRIu64 "\n",
                    (unsigned)(first_frame + frames_seen - 1),
                    (uint64_t)guest_time_us(),
                    (unsigned)guest_vblank_count(),
                    (uint64_t)wall_ts.tv_sec * 1000000u + (uint64_t)wall_ts.tv_nsec / 1000u);
        }
        matrix_global_watch((unsigned)(first_frame + frames_seen - 1));
    }

    if (!capture_enabled || capture_finished) {
        return;
    }

    /* The race trigger's second stage: count the draws this frame, and at its boundary decide. The
     * count comes from the same record stream the capture writes, so it needs no other instrument. */
    if (opcode == 4 /* Draw */) {
        frame_draws++;
    }
    if (is_frame_boundary) {
        if (race_pending && !trigger_armed) {
            if (race_probe_lines < 20) {
                race_probe_lines++;
                fprintf(stderr, "gxm-capture: frame %u drew %u time(s) after the profile request\n",
                        (unsigned)frames_seen, (unsigned)frame_draws);
                fflush(stderr);
            }
            if (frame_draws >= race_min_draws) {
                trigger_armed = true;
                first_frame = frames_seen + 1 + trigger_after;
                fprintf(stderr, "gxm-capture: race armed at frame %u (%u draws); recording %u "
                                "frame(s) from frame %u\n", (unsigned)(frames_seen + 1),
                        (unsigned)frame_draws, (unsigned)frames_to_record, (unsigned)first_frame);
                fflush(stderr);
            }
        }
        /* Every frame, not only while pending: a counter that only resets inside the trigger
         * accumulated 162,772 "draws" from the whole run before it and armed on the first frame after
         * the request instead of the first frame with a world in it. */
        frame_draws = 0;
    }

    const bool setup = (frames_seen == 0);
    const bool creation = (opcode == 0 /* CreateContext */ ||
                           opcode == 1 /* CreateRenderTarget */ ||
                           opcode == 2 /* MemoryMap */ ||
                           opcode == 3 /* MemoryUnmap */ ||
                           opcode == 16 /* SetScreenFilter */);

    const uint32_t command_frame = is_frame_boundary ? frames_seen : (frames_seen + 1);
    if (frames_recorded >= frames_to_record ||
        (!setup && !creation && command_frame < first_frame)) {
        return;
    }

    if (captured_cmd_count >= MAX_COMMANDS) {
        fprintf(stderr, "gxm-capture: command limit reached (%u commands)\n", MAX_COMMANDS);
        return;
    }

    look_at_payload(data);

    /* Follow payload pointers matching batch.cpp */
    if (opcode == 9 /* SetState */ && data != NULL) {
        uint16_t state = 0;
        memcpy(&state, data, 2);
        if (state == 11 /* VertexStream */) {
            uint32_t stream_addr = 0;
            uint64_t stream_len = 0;
            memcpy(&stream_addr, (const uint8_t *)data + 2, 4);
            memcpy(&stream_len, (const uint8_t *)data + 14, 8);
            if (stream_addr >= 0x60000000u && stream_len > 0 && stream_len <= 64u * 1024u * 1024u) {
                gxm_capture_range(stream_addr, (uint32_t)stream_len, 1);
            }
        } else if (state == 9 /* Texture */) {
            uint32_t w0 = 0, w1 = 0, w2 = 0;
            memcpy(&w0, (const uint8_t *)data + 6 + 0, 4);
            memcpy(&w1, (const uint8_t *)data + 6 + 4, 4);
            memcpy(&w2, (const uint8_t *)data + 6 + 8, 4);
            uint32_t tex_addr = (w2 >> 2) << 2;
            uint32_t type = (w1 >> 29) << 29;
            uint32_t height = 0;
            if (type != 0x00000000u /* SWIZZLED */ && type != 0x40000000u /* CUBE */) {
                height = (w1 & 0xFFF) + 1;
            } else {
                height = 1u << (w1 & 0xF);
            }
            uint32_t stride = 0;
            if (type == 0xC0000000u /* LINEAR_STRIDED */) {
                uint32_t mip_filter = (w0 >> 9) & 1;
                uint32_t min_filter = (w0 >> 10) & 3;
                uint32_t mip_count = (w0 >> 17) & 0xF;
                uint32_t lod_bias = (w0 >> 21) & 0x3F;
                stride = ((mip_filter | (min_filter << 1) | (mip_count << 3) | (lod_bias << 7)) + 1) * 4;
            } else {
                uint32_t width = (type != 0x00000000u && type != 0x40000000u) ? (((w1 >> 12) & 0xFFF) + 1) : (1u << ((w1 >> 16) & 0xF));
                stride = width * 4;
            }
            uint32_t tex_size = stride * height;
            if (tex_size == 0 || tex_size > 64u * 1024u * 1024u) tex_size = 4096;
            if (tex_addr >= 0x60000000u) {
                gxm_capture_range(tex_addr, tex_size, 1);
            }
        } else if (state == 14 /* UniformBuffer */) {
            uint32_t ubuf_addr = 0;
            uint32_t ubuf_size = 0;
            memcpy(&ubuf_addr, (const uint8_t *)data + 2, 4);
            memcpy(&ubuf_size, (const uint8_t *)data + 11, 4);
            if (ubuf_addr >= 0x60000000u && ubuf_size > 0) {
                gxm_capture_range(ubuf_addr, ubuf_size, 1);
            }
        }
    } else if (opcode == 4 /* Draw */ && data != NULL) {
        uint32_t indices = 0;
        uint32_t count = 0;
        memcpy(&indices, (const uint8_t *)data + 8, 4);
        memcpy(&count, (const uint8_t *)data + 12, 4);
        if (indices >= 0x60000000u && count > 0) {
            gxm_capture_range(indices, count * 4, 1);
        }
    }

    uint32_t aux_offset = 0;
    if (aux != NULL && aux_size > 0) {
        if (aux_arena_used + aux_size <= AUX_ARENA_SIZE) {
            aux_offset = aux_arena_used;
            memcpy(aux_arena + aux_offset, aux, aux_size);
            aux_arena_used += aux_size;
        } else {
            fprintf(stderr, "gxm-capture: aux arena overflow (%u bytes)\n", aux_arena_used + aux_size);
            aux_size = 0;
        }
    }

    CapturedCmd *cmd = &captured_cmds[captured_cmd_count++];
    cmd->opcode = opcode;
    cmd->flags = flags;
    cmd->kind = kind;
    cmd->reserved = 0;
    memset(cmd->data, 0, 32);
    if (data != NULL) {
        memcpy(cmd->data, data, 32);
    }
    cmd->aux_size = aux_size;
    cmd->aux_offset = aux_offset;

    if (is_frame_boundary) {
        frames_recorded++;
        if (frames_recorded >= frames_to_record) {
            gxm_capture_finish();
        }
    }
}

void gxm_capture_finish(void) {
    if (!capture_enabled || capture_finished) {
        return;
    }
    capture_finished = true;

    FILE *out = fopen(capture_path, "wb");
    if (out == NULL) {
        fprintf(stderr, "gxm-capture: cannot open %s for writing\n", capture_path);
        return;
    }

    const char magic[4] = { 'W', '2', '0', '4' };
    const uint32_t version = 3;
    const uint32_t block_count = captured_page_count;
    const uint32_t command_count = captured_cmd_count;

    fwrite(magic, 1, 4, out);
    fwrite(&version, sizeof(uint32_t), 1, out);
    fwrite(&first_frame, sizeof(uint32_t), 1, out);
    fwrite(&block_count, sizeof(uint32_t), 1, out);
    fwrite(&command_count, sizeof(uint32_t), 1, out);

    const uint32_t page_size = 4096;
    for (uint32_t i = 0; i < captured_page_count; i++) {
        const CapturedPage *const captured = &captured_pages[i];
        fwrite(&captured->address, sizeof(uint32_t), 1, out);
        fwrite(&page_size, sizeof(uint32_t), 1, out);
        fwrite(captured->bytes, 1, page_size, out);
    }

    uint32_t typed_count = 0;
    for (uint32_t i = 0; i < captured_cmd_count; i++) {
        const CapturedCmd *cmd = &captured_cmds[i];
        if (cmd->kind != 0) {
            typed_count++;
        }
        fwrite(&cmd->opcode, 1, 1, out);
        fwrite(&cmd->flags, 1, 1, out);
        fwrite(&cmd->kind, 1, 1, out);
        fwrite(&cmd->reserved, 1, 1, out);
        fwrite(cmd->data, 1, 32, out);
        fwrite(&cmd->aux_size, sizeof(uint32_t), 1, out);
        if (cmd->aux_size > 0) {
            fwrite(aux_arena + cmd->aux_offset, 1, cmd->aux_size, out);
        }
    }

    fclose(out);
    fprintf(stderr, "gxm-capture: wrote %s (%u pages, %u commands, %u typed, frames %u-%u)\n",
            capture_path, block_count, command_count, typed_count,
            first_frame, first_frame + (frames_recorded > 0 ? (frames_recorded - 1) : 0));
}
