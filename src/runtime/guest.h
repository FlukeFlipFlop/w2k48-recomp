// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Runtime for the recompiled guest: the machine state and the semantics of every IR
 * opcode the emitter emits.
 *
 * The emitter (src/recompiler/emit_c.py) turns each dynarmic IR instruction into C, so
 * this header is the other half of that contract: every `ir_*` helper here is named after
 * the IR opcode it implements, and the generated code calls it. Design points:
 *
 *   - Registers live in a context struct (`GuestCtx`), as PLAN.md D02 requires: each
 *     lifted block is a C function taking `GuestCtx*`, and r0-r15 are plain fields.
 *   - Memory is one flat 4 GB region (`GuestCtx::mem`), because the guest is a 32-bit
 *     machine and its addresses are its own: PLAN.md D06. A guest address indexes that
 *     region; it is never used as a host pointer.
 *   - The ARM condition flags live in `cpsr` in their architectural positions, the PC in
 *     `r[15]`, and the Thumb bit in `t` because dynarmic's block identity includes it.
 *
 * Floating point and NEON are currently straightforward C (per-lane float arithmetic).
 * They are the parts that need the differential testing of PLAN.md D05/D09 before they
 * can be trusted: see docs/notes/recompiler-runtime.md.
 */
#ifndef GUEST_H
#define GUEST_H

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef unsigned __int128 u128;

/* W2048_SSE: the SSE2 vector paths. W2048_NO_SIMD forces the portable fallbacks on an x86 host (test only:
 * it is how the fallback is checked without an AArch64 machine). */
#if defined(__SSE2__) && !defined(W2048_NO_SIMD)
#define W2048_SSE 1
#endif

#define GUEST_MEMORY_SIZE (1ull << 32)

/* The region is mapped with this much slack past the top. Guest addresses are 32 bits and
 * index the region directly (D06), so an access at 0xFFFFFFFC - which is what a pointer
 * that came back from an unimplemented import looks like - is four bytes past the last
 * addressable byte. The slack makes every such access land in real memory instead of
 * faulting the *host*: what the guest should see there is a guest-side fault, which this
 * runtime does not model yet, and a crash in the driver tells us nothing about the game. */
#define GUEST_MEMORY_GUARD 0x1000ull

/* CPSR bit positions (architectural). */
#define CPSR_N (1u << 31)
#define CPSR_Z (1u << 30)
#define CPSR_C (1u << 29)
#define CPSR_V (1u << 28)
#define CPSR_Q (1u << 27)
#define CPSR_GE_SHIFT 16
#define CPSR_IT_SHIFT 10
#define CPSR_T (1u << 5)
#define CPSR_NZCV (CPSR_N | CPSR_Z | CPSR_C | CPSR_V)

typedef struct GuestCtx {
    u8* mem;                     /* the flat guest memory region */
    u32 r[16];                   /* r0-r15; r15 is the guest PC */
    u32 cpsr;
    u32 fpscr;
    u128 ext[32];                /* q0-q15 in slots 0-15; S/D/Q views share them */
    u8 t;                        /* Thumb state (dynarmic keeps it beside the PC) */
    u8 check_bit;                /* IR check bit: written by SetCheckBit, read by CheckBit */
    u8 halt;                     /* a halt was requested: checked by CheckHalt terminals */
    u32 exclusive_tag;           /* address of the live exclusive access, +1, or 0 */
    u32 dso_handle;              /* what __cxa_set_dso_handle_main was handed */
    u32 tls;                     /* TPIDRURO: this thread's TLS block (thread.c allocates it) */

    /* Fault reporting. A lifted block always stays inside `mem`, but it can address
     * memory the guest never mapped; the loader fills these. */
    int faulted;
    char fault[256];
    u64 blocks_run;              /* guest blocks this thread has run */
    /* An import stub execution is a block of the dispatcher's budget but not of a thread's
     * block count, so a function-level C function that answers an import cannot fold the two
     * into one counter. Both are incremented by the generated code (blocks_run in every basic
     * block, import_blocks in hle_call_import) and both are read to decide when to yield. */
    u64 import_blocks;
    /* The value `blocks_run + import_blocks` a guest_fn_* call must return at, so a chain of
     * C calls can never step over the dispatcher's block budget or a thread's slice. 0 means
     * no limit: only the runtime sets one, and a standalone caller (a test) leaves it at 0. */
    u64 block_limit;
    /* An import left this thread not running (it blocked or yielded): the emitted call chain
     * must return to the dispatcher instead of continuing at the link register. */
    u8 yielded;
    /* How deep the chain is in *indirect* calls (`hle_call_indirect`). An indirect call cannot be
     * refused statically - the target is in a register - so an indirect cycle is bounded here
     * instead: past IR_FN_DEPTH_MAX the emitted code hands the target back to the dispatcher. */
    u8 fn_depth;
    u64 instructions_run;
    const char* last_block;
    /* The import being answered, set by the dispatcher: the HLE layer uses it to name the
     * function in diagnostics, and the lifted code never looks at it. */
    const char* hle_name;
    /* The exclusive monitor's record beyond the tag (D71 step 3b). At the end of the struct so
     * no existing field moves (GUARDRAILS 40). */
    u32 exclusive_size;          /* the live LDREX's width in bytes (1, 4, 8): the CAS the STREX does */
    u64 exclusive_val;           /* the value the LDREX read: what the STREX compares against */
} GuestCtx;

/* A guest function emitted as one C function (src/recompiler/emit_fn_c.py): `entry_loc` is the
 * block of the function to start at, and the return value is a location for the dispatcher to
 * carry on from, 0 meaning "from the PC" - the same contract a lifted block has. The runtime
 * only calls these when W2048_FN_DISPATCH=1 (see src/runtime/main.c). */
typedef u64 (*GuestFn)(GuestCtx* c, u64 entry_loc);

/* Has a chain of emitted calls used up what the dispatcher allowed it? `block_limit` is
 * `blocks_run + import_blocks` where the chain must stop, so the stop lands on the same block
 * the block-by-block dispatcher would stop on; 0 means no limit. Every intra-function branch
 * in the emitted code asks this before it jumps (src/recompiler/emit_fn_c.py). */
static inline int ir_chain_full(const GuestCtx* c) {
    return c->block_limit != 0 && c->blocks_run + c->import_blocks >= c->block_limit;
}

/* Answer an import stub from inside a generated function: the same accounting the dispatcher's
 * own import path does (src/runtime/main.c, hle_call_import). */
void hle_call_import(GuestCtx* c, u32 address);

/* Run the guest function whose address is in the PC, from inside a chain - an indirect call
 * (`blx rN`), whose target no static analysis can name. Returns the dispatcher's usual contract:
 * a location to carry on from, or 0 for "from the PC". */
u64 hle_call_indirect(GuestCtx* c);

/* The deepest a chain may nest indirect calls. Past this the emitted code returns to the
 * dispatcher instead, which is what keeps an indirect cycle from growing the host stack. */
#define IR_FN_DEPTH_MAX 32u

static inline void ir_trap(GuestCtx* c, const char* what) {
    if (!c->faulted) {
        c->faulted = 1;
        snprintf(c->fault, sizeof c->fault, "%s (in %s)", what, c->last_block ? c->last_block : "?");
    }
}

/* ------------------------------------------------------------------- memory */
/* PLAN.md D06: guest addresses index the flat region directly. Unaligned accesses are
 * legal on this host and the guest is little-endian, so no swapping is needed.
 * Using __attribute__((aligned(1), may_alias)) allows direct dereference without
 * undefined behaviour on unaligned guest addresses or strict aliasing violations. */
typedef u16 __attribute__((aligned(1), may_alias)) u16_unaligned;
typedef u32 __attribute__((aligned(1), may_alias)) u32_unaligned;
typedef u64 __attribute__((aligned(1), may_alias)) u64_unaligned;

static inline u8 ir_read8_impl(GuestCtx* c, u32 addr) { return *(const u8*)(c->mem + addr); }
static inline u16 ir_read16_impl(GuestCtx* c, u32 addr) {
    return *(const u16_unaligned*)(c->mem + addr);
}

#ifndef W2048_ENABLE_WATCH_READ
#define W2048_ENABLE_WATCH_READ 0
#endif

#if W2048_ENABLE_WATCH_READ
/* `W2048_WATCH_READ=<addr>`: report every guest read of one address. `--watch` reports *writes*
 * (sampled after each block); a question like "does the layout actually read this field" needs the
 * read side, and the guest's reads are these helpers. Enabled at compile time via `make WATCH_READ=1`. */
extern u32 w2048_watch_read;
extern u32 w2048_watch_read_size;
void w2048_watch_read_hit(GuestCtx* c, u32 addr, u32 size, const char* what);

static inline void ir_watch_read(GuestCtx* c, u32 addr, u32 size, const char* what) {
    if (size == 0) {
        return;                     /* a zero-length copy touches nothing (and would match any range) */
    }
    if (w2048_watch_read != 0 && addr <= w2048_watch_read + w2048_watch_read_size - 1u &&
        w2048_watch_read <= addr + size - 1u) {
        w2048_watch_read_hit(c, addr, size, what);
    }
}
#else
static inline void ir_watch_read(GuestCtx* c, u32 addr, u32 size, const char* what) {
    (void)c; (void)addr; (void)size; (void)what;
}
#endif

static inline u32 ir_read32_impl(GuestCtx* c, u32 addr) {
#if W2048_ENABLE_WATCH_READ
    ir_watch_read(c, addr, 4, "read32");
#endif
    return *(const u32_unaligned*)(c->mem + addr);
}
static inline u64 ir_read64_impl(GuestCtx* c, u32 addr) {
    return *(const u64_unaligned*)(c->mem + addr);
}
static inline void ir_write8_impl(GuestCtx* c, u32 addr, u8 value) {
    *(u8*)(c->mem + addr) = value;
}
static inline void ir_write16_impl(GuestCtx* c, u32 addr, u16 value) {
    *(u16_unaligned*)(c->mem + addr) = value;
}
static inline void ir_write32_impl(GuestCtx* c, u32 addr, u32 value) {
    *(u32_unaligned*)(c->mem + addr) = value;
}
static inline void ir_write64_impl(GuestCtx* c, u32 addr, u64 value) {
    *(u64_unaligned*)(c->mem + addr) = value;
}

/* m-taking variants for FN_RESTRICT=1 (task 11 probe; src/recompiler/emit_fn_c.py --restrict-ctx).
 * Same semantics as the *_impl helpers above, but the guest-memory base is the caller's local
 * `u8* const m = c->mem` (c->mem is written only when a thread is created, thread.c), so gcc does
 * not reload it after every store. `c` is still passed for the W2048_ENABLE_WATCH_READ hook.
 *
 * Validity of `GuestCtx* restrict c` in the emitted functions (checked by a
 * probe build): every call that can write *c (imports, hle_call_indirect,
 * direct guest_fn calls) receives c itself, so those accesses are based on c. A waker that writes
 * another thread's ctx via threads[] touches a different object, never the running one, because
 * a thread only runs while it is current. */
static inline u8 ir_read8_m(u8* m, GuestCtx* c, u32 addr) { (void)c; return *(const u8*)(m + addr); }
static inline u16 ir_read16_m(u8* m, GuestCtx* c, u32 addr) {
    (void)c;
    return *(const u16_unaligned*)(m + addr);
}
static inline u32 ir_read32_m(u8* m, GuestCtx* c, u32 addr) {
#if W2048_ENABLE_WATCH_READ
    ir_watch_read(c, addr, 4, "read32");
#endif
    (void)c;
    return *(const u32_unaligned*)(m + addr);
}
static inline u64 ir_read64_m(u8* m, GuestCtx* c, u32 addr) {
    (void)c;
    return *(const u64_unaligned*)(m + addr);
}
static inline void ir_write8_m(u8* m, GuestCtx* c, u32 addr, u8 value) {
    (void)c;
    *(u8*)(m + addr) = value;
}
static inline void ir_write16_m(u8* m, GuestCtx* c, u32 addr, u16 value) {
    (void)c;
    *(u16_unaligned*)(m + addr) = value;
}
static inline void ir_write32_m(u8* m, GuestCtx* c, u32 addr, u32 value) {
    (void)c;
    *(u32_unaligned*)(m + addr) = value;
}
static inline void ir_write64_m(u8* m, GuestCtx* c, u32 addr, u64 value) {
    (void)c;
    *(u64_unaligned*)(m + addr) = value;
}

/* -------------------------------------------------------------------- flags */
/* NZCV values travel as a word with the flag bits in their CPSR positions, which is what
 * makes SetCpsrNZCV / SetCpsrNZC / SetCpsrNZCVRaw one-liners. */
static inline u32 nz_of32(u32 value) {
    return (value & 0x80000000u ? CPSR_N : 0u) | (value == 0 ? CPSR_Z : 0u);
}
static inline u32 nz_of64(u64 value) {
    return (value & 0x8000000000000000ull ? CPSR_N : 0u) | (value == 0 ? CPSR_Z : 0u);
}
static inline u32 nz_from(u32 packed) { return packed & (CPSR_N | CPSR_Z); }

static inline u32 nzcv_add32(u32 a, u32 b, u32 carry) {
    const u64 wide = (u64)a + (u64)b + carry;
    const u32 result = (u32)wide;
    const u32 overflow = ((a ^ result) & (b ^ result)) >> 31;
    return nz_of32(result) | (wide >> 32 ? CPSR_C : 0u) | (overflow ? CPSR_V : 0u);
}
/* dynarmic's third argument for Add/Sub is the *carry flag*, not an amount:
 * Add32(a, b, c) is a + b + c, and Sub32(a, b, c) is a - b - (1 - c) - which is what makes
 * Sub32(a, b, 1) the plain subtraction that `cmp` and `sub` compile to. Reading it as
 * "subtract c" is an off-by-one on every comparison. */
static inline u32 ir_sub32(u32 a, u32 b, u32 carry) { return a - b - (1u - carry); }
static inline u64 ir_add64(u64 a, u64 b, u64 carry) { return a + b + carry; }
static inline u64 ir_sub64(u64 a, u64 b, u64 carry) { return a - b - (1ull - carry); }

static inline u32 nzcv_sub32(u32 a, u32 b, u32 carry) {
    const u64 wide = (u64)a - (u64)b - (1u - carry);
    const u32 result = (u32)wide;
    const u32 overflow = ((a ^ b) & (a ^ result)) >> 31;
    return nz_of32(result) | (wide & 0x100000000ull ? 0u : CPSR_C) | (overflow ? CPSR_V : 0u);
}
static inline u32 nzcv_add64(u64 a, u64 b, u64 carry) {
    const u128 wide = (u128)a + (u128)b + carry;
    const u64 result = (u64)wide;
    const u64 overflow = ((a ^ result) & (b ^ result)) >> 63;
    return nz_of64(result) | ((wide >> 64) ? CPSR_C : 0u) | (overflow ? CPSR_V : 0u);
}
static inline u32 nzcv_sub64(u64 a, u64 b, u64 carry) {
    const u128 wide = (u128)a - (u128)b - (1ull - carry);
    const u64 result = (u64)wide;
    const u64 overflow = ((a ^ b) & (a ^ result)) >> 63;
    return nz_of64(result) | ((u64)(wide >> 64) == 0 ? CPSR_C : 0u) | (overflow ? CPSR_V : 0u);
}

/* ----------------------------------------------------------- ARM shift rules */
/* Carry-out of the shifter, per the ARM ARM: a shift of 0 leaves C alone and the shift
 * amount goes up to 32. dynarmic's immediate paths implement the same rules. */
static inline u32 ir_lsl32(u32 value, u32 shift, u32 carry) {
    (void)carry;
    return shift <= 31 ? (u32)(value << shift) : 0;
}
static inline u32 ir_lsl32_carry(u32 value, u32 shift, u32 carry) {
    if (shift == 0) return carry;
    if (shift < 32) return (value >> (32 - shift)) & 1u;
    if (shift == 32) return value & 1u;
    return 0;
}
static inline u32 ir_lsr32(u32 value, u32 shift, u32 carry) {
    (void)carry;
    return shift <= 31 ? value >> shift : 0;
}
static inline u32 ir_lsr32_carry(u32 value, u32 shift, u32 carry) {
    if (shift == 0) return carry;
    if (shift < 32) return (value >> (shift - 1)) & 1u;
    if (shift == 32) return (value >> 31) & 1u;
    /* Past 32 every bit that could have left is already gone, so the carry is 0. Reading
     * bit 31 here (dynarmic's `shift == 32` case) was wrong for a shift of 33 or more. */
    return 0;
}
static inline u32 ir_asr32(u32 value, u32 shift, u32 carry) {
    (void)carry;
    const s32 signed_value = (s32)value;
    if (shift >= 32) return (u32)(signed_value >> 31);
    return (u32)(signed_value >> shift);
}
static inline u32 ir_asr32_carry(u32 value, u32 shift, u32 carry) {
    if (shift == 0) return carry;
    if (shift < 32) return (value >> (shift - 1)) & 1u;
    return (value >> 31) & 1u;
}
/* Rotate right. A shift of 0 means *no rotation*, and this is load-bearing: dynarmic builds
 * UXTB/UXTH (and the immediate shifts that only mask) out of a RotateRight32 with an amount of
 * zero, so treating 0 as "rotate by one" silently halved every extracted byte. RRX is a
 * separate dynarmic opcode (RotateRightExtended) and has its own helper below; the carry out of
 * a plain rotate is bit 31 of the *result*, not bit 0 of the input. */
static inline u32 ir_ror32(u32 value, u32 shift, u32 carry) {
    (void)carry;
    shift &= 31u;
    if (shift == 0) return value;
    return (value >> shift) | (value << (32 - shift));
}
static inline u32 ir_ror32_carry(u32 value, u32 shift, u32 carry) {
    (void)carry;
    shift &= 31u;
    if (shift == 0) return value >> 31;
    return (value >> (shift - 1)) & 1u;
}
/* RRX: the carry enters at bit 31 and bit 0 leaves as the new carry. */
static inline u32 ir_rrx32(u32 value, u32 carry) { return (value >> 1) | (carry << 31); }
static inline u32 ir_rrx32_carry(u32 value) { return value & 1u; }
/* Carry of `value >> 32`, which is how 64-bit shifts are built from 32-bit words. */
static inline u32 ir_msw_carry(u64 value) { return (u32)((value >> 31) & 1u); }

/* CLZ. A count of leading zeros for an input of zero is 32, not 31: `__builtin_clz(0)` is
 * undefined, and answering 31 for it (as `__builtin_clz(x | 1)` did) is simply wrong. */
static inline u32 ir_clz32(u32 value) {
    return value == 0 ? 32u : (u32)__builtin_clz(value);
}

/* REV16, and the half of REVSH that is not a sign extension (`ByteReverseHalf`): swap the two
 * bytes of a halfword. dynarmic rotates a 16-bit register by 8 (`rol r16, 8` on x64). */
static inline u16 ir_rev16(u32 value) {
    return (u16)(((value >> 8) & 0xFFu) | ((value & 0xFFu) << 8));
}

/* The GE flags travel expanded - each flag replicated across a byte - which is dynarmic's
 * representation in A32JitState::cpsr_ge: GE[3:0] sit at CPSR bits 19..16 and at bits
 * 31/23/15/7 of the expanded word. */
static inline u32 ir_get_ge_flags(const GuestCtx* c) {
    u32 expanded = 0;
    for (u32 i = 0; i < 4; i++) {
        if (c->cpsr & (1u << (16 + i))) expanded |= 0xFFu << (8 * i);
    }
    return expanded;
}
static inline void ir_set_ge_flags(GuestCtx* c, u32 expanded) {
    c->cpsr &= ~(0xFu << 16);
    for (u32 i = 0; i < 4; i++) {
        if (expanded & (0x80u << (8 * i))) c->cpsr |= 1u << (16 + i);
    }
}
/* Same, on a promoted cpsr local (FN_PROMOTE, emit_fn_c.py --promote-list): the emitted function
 * holds the whole cpsr word in `p_cpsr` and passes it by value / address. */
static inline u32 ir_get_ge_flags_p(u32 cpsr) {
    u32 expanded = 0;
    for (u32 i = 0; i < 4; i++) {
        if (cpsr & (1u << (16 + i))) expanded |= 0xFFu << (8 * i);
    }
    return expanded;
}
static inline void ir_set_ge_flags_p(u32* cpsr, u32 expanded) {
    *cpsr &= ~(0xFu << 16);
    for (u32 i = 0; i < 4; i++) {
        if (expanded & (0x80u << (8 * i))) *cpsr |= 1u << (16 + i);
    }
}

static inline u64 ir_lsl64(u64 value, u32 shift) { return shift <= 63 ? value << shift : 0; }
static inline u64 ir_lsr64(u64 value, u32 shift) { return shift <= 63 ? value >> shift : 0; }
static inline u64 ir_asr64(u64 value, u32 shift) {
    const s64 signed_value = (s64)value;
    if (shift >= 63) return (u64)(signed_value >> 63);
    return (u64)(signed_value >> shift);
}

/* ------------------------------------------------------------------ vectors */

/* Dynarmic's extreg numbers are architectural: S0-S31 are 0..31, D0-D31 are 32..63 and
 * Q0-Q15 are 64..79. The three classes overlap: qN is s(4N)..s(4N+3) and d(2N)/d(2N+1).
 * One 128-bit slot holds qN; its four 32-bit and two 64-bit views are read and written in
 * place. Treating the classes as independent (the old `index & 31`) let a qN write clobber
 * the wrong s registers; FUN_812e8528's `vmov.f32 q2,#1` did exactly that to s0/s1. */
static inline u32 ir_ext_slot(u32 index) {
    if (index < 32) return index >> 2;          /* sN: four per slot */
    if (index < 64) return (index - 32) >> 1;   /* dN: two per slot */
    return (index - 64) & 15;                   /* qN: one per slot */
}

static inline u32 ir_ext_shift(u32 index) {
    if (index < 32) return (index & 3) * 32;
    if (index < 64) return ((index - 32) & 1) * 64;
    return 0;
}

static inline u128 ir_ext_width(u32 index) {
    if (index < 32) return 0xffffffffu;
    if (index < 64) return 0xffffffffffffffffull;
    return ~(u128)0;
}

static inline u128 ir_get_vector(const GuestCtx* c, u32 index) {
    const u32 slot = ir_ext_slot(index);
    const u32 shift = ir_ext_shift(index);
    return (c->ext[slot] >> shift) & ir_ext_width(index);
}

static inline void ir_set_vector(GuestCtx* c, u32 index, u128 value) {
    const u32 slot = ir_ext_slot(index);
    const u32 shift = ir_ext_shift(index);
    const u128 width = ir_ext_width(index);
    const u128 mask = width << shift;
    c->ext[slot] = (c->ext[slot] & ~mask) | ((value & width) << shift);
}
static inline u32 ir_vector_element32(u128 value, u32 lane) {
    return (u32)(value >> (32 * (lane & 3)));
}
static inline u32 ir_vector_element64(u128 value, u32 lane) {
    return (u32)(value >> (64 * (lane & 1)));
}
static inline u128 ir_vector_broadcast8(u32 value) {
    u128 result = 0;
    for (u32 lane = 0; lane < 16; lane++) result |= (u128)(u8)value << (8 * lane);
    return result;
}
static inline u128 ir_vector_broadcast16(u32 value) {
    u128 result = 0;
    for (u32 lane = 0; lane < 8; lane++) result |= (u128)(u16)value << (16 * lane);
    return result;
}
static inline u128 ir_vector_broadcast32(u32 value) {
    return ((u128)value << 96) | ((u128)value << 64) | ((u128)value << 32) | value;
}
static inline u128 ir_vector_broadcast64(u64 value) { return ((u128)value << 64) | value; }
static inline u32 ir_vector_get_element8(u128 value, u32 lane) {
    return (u32)(u8)(value >> (8 * (lane & 15)));
}
static inline u32 ir_vector_get_element16(u128 value, u32 lane) {
    return (u32)(u16)(value >> (16 * (lane & 7)));
}
static inline u128 ir_vector_set_element32(u128 value, u32 lane, u32 element) {
    const u32 shift = 32 * (lane & 3);
    return (value & ~(((u128)0xFFFFFFFFu) << shift)) | ((u128)element << shift);
}
/* VEXT and VPEXT: the *position* is in bits, not bytes. The A32 frontend computes
 * `position = 8 * imm4` before it emits VectorExtract (dynarmic's asimd_VEXT), and its own
 * emitter divides by 8 again to get the byte alignment for `palignr` - so `position` is a
 * bit count in [0, 120]. Treating it as a byte count shifted every extract eight times too
 * far, which is 1,666 instructions in this game. */
static inline u128 ir_vector_extract(u128 first, u128 second, u32 position) {
    if (position == 0) return first;
    return (first >> position) | (second << (128 - position));
}
/* The Q == 0 form: the two low halves are concatenated and shifted, and only the low 64
 * bits survive (`punpcklqdq` + `psrldq` + `movq` in dynarmic's emitter). This used to be a
 * copy of the full-width helper. */
static inline u128 ir_vector_extract_lower(u128 first, u128 second, u32 position) {
    const u128 concatenated = ((u128)(u64)second << 64) | (u64)first;
    return (u128)(u64)(concatenated >> position);
}
static inline u128 ir_vector_transpose32(u128 first, u128 second, u32 odd) {
    u128 result = 0;
    for (u32 lane = 0; lane < 2; lane++) {
        result |= (u128)ir_vector_element32(first, 2 * lane + odd) << (64 * lane);
        result |= (u128)ir_vector_element32(second, 2 * lane + odd) << (64 * lane + 32);
    }
    return result;
}
/* VREV64.32 (`VectorReverseElementsInLongGroups32`): swap the two 32-bit elements inside each
 * 64-bit lane, so `(a, b, c, d)` becomes `(b, a, d, c)`. dynarmic's x64 emitter is
 * `pshuflw` + `pshufhw` with 0b01001110 and its arm64 one is `REV64` with a 32-bit arrangement.
 * The game only ever uses the D form (the value comes from a 64-bit `GetVector`), and the swap
 * leaves the untouched half as it came in, so the same helper serves both. */
static inline u128 ir_vector_reverse_elements_long32(u128 value) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane += 2) {
        result |= (u128)ir_vector_element32(value, lane + 1) << (32 * lane);
        result |= (u128)ir_vector_element32(value, lane) << (32 * (lane + 1));
    }
    return result;
}
/* VMOVN.I64 (`VectorNarrow64`): each 64-bit lane's low 32 bits, packed into the low half, upper
 * half zero. dynarmic uses `XTN` on arm64 and `vpmovqd`/`pshufd`+`movq` on x64 - the
 * `vpmovqd` form is the tell that two 64-bit lanes narrow into one 64-bit result. */
static inline u128 ir_vector_narrow64(u128 value) {
    const u64 low = (u64)value & 0xFFFFFFFFull;
    const u64 high = (u64)(value >> 64) & 0xFFFFFFFFull;
    return ((u128)high << 32) | (u128)low;
}
static inline u128 ir_vector_add32(u128 a, u128 b) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        result |= (u128)(u32)(ir_vector_element32(a, lane) + ir_vector_element32(b, lane))
                  << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_sub32(u128 a, u128 b) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        result |= (u128)(u32)(ir_vector_element32(a, lane) - ir_vector_element32(b, lane))
                  << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_multiply32(u128 a, u128 b) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        result |= (u128)(u32)(ir_vector_element32(a, lane) * ir_vector_element32(b, lane))
                  << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_equal32(u128 a, u128 b) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        const u32 mask = ir_vector_element32(a, lane) == ir_vector_element32(b, lane)
                             ? 0xFFFFFFFFu
                             : 0u;
        result |= (u128)mask << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_greater_s32(u128 a, u128 b) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        const u32 mask = (s32)ir_vector_element32(a, lane) > (s32)ir_vector_element32(b, lane)
                             ? 0xFFFFFFFFu
                             : 0u;
        result |= (u128)mask << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_min_u32(u128 a, u128 b) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        const u32 x = ir_vector_element32(a, lane), y = ir_vector_element32(b, lane);
        result |= (u128)(x < y ? x : y) << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_max_u32(u128 a, u128 b) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        const u32 x = ir_vector_element32(a, lane), y = ir_vector_element32(b, lane);
        result |= (u128)(x > y ? x : y) << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_shift_left32(u128 value, u32 shift) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        result |= (u128)ir_lsl32(ir_vector_element32(value, lane), shift, 0) << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_shift_right32(u128 value, u32 shift) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        result |= (u128)ir_lsr32(ir_vector_element32(value, lane), shift, 0) << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_shift_asr32(u128 value, u32 shift) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        result |= (u128)ir_asr32(ir_vector_element32(value, lane), shift, 0) << (32 * lane);
    }
    return result;
}
static inline u128 ir_vector_shift_left64(u128 value, u32 shift) {
    u128 result = 0;
    for (u32 lane = 0; lane < 2; lane++) {
        result |= (u128)ir_lsl64((u64)(value >> (64 * lane)), shift) << (64 * lane);
    }
    return result;
}
static inline u128 ir_vector_shift_right64(u128 value, u32 shift) {
    u128 result = 0;
    for (u32 lane = 0; lane < 2; lane++) {
        result |= (u128)ir_lsr64((u64)(value >> (64 * lane)), shift) << (64 * lane);
    }
    return result;
}
/* VSHL by a signed per-lane amount: a positive amount shifts *left*, a negative amount
 * shifts right arithmetically, and anything at or beyond 32 saturates (0 for a left shift,
 * the sign fill for a right one). This is dynarmic's `VShift<s32>`/the AVX2 path; the helper
 * used to shift right unconditionally, so every positive amount was wrong. */
static inline u32 ir_vshift32(u32 value, u32 amount) {
    const s32 shift = (s32)(s8)(u8)amount;
    if (shift >= 32) return 0;
    if (shift <= -32) return (u32)((s32)value >> 31);
    if (shift >= 0) return value << shift;
    return (u32)((s32)value >> (-shift));
}
static inline u128 ir_vector_arithmetic_vshift32(u128 value, u128 shift) {
    u128 result = 0;
    for (u32 lane = 0; lane < 4; lane++) {
        result |= (u128)ir_vshift32(ir_vector_element32(value, lane),
                                    ir_vector_element32(shift, lane))
                  << (32 * lane);
    }
    return result;
}

/* ----------------------------------------------------------- floating point
 * Straightforward host arithmetic for now. PLAN.md D09 says FP semantics need validating
 * before they can be trusted; dynarmic's own `common/fp` helpers are the reference to
 * adopt when they are (see docs/notes/recompiler-runtime.md). */
static inline float ir_f32(u32 bits) {
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
static inline u32 ir_f32_bits(float f) {
    u32 bits;
    memcpy(&bits, &f, 4);
    return bits;
}
static inline double ir_f64(u64 bits) {
    double d;
    memcpy(&d, &bits, 8);
    return d;
}
static inline u64 ir_f64_bits(double d) {
    u64 bits;
    memcpy(&bits, &d, 8);
    return bits;
}


/* --------------------------------------------------------------- conditions */
static inline int ir_cond_eq(u32 c) { return (c >> 30) & 1; }
static inline int ir_cond_ne(u32 c) { return !((c >> 30) & 1); }
static inline int ir_cond_cs(u32 c) { return (c >> 29) & 1; }
static inline int ir_cond_cc(u32 c) { return !((c >> 29) & 1); }
static inline int ir_cond_mi(u32 c) { return (c >> 31) & 1; }
static inline int ir_cond_pl(u32 c) { return !((c >> 31) & 1); }
static inline int ir_cond_vs(u32 c) { return (c >> 28) & 1; }
static inline int ir_cond_vc(u32 c) { return !((c >> 28) & 1); }
static inline int ir_cond_hi(u32 c) { return ir_cond_cs(c) && ir_cond_ne(c); }
static inline int ir_cond_ls(u32 c) { return ir_cond_cc(c) || ir_cond_eq(c); }
static inline int ir_cond_ge(u32 c) { return ir_cond_mi(c) == ir_cond_vs(c); }
static inline int ir_cond_lt(u32 c) { return ir_cond_mi(c) != ir_cond_vs(c); }
static inline int ir_cond_gt(u32 c) { return ir_cond_ne(c) && ir_cond_ge(c); }
static inline int ir_cond_le(u32 c) { return ir_cond_eq(c) || ir_cond_lt(c); }
static inline int ir_cond_al(u32 c) { (void)c; return 1; }
static inline int ir_cond_nv(u32 c) { (void)c; return 0; }

/* ------------------------------------------------------------- PC writes */
/* These are the two architectural ways the PC is written, and they are what tells the
 * dispatcher where to go next: the Thumb bit comes from bit 0 of the value. */
static inline void ir_bx_write_pc(GuestCtx* c, u32 value) {
    c->t = (u8)(value & 1u);
    c->r[15] = value & (c->t ? 0xFFFFFFFEu : 0xFFFFFFFCu);
}
static inline void ir_branch_write_pc(GuestCtx* c, u32 value) {
    c->r[15] = value & (c->t ? 0xFFFFFFFEu : 0xFFFFFFFCu);
}

/* ------------------------------------------------------------ exclusives */
/* LDREX/STREX as load-linked/store-conditional on a compare-and-swap (D71 step 3b; design 5.2,
 * the same shape as Vita3K's ExclusiveMonitor callbacks, which take an `expected` value). The
 * read records {address, value, width} in the ctx; the write does `__atomic_compare_exchange_n`
 * of the recorded value against the word and so succeeds only when nothing changed it in
 * between, whichever host thread wrote. Value comparison cannot see an ABA change: accepted,
 * the guest's users are counters, reference counts and spin locks. A write without a live read,
 * or after CLREX, fails (returns 1; 0 is success, as STREX defines it); the record is always
 * cleared. A write whose width differs from the read's (never produced by the game, and
 * UNPREDICTABLE on the hardware) keeps the old behaviour: a plain store when the address matches.
 * Always on: it replaces a plain store at ~1,030 write sites that run rarely (task-98 measured the
 * throughput). The `may_alias` pointer types keep the builtin legal against the byte array. */
typedef u8  __attribute__((may_alias)) u8_xalias;
typedef u16 __attribute__((may_alias)) u16_xalias;
typedef u32 __attribute__((may_alias)) u32_xalias;
typedef u64 __attribute__((may_alias)) u64_xalias;

static inline void ir_clear_exclusive(GuestCtx* c) {
    c->exclusive_tag = 0;
}
static inline void ir_exclusive_note(GuestCtx* c, u32 addr, u32 size, u64 value) {
    c->exclusive_tag = addr + 1;
    c->exclusive_size = size;
    c->exclusive_val = value;
}
static inline u32 ir_exclusive_read8(GuestCtx* c, u32 addr) {
    const u32 v = __atomic_load_n((const u8_xalias*)(c->mem + addr), __ATOMIC_ACQUIRE);
    ir_exclusive_note(c, addr, 1, v);
    return v;
}
static inline u32 ir_exclusive_read32(GuestCtx* c, u32 addr) {
#if W2048_ENABLE_WATCH_READ
    ir_watch_read(c, addr, 4, "read32");
#endif
    const u32 v = __atomic_load_n((const u32_xalias*)(c->mem + addr), __ATOMIC_ACQUIRE);
    ir_exclusive_note(c, addr, 4, v);
    return v;
}
/* The 64-bit forms (LDREXD/STREXD): one address tag as before, so an exclusive write matches an
 * exclusive read of the address; the CAS needs the same width, see the note above. */
static inline u64 ir_exclusive_read64(GuestCtx* c, u32 addr) {
    const u64 v = __atomic_load_n((const u64_xalias*)(c->mem + addr), __ATOMIC_ACQUIRE);
    ir_exclusive_note(c, addr, 8, v);
    return v;
}
static inline u32 ir_exclusive_write8(GuestCtx* c, u32 addr, u8 value) {
    int ok = 0;
    if (c->exclusive_tag == addr + 1) {
        if (c->exclusive_size == 1) {
            u8 expected = (u8)c->exclusive_val;
            ok = __atomic_compare_exchange_n((u8_xalias*)(c->mem + addr), &expected, value, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        } else {
            ir_write8_impl(c, addr, value);
            ok = 1;
        }
    }
    c->exclusive_tag = 0;
    return ok ? 0u : 1u;
}
static inline u32 ir_exclusive_write32(GuestCtx* c, u32 addr, u32 value) {
    int ok = 0;
    if (c->exclusive_tag == addr + 1) {
        if (c->exclusive_size == 4) {
            u32 expected = (u32)c->exclusive_val;
            ok = __atomic_compare_exchange_n((u32_xalias*)(c->mem + addr), &expected, value, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        } else {
            ir_write32_impl(c, addr, value);
            ok = 1;
        }
    }
    c->exclusive_tag = 0;
    return ok ? 0u : 1u;
}
static inline u32 ir_exclusive_write64(GuestCtx* c, u32 addr, u64 value) {
    int ok = 0;
    if (c->exclusive_tag == addr + 1) {
        if (c->exclusive_size == 8) {
            u64 expected = c->exclusive_val;
            ok = __atomic_compare_exchange_n((u64_xalias*)(c->mem + addr), &expected, value, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        } else {
            ir_write64_impl(c, addr, value);
            ok = 1;
        }
    }
    c->exclusive_tag = 0;
    return ok ? 0u : 1u;
}

/* A loop edge in generated code (the head of a backward-branch target, src/recompiler/emit_fn_c.py):
 * a compiler barrier, so a guest spin on memory another host thread writes cannot have its load
 * hoisted into a register by -O2. No machine instruction: x86 already orders the loads. */
#ifndef W2048_NO_LOOP_EDGE
#define IR_LOOP_EDGE() __asm__ volatile("" ::: "memory")
#else
#define IR_LOOP_EDGE() ((void)0)     /* a measurement build: -DW2048_NO_LOOP_EDGE */
#endif

/* ------------------------------------------------------------- FP helpers */
static inline u32 ir_fp_compare32(float a, float b) {
    /* Unordered: N=0, Z=0, C=1, V=1. The comment always said so; the code returned 0, which
     * cleared C and V - and every FP comparison in the game goes through here. */
    if (a != a || b != b) return CPSR_C | CPSR_V;
    if (a == b) return CPSR_Z | CPSR_C;
    if (a < b) return CPSR_N;
    return CPSR_C;
}
static inline u32 ir_fp_compare64(double a, double b) {
    if (a != a || b != b) return CPSR_C | CPSR_V;
    if (a == b) return CPSR_Z | CPSR_C;
    if (a < b) return CPSR_N;
    return CPSR_C;
}
/* Float-to-integer conversions, with the rounding mode the IR carries as the third argument
 * (`FP::RoundingMode`, dynarmic's common/fp/rounding_mode.h):
 *
 *   0 ToNearest_TieEven   1 TowardsPlusInfinity   2 TowardsMinusInfinity
 *   3 TowardsZero         4 ToNearest_TieAwayFromZero   5 ToOdd (unreachable for a conversion)
 *
 * The argument was dropped by the emitter and every conversion rounded to nearest, on the
 * assumption that the image's FPSCR holds the reset mode. It does not: **every** float-to-int
 * conversion in the dump - 945 `vcvt.u32.f32`, 950 `vcvt.s32.f32`, 21 `vcvt.u32.f64`,
 * 3 `vcvt.s32.f64` and the 147 vector forms - carries mode 3, because a C cast to an integer
 * compiles to `vcvtr` (round towards zero). Rounding to nearest truncates nothing, so every
 * `(int)` cast in the game came out one count high whenever the fraction was 0.5 or more.
 * That is not a rounding detail: `rand() % 6` (a double divide of a value near 2^31) came out
 * 71, -24 and -79 instead of 0..5, which put an out-of-range index into FUN_8119f0dc's stack
 * arrays and overwrote the function's own saved `lr` (ANOM-042).
 *
 * The value is taken as `double` on purpose. The single-precision path widens exactly, and the
 * double path used to be reached through a `(float)` cast - so a quotient above 2^24 lost its
 * low bits before it was ever rounded. */
static inline double ir_round_to_mode(double value, u32 rounding) {
    if (!isfinite(value)) {
        return value;  /* saturation is the caller's job; a mode cannot change an infinity */
    }
    const double truncated = trunc(value);
    const double fraction = fabs(value - truncated);
    if (fraction == 0.0) {
        return value;  /* exact: no mode can round it differently */
    }
    const int odd = fmod(fabs(truncated), 2.0) != 0.0;
    switch (rounding) {
    case 1:
        return ceil(value);
    case 2:
        return floor(value);
    case 0:
    case 4: {
        /* Nearest, and on a tie either to even (mode 0) or away from zero (mode 4). */
        const int away_on_tie = (rounding == 4);
        if (fraction > 0.5 || (fraction == 0.5 && (away_on_tie || odd))) {
            return (value < 0.0) ? truncated - 1.0 : truncated + 1.0;
        }
        return truncated;
    }
    case 3:
    case 5:
    default:
        /* Towards zero - what a C cast emits, and the mode every conversion in this image
         * carries. `ToOdd` is not reachable for a conversion: dynarmic's FPToFixed asserts it
         * away, so it falls out here as the truncation instead of a fabricated sticky value. */
        return truncated;
    }
}
static inline u32 ir_to_fixed_u32(double value, u32 fbits, u32 rounding) {
    if (value != value) return 0;  /* a NaN converts to zero, not to a saturated bound */
    /* `1u << fbits` is undefined for the fbits values a guest can name (32 and up), so the
     * scale is built with ldexp, which is exact for a power of two. */
    const double scaled = ir_round_to_mode(value * ldexp(1.0, (int)fbits), rounding);
    if (scaled >= 4294967295.0) return 0xFFFFFFFFu;
    if (scaled <= 0.0) return 0;
    return (u32)scaled;
}
static inline u32 ir_to_fixed_s32(double value, u32 fbits, u32 rounding) {
    if (value != value) return 0;
    const double scaled = ir_round_to_mode(value * ldexp(1.0, (int)fbits), rounding);
    if (scaled >= 2147483647.0) return 0x7FFFFFFFu;
    if (scaled <= -2147483648.0) return 0x80000000u;
    return (u32)(s32)scaled;
}
/* `mrc p15, 0, rX, c13, c0, 3` reads TPIDRURO, the thread pointer: the ARM EABI puts a
 * thread's `__thread` variables at offsets from it, and the guest reads it once per function and
 * keeps it in a callee-saved register (`mrc` into r10, then `ldr [r10, #off]`).
 *
 * It used to answer the guest's FPSCR - a placeholder, and a plausible-looking one: FPSCR's
 * N flag made it 0x80000000 at an unlucky moment, so the game's `*thread_pointer = ptr` wrote to
 * the base of user RAM (ANOM-036). The encoding is the walker's packed
 * (coproc, two, opc1, CRn, CRm, opc2); the only MRC this game executes is this one, and anything
 * else is *not* modelled rather than answered with something arbitrary. */
#define IR_COPROC_TPIDRURO 0x0f00000d00030000ull
static inline u32 ir_coproc_get_one_word(GuestCtx* c, u64 encoding) {
    if (encoding == IR_COPROC_TPIDRURO) {
        return c->tls;
    }
    return 0;
}

/* -------------------------------------------------------- FP environments
 * There are two of them, and which one an opcode sees is decided by its `fpcr_controlled`
 * argument, which the emitter drops:
 *
 *   - the *scalar* ops (FPAdd32, FPMul64, FPDiv32, FPSqrt32, the conversions, ...) have no
 *     such argument, so they observe the guest FPCR. Out of reset that is FZ=0 and DN=0 -
 *     no flushing, and a NaN is whatever the operation produced, with one correction:
 *     dynarmic post-processes a NaN the operation *generated* by flipping its sign
 *     (PostProcessNaN), i.e. a generated NaN is the positive default NaN.
 *   - the *vector* ops (FPVector*, and FPCompare32/64 when passed 0) are all emitted with
 *     fpcr_controlled = 0 in this game's IR - measured over the whole dump - and dynarmic
 *     answers that with the ASIMD standard value of the FPCR: FZ=1, DN=1, plus
 *     denormals-are-zero on the inputs (through the SSE MXCSR it switches to). Every NaN
 *     result is then the default NaN, and denormals are flushed on the way in and out.
 *
 * guest.h implements exactly those two environments; docs/notes/opcode-fixes.md records the
 * measurement and what it would take to model the argument instead. */
#define IR_F32_DEFAULT_NAN 0x7FC00000u
#define IR_F64_DEFAULT_NAN 0x7FF8000000000000ull

static inline u32 ir_f32_is_nan(u32 bits) {
    return (bits & 0x7F800000u) == 0x7F800000u && (bits & 0x007FFFFFu) != 0;
}
static inline u32 ir_f32_is_denormal(u32 bits) {
    return (bits & 0x7F800000u) == 0 && (bits & 0x007FFFFFu) != 0;
}
static inline u32 ir_f32_is_infinity(u32 bits) {
    return (bits & 0x7FFFFFFFu) == 0x7F800000u;
}
static inline u32 ir_f32_signed_zero(u32 bits) { return bits & 0x80000000u; }
static inline u64 ir_f64_is_nan(u64 bits) {
    return (bits & 0x7FF0000000000000ull) == 0x7FF0000000000000ull &&
           (bits & 0x000FFFFFFFFFFFFFull) != 0;
}
static inline u64 ir_f64_is_denormal(u64 bits) {
    return (bits & 0x7FF0000000000000ull) == 0 && (bits & 0x000FFFFFFFFFFFFFull) != 0;
}

/* A NaN operand is what comes out, not what the host would have produced: a *signalling*
 * NaN takes precedence over a quiet one (whichever side and whichever order), the first
 * operand wins within a class, and the chosen NaN comes out quieted. That is dynarmic's
 * ProcessNaN, and it is what the ISA asks for - the host's SSE quietly returns the first
 * NaN, which gets the qNaN/sNaN case wrong. A NaN the operation *generated* is the default
 * NaN, and it is positive (dynarmic flips the sign of a generated NaN). */
static inline u32 ir_f32_quiet(u32 bits) { return bits | 0x00400000u; }
static inline u64 ir_f64_quiet(u64 bits) { return bits | 0x0008000000000000ull; }
static inline u32 ir_f32_is_snan(u32 bits) {
    return ir_f32_is_nan(bits) && (bits & 0x00400000u) == 0;
}
static inline u64 ir_f64_is_snan(u64 bits) {
    return ir_f64_is_nan(bits) && (bits & 0x0008000000000000ull) == 0;
}
static inline u32 ir_f32_nan_operand(u32 a, u32 b) {
    if (ir_f32_is_snan(a)) return ir_f32_quiet(a);
    if (ir_f32_is_snan(b)) return ir_f32_quiet(b);
    if (ir_f32_is_nan(a)) return a;
    if (ir_f32_is_nan(b)) return b;
    return IR_F32_DEFAULT_NAN;
}
static inline u64 ir_f64_nan_operand(u64 a, u64 b) {
    if (ir_f64_is_snan(a)) return ir_f64_quiet(a);
    if (ir_f64_is_snan(b)) return ir_f64_quiet(b);
    if (ir_f64_is_nan(a)) return a;
    if (ir_f64_is_nan(b)) return b;
    return IR_F64_DEFAULT_NAN;
}
static inline u32 ir_f32_arith(u32 a, u32 b, float result) {
    if (ir_f32_is_nan(a) || ir_f32_is_nan(b)) return ir_f32_nan_operand(a, b);
    const u32 bits = ir_f32_bits(result);
    return ir_f32_is_nan(bits) ? IR_F32_DEFAULT_NAN : bits;
}
static inline u64 ir_f64_arith(u64 a, u64 b, double result) {
    if (ir_f64_is_nan(a) || ir_f64_is_nan(b)) return ir_f64_nan_operand(a, b);
    const u64 bits = ir_f64_bits(result);
    return ir_f64_is_nan(bits) ? IR_F64_DEFAULT_NAN : bits;
}

static inline u32 ir_f32_add(u32 a, u32 b) { return ir_f32_arith(a, b, ir_f32(a) + ir_f32(b)); }
static inline u32 ir_f32_sub(u32 a, u32 b) { return ir_f32_arith(a, b, ir_f32(a) - ir_f32(b)); }
static inline u32 ir_f32_mul(u32 a, u32 b) { return ir_f32_arith(a, b, ir_f32(a) * ir_f32(b)); }
static inline u32 ir_f32_div(u32 a, u32 b) { return ir_f32_arith(a, b, ir_f32(a) / ir_f32(b)); }
static inline u32 ir_f32_sqrt(u32 a) {
    if (ir_f32_is_nan(a)) return ir_f32_nan_operand(a, a);
    const u32 bits = ir_f32_bits(sqrtf(ir_f32(a)));
    return ir_f32_is_nan(bits) ? IR_F32_DEFAULT_NAN : bits;
}
static inline u64 ir_f64_add(u64 a, u64 b) { return ir_f64_arith(a, b, ir_f64(a) + ir_f64(b)); }
static inline u64 ir_f64_sub(u64 a, u64 b) { return ir_f64_arith(a, b, ir_f64(a) - ir_f64(b)); }
static inline u64 ir_f64_mul(u64 a, u64 b) { return ir_f64_arith(a, b, ir_f64(a) * ir_f64(b)); }
static inline u64 ir_f64_div(u64 a, u64 b) { return ir_f64_arith(a, b, ir_f64(a) / ir_f64(b)); }

/* The ASIMD standard environment: FZ (flush the result) and DAZ (flush the input) both on,
 * and DN (the default NaN) on. */
static inline u32 ir_f32_daz(u32 bits) {  /* denormals-are-zero, on the input side */
    return ir_f32_is_denormal(bits) ? ir_f32_signed_zero(bits) : bits;
}
static inline u32 ir_f32_fz(u32 bits) {  /* flush-to-zero, on the result side */
    return ir_f32_is_denormal(bits) ? ir_f32_signed_zero(bits) : bits;
}
static inline u32 ir_f32_standard_result(float result) {
    const u32 bits = ir_f32_bits(result);
    if (ir_f32_is_nan(bits)) return IR_F32_DEFAULT_NAN;  /* DN: every NaN lane is the default */
    return ir_f32_fz(bits);
}

/* ---------------------------------------------------- ARM's reciprocal estimates
 * VRECPE/VRSQRTE are table approximations, not the exact reciprocal: dynarmic computes them
 * in software (common/fp/op/FPRecipEstimate.cpp) and only eight bits of the result are
 * architecturally defined. These are that algorithm, with the FPCR fixed at the ASIMD
 * standard value the vector ops get (FZ=1, DN=1). */
/* The two estimate tables, as the functions below compute them (`ir_*_estimate_table_compute`, kept
 * for the test that checks every entry). The rsqrt one is a linear search of up to ~500 steps per lane;
 * it was 58% of the time in the hottest animation function (`vrsqrte` on a quaternion), so both are
 * looked up. Inputs are always in [128, 512): the mantissa's top 8 or 9 bits. */
static const u32 ir_recip_estimate_lut[512] = {
    262144, 87381, 52429, 37449, 29127, 23831, 20165, 17476, 15420, 13797, 12483, 11398, 10486, 9709, 9039, 8456,
    7944, 7490, 7085, 6722, 6394, 6096, 5825, 5578, 5350, 5140, 4946, 4766, 4599, 4443, 4297, 4161,
    4033, 3913, 3799, 3692, 3591, 3495, 3404, 3318, 3236, 3158, 3084, 3013, 2945, 2881, 2819, 2759,
    2703, 2648, 2595, 2545, 2497, 2450, 2405, 2362, 2320, 2280, 2241, 2203, 2166, 2131, 2097, 2064,
    2032, 2001, 1971, 1942, 1913, 1886, 1859, 1833, 1808, 1783, 1759, 1736, 1713, 1691, 1670, 1649,
    1628, 1608, 1589, 1570, 1551, 1533, 1515, 1498, 1481, 1464, 1448, 1432, 1417, 1402, 1387, 1372,
    1358, 1344, 1331, 1317, 1304, 1291, 1279, 1266, 1254, 1242, 1231, 1219, 1208, 1197, 1186, 1176,
    1165, 1155, 1145, 1135, 1125, 1116, 1106, 1097, 1088, 1079, 1070, 1061, 1053, 1044, 1036, 1028,
    1020, 1012, 1004, 997, 989, 982, 975, 967, 960, 953, 946, 940, 933, 926, 920, 913,
    907, 901, 895, 889, 883, 877, 871, 865, 859, 854, 848, 843, 838, 832, 827, 822,
    817, 812, 807, 802, 797, 792, 787, 783, 778, 773, 769, 764, 760, 755, 751, 747,
    743, 738, 734, 730, 726, 722, 718, 714, 710, 707, 703, 699, 695, 692, 688, 684,
    681, 677, 674, 670, 667, 664, 660, 657, 654, 650, 647, 644, 641, 638, 635, 632,
    629, 626, 623, 620, 617, 614, 611, 608, 605, 603, 600, 597, 594, 592, 589, 586,
    584, 581, 579, 576, 574, 571, 569, 566, 564, 561, 559, 557, 554, 552, 550, 547,
    545, 543, 541, 538, 536, 534, 532, 530, 527, 525, 523, 521, 519, 517, 515, 513,
    511, 509, 507, 505, 503, 501, 499, 497, 496, 494, 492, 490, 488, 486, 485, 483,
    481, 479, 477, 476, 474, 472, 471, 469, 467, 466, 464, 462, 461, 459, 457, 456,
    454, 453, 451, 450, 448, 447, 445, 444, 442, 441, 439, 438, 436, 435, 433, 432,
    430, 429, 428, 426, 425, 423, 422, 421, 419, 418, 417, 415, 414, 413, 412, 410,
    409, 408, 406, 405, 404, 403, 401, 400, 399, 398, 397, 395, 394, 393, 392, 391,
    390, 388, 387, 386, 385, 384, 383, 382, 380, 379, 378, 377, 376, 375, 374, 373,
    372, 371, 370, 369, 368, 367, 366, 365, 364, 363, 362, 361, 360, 359, 358, 357,
    356, 355, 354, 353, 352, 351, 350, 349, 348, 347, 346, 345, 344, 344, 343, 342,
    341, 340, 339, 338, 337, 337, 336, 335, 334, 333, 332, 331, 331, 330, 329, 328,
    327, 326, 326, 325, 324, 323, 322, 322, 321, 320, 319, 319, 318, 317, 316, 315,
    315, 314, 313, 312, 312, 311, 310, 309, 309, 308, 307, 307, 306, 305, 304, 304,
    303, 302, 302, 301, 300, 300, 299, 298, 298, 297, 296, 296, 295, 294, 294, 293,
    292, 292, 291, 290, 290, 289, 288, 288, 287, 286, 286, 285, 285, 284, 283, 283,
    282, 282, 281, 280, 280, 279, 279, 278, 277, 277, 276, 276, 275, 274, 274, 273,
    273, 272, 272, 271, 271, 270, 269, 269, 268, 268, 267, 267, 266, 266, 265, 265,
    264, 263, 263, 262, 262, 261, 261, 260, 260, 259, 259, 258, 258, 257, 257, 256,
};
static const u32 ir_rsqrt_estimate_lut[512] = {
    8192, 4730, 3664, 3096, 2731, 2470, 2272, 2115, 1987, 1879, 1788, 1708, 1638, 1577, 1521, 1471,
    1426, 1385, 1347, 1312, 1279, 1249, 1221, 1195, 1170, 1147, 1125, 1105, 1085, 1067, 1049, 1032,
    1016, 1001, 986, 972, 959, 946, 934, 922, 910, 899, 889, 878, 868, 859, 849, 840,
    832, 823, 815, 807, 799, 792, 785, 778, 771, 764, 757, 751, 745, 739, 733, 727,
    721, 716, 710, 705, 700, 695, 690, 685, 680, 676, 671, 667, 662, 658, 654, 650,
    646, 642, 638, 634, 630, 626, 623, 619, 616, 612, 609, 606, 602, 599, 596, 593,
    590, 587, 584, 581, 578, 575, 572, 569, 567, 564, 561, 559, 556, 554, 551, 549,
    546, 544, 541, 539, 537, 534, 532, 530, 528, 526, 523, 521, 519, 517, 515, 513,
    511, 509, 507, 505, 503, 501, 499, 498, 496, 494, 492, 490, 489, 487, 485, 484,
    482, 480, 479, 477, 475, 474, 472, 471, 469, 468, 466, 465, 463, 462, 460, 459,
    457, 456, 454, 453, 452, 450, 449, 448, 446, 445, 444, 442, 441, 440, 439, 437,
    436, 435, 434, 432, 431, 430, 429, 428, 426, 425, 424, 423, 422, 421, 420, 419,
    418, 416, 415, 414, 413, 412, 411, 410, 409, 408, 407, 406, 405, 404, 403, 402,
    401, 400, 399, 398, 397, 396, 396, 395, 394, 393, 392, 391, 390, 389, 388, 387,
    387, 386, 385, 384, 383, 382, 382, 381, 380, 379, 378, 377, 377, 376, 375, 374,
    374, 373, 372, 371, 370, 370, 369, 368, 367, 367, 366, 365, 365, 364, 363, 362,
    361, 361, 360, 360, 359, 359, 357, 357, 356, 356, 355, 355, 353, 353, 352, 352,
    351, 351, 349, 349, 348, 348, 347, 347, 346, 346, 344, 344, 343, 343, 342, 342,
    341, 341, 340, 340, 338, 338, 337, 337, 336, 336, 335, 335, 334, 334, 333, 333,
    332, 332, 331, 331, 330, 330, 328, 328, 327, 327, 326, 326, 325, 325, 324, 324,
    323, 323, 322, 322, 321, 321, 320, 320, 319, 319, 318, 318, 317, 317, 316, 316,
    316, 316, 315, 315, 314, 314, 313, 313, 312, 312, 311, 311, 310, 310, 309, 309,
    308, 308, 307, 307, 307, 307, 306, 306, 305, 305, 304, 304, 303, 303, 302, 302,
    302, 302, 301, 301, 300, 300, 299, 299, 298, 298, 298, 298, 297, 297, 296, 296,
    295, 295, 294, 294, 294, 294, 293, 293, 292, 292, 291, 291, 291, 291, 290, 290,
    289, 289, 289, 289, 288, 288, 287, 287, 286, 286, 286, 286, 285, 285, 284, 284,
    284, 284, 283, 283, 282, 282, 282, 282, 281, 281, 280, 280, 280, 280, 279, 279,
    278, 278, 278, 278, 277, 277, 276, 276, 276, 276, 275, 275, 275, 275, 274, 274,
    273, 273, 273, 273, 272, 272, 272, 272, 271, 271, 270, 270, 270, 270, 269, 269,
    269, 269, 268, 268, 267, 267, 267, 267, 266, 266, 266, 266, 265, 265, 265, 265,
    264, 264, 264, 264, 263, 263, 262, 262, 262, 262, 261, 261, 261, 261, 260, 260,
    260, 260, 259, 259, 259, 259, 258, 258, 258, 258, 257, 257, 257, 257, 256, 256,
};

static inline u32 ir_recip_estimate_table_compute(u32 a) {
    /* Common::RecipEstimate for a in [256, 512): the ARM ARM's table, computed the way
     * dynarmic's own table is computed (one division per entry). */
    const u64 odd = (u64)a * 2 + 1;
    const u64 b = (1u << 19) / odd;
    return (u32)((b + 1) / 2);
}
static inline u32 ir_rsqrt_estimate_table_compute(u32 a) {
    /* Common::RecipSqrtEstimate: the largest b (u0.9) with b < 1/sqrt(a), rounded to u0.8. */
    u64 x = a;
    if (x < 256) {
        x = x * 2 + 1;     /* [0.25, 0.5) */
    } else {
        x = (x | 1) * 2;   /* [0.5, 1.0) */
    }
    u64 b = 512;
    while (x * (b + 1) * (b + 1) < (1u << 28)) b++;
    return (u32)((b + 1) / 2);
}
static inline u32 ir_recip_estimate_table(u32 a) {
    return a < 512 ? ir_recip_estimate_lut[a] : ir_recip_estimate_table_compute(a);
}
static inline u32 ir_rsqrt_estimate_table(u32 a) {
    return a < 512 ? ir_rsqrt_estimate_lut[a] : ir_rsqrt_estimate_table_compute(a);
}

/* Unpack one f32 for the estimate algorithms. Denormals are zero (FZ is set), NaNs and
 * infinities are separate cases, and the mantissa is normalised to the top of a u64 the way
 * dynarmic's FPUnpack does (its normalized_point_position is 62). */
enum { IR_FP_ZERO, IR_FP_NONZERO, IR_FP_INFINITY, IR_FP_NAN };
static inline int ir_f32_unpack_standard(u32 bits, u32* sign, int* exponent, u64* mantissa) {
    const u32 raw_exponent = (bits >> 23) & 0xFF;
    const u32 fraction = bits & 0x007FFFFFu;
    *sign = ir_f32_signed_zero(bits);
    if (raw_exponent == 0xFF) return fraction == 0 ? IR_FP_INFINITY : IR_FP_NAN;
    if (raw_exponent == 0) return IR_FP_ZERO;  /* zero or, with FZ, a flushed denormal */
    *exponent = (int)raw_exponent - 127;
    *mantissa = (u64)(fraction | 0x00800000u) << (62 - 23);
    return IR_FP_NONZERO;
}

static inline u32 ir_recip_estimate32(u32 bits) {
    u32 sign;
    int exponent;
    u64 mantissa;
    switch (ir_f32_unpack_standard(bits, &sign, &exponent, &mantissa)) {
    case IR_FP_NAN: return IR_F32_DEFAULT_NAN;          /* DN */
    case IR_FP_INFINITY: return sign;                   /* +-0 */
    case IR_FP_ZERO: return sign | 0x7F800000u;         /* +-inf */
    default: break;
    }
    if (exponent < -128) return sign | 0x7F800000u;     /* overflow: +-inf */
    if (exponent >= 126) return sign;                   /* FZ: the result would be denormal */
    const u64 scaled = mantissa >> (62 - 8);
    u64 estimate = (u64)ir_recip_estimate_table((u32)scaled) << (23 - 8);
    int result_exponent = -(exponent + 1);
    if (result_exponent < -126) {
        if (result_exponent == -127) {
            estimate |= 1u << 23;
            estimate >>= 1;
        } else if (result_exponent == -128) {
            estimate |= 1u << 23;
            estimate >>= 2;
            result_exponent++;
        } else {
            return sign | 0x7F800000u;
        }
    }
    return ((u32)(result_exponent + 127) << 23) | ((u32)estimate & 0x007FFFFFu) | sign;
}

static inline u32 ir_rsqrt_estimate32(u32 bits) {
    u32 sign;
    int exponent;
    u64 mantissa;
    switch (ir_f32_unpack_standard(bits, &sign, &exponent, &mantissa)) {
    case IR_FP_NAN: return IR_F32_DEFAULT_NAN;          /* DN */
    case IR_FP_ZERO: return sign | 0x7F800000u;         /* +-inf */
    case IR_FP_INFINITY: return sign ? IR_F32_DEFAULT_NAN : 0;  /* a negative input is invalid */
    default: break;
    }
    if (sign) return IR_F32_DEFAULT_NAN;                /* negative input: invalid -> default NaN */
    const int result_exponent = (-(exponent + 1)) >> 1;
    const int shift = 62 - (exponent % 2 == 0 ? 7 : 8);
    const u64 scaled = mantissa >> shift;
    const u64 estimate = ir_rsqrt_estimate_table((u32)scaled);
    return ((u32)(result_exponent + 127) << 23) |
           (((u32)estimate << (23 - 8)) & 0x007FFFFFu);
}

/* The two fused refinement steps (VRECPS/VRSQRTS) as dynarmic's software versions define
 * them, plus the special cases the JIT falls back for. */
static inline u32 ir_recip_step_fused32(u32 a_bits, u32 b_bits) {
    const u32 a = ir_f32_daz(a_bits);
    const u32 b = ir_f32_daz(b_bits);
    if (ir_f32_is_nan(a) || ir_f32_is_nan(b)) return IR_F32_DEFAULT_NAN;  /* DN */
    const float a_value = ir_f32(a);
    const float b_value = ir_f32(b);
    if ((ir_f32_is_infinity(a) && b_value == 0.0f) ||
        (a_value == 0.0f && ir_f32_is_infinity(b))) {
        return ir_f32_bits(2.0f);
    }
    if (ir_f32_is_infinity(a) || ir_f32_is_infinity(b)) {
        return ir_f32_bits(-a_value * b_value);  /* +-inf, with the product's sign */
    }
    return ir_f32_standard_result(fmaf(-a_value, b_value, 2.0f));
}
static inline u32 ir_rsqrt_step_fused32(u32 a_bits, u32 b_bits) {
    const u32 a = ir_f32_daz(a_bits);
    const u32 b = ir_f32_daz(b_bits);
    if (ir_f32_is_nan(a) || ir_f32_is_nan(b)) return IR_F32_DEFAULT_NAN;
    const float a_value = ir_f32(a);
    const float b_value = ir_f32(b);
    if ((ir_f32_is_infinity(a) && b_value == 0.0f) ||
        (a_value == 0.0f && ir_f32_is_infinity(b))) {
        return ir_f32_bits(1.5f);
    }
    if (ir_f32_is_infinity(a) || ir_f32_is_infinity(b)) {
        return ir_f32_bits(-a_value * b_value);
    }
    return ir_f32_standard_result(fmaf(-a_value, b_value, 3.0f) / 2.0f);
}

/* ------------------------------------------------------------------- AdvSIMD (NEON)
 * A U128 value is 128 bits, i.e. four f32 lanes for the ...32 operations below. dynarmic's
 * IR has these as single opcodes with one SSE/NEON instruction behind them; there is no CPU
 * here, so they are loops over the lanes, each lane going through the ASIMD standard
 * floating-point environment (see the FP environments note above).
 *
 * NaN behaviour follows dynarmic's: a comparison is false when either operand is NaN, and
 * FMAX/FMIN give the default NaN (which is the ISA's rule for VMAX/VMIN). */
static inline float ir_lane_f32(u128 value, int lane) {
    return ir_f32((u32)(value >> (32 * lane)));
}
static inline u32 ir_lane_bits32(u128 value, int lane) {
    return (u32)(value >> (32 * lane));
}
static inline u128 ir_put_lane_bits(u128 value, int lane, u32 bits) {
    const u128 mask = (u128)0xFFFFFFFFu << (32 * lane);
    return (value & ~mask) | ((u128)bits << (32 * lane));
}

/* A lane's operand, with denormals flushed on the way in. */
static inline float ir_vec_input(u128 value, int lane) {
    return ir_f32(ir_f32_daz(ir_lane_bits32(value, lane)));
}

/* VMAX/VMIN: the default NaN if either lane is a NaN, and the ISA's answer for equal
 * operands - min(+0,-0) is -0 because the two sign bits are ored, max is +0 because they
 * are anded. */
static inline u32 ir_vec_min_bits(float x, float y) {
    const u32 xb = ir_f32_bits(x);
    const u32 yb = ir_f32_bits(y);
    if (ir_f32_is_nan(xb) || ir_f32_is_nan(yb)) return IR_F32_DEFAULT_NAN;
    if (x == y) return xb | yb;
    return ir_f32_bits(x < y ? x : y);
}
static inline u32 ir_vec_max_bits(float x, float y) {
    const u32 xb = ir_f32_bits(x);
    const u32 yb = ir_f32_bits(y);
    if (ir_f32_is_nan(xb) || ir_f32_is_nan(yb)) return IR_F32_DEFAULT_NAN;
    if (x == y) return xb & yb;
    return ir_f32_bits(x > y ? x : y);
}

#define IR_VEC_UNARY32(name, expression)                                     \
    static inline u128 name(u128 a) {                                        \
        u128 result = 0;                                                     \
        for (int lane = 0; lane < 4; lane++) {                               \
            const float x = ir_vec_input(a, lane);                           \
            result = ir_put_lane_bits(result, lane,                          \
                                      ir_f32_standard_result(expression));   \
        }                                                                    \
        return result;                                                       \
    }
#define IR_VEC_BINARY32(name, expression)                                    \
    static inline u128 name(u128 a, u128 b) {                                \
        u128 result = 0;                                                     \
        for (int lane = 0; lane < 4; lane++) {                               \
            const float x = ir_vec_input(a, lane);                           \
            const float y = ir_vec_input(b, lane);                           \
            result = ir_put_lane_bits(result, lane,                          \
                                      ir_f32_standard_result(expression));   \
        }                                                                    \
        return result;                                                       \
    }
#define IR_VEC_COMPARE32(name, condition)                              \
    static inline u128 name(u128 a, u128 b) {                          \
        u128 result = 0;                                               \
        for (int lane = 0; lane < 4; lane++) {                          \
            const float x = ir_vec_input(a, lane);                       \
            const float y = ir_vec_input(b, lane);                       \
            if (condition) result |= (u128)0xFFFFFFFFu << (32 * lane);   \
        }                                                              \
        return result;                                                 \
    }

/* VRECPE/VRSQRTE are ARM's *estimates*: dynarmic computes them with the algorithms below,
 * not with 1/x, and only eight bits of the result are architecturally defined. */
static inline u128 ir_vec_recip_estimate32(u128 a) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        result = ir_put_lane_bits(result, lane, ir_recip_estimate32(ir_lane_bits32(a, lane)));
    }
    return result;
}
static inline u128 ir_vec_rsqrt_estimate32(u128 a) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        result = ir_put_lane_bits(result, lane, ir_rsqrt_estimate32(ir_lane_bits32(a, lane)));
    }
    return result;
}
/* Negate and abs are bit operations in dynarmic too, so they stay out of the FP
 * environment: a denormal stays a denormal and a NaN keeps its payload. */
static inline u128 ir_vec_neg32(u128 a) {
    return a ^ (((u128)0x8000000080000000ull << 64) | 0x8000000080000000ull);
}
static inline u128 ir_vec_abs32(u128 a) {
    return a & (((u128)0x7FFFFFFF7FFFFFFFull << 64) | 0x7FFFFFFF7FFFFFFFull);
}
/* The scalar path for the three hot float ops. Out of line and cold on purpose: inlined behind the
 * fast path it would put the four-lane loop at every call site again (one NEON function was 32 KB
 * of x86 for 458 bytes of ARM). */
#define IR_VEC_BINARY32_COLD(name, expression)                               \
    static __attribute__((noinline, cold)) u128 name(u128 a, u128 b) {       \
        u128 result = 0;                                                     \
        for (int lane = 0; lane < 4; lane++) {                               \
            const float x = ir_vec_input(a, lane);                           \
            const float y = ir_vec_input(b, lane);                           \
            result = ir_put_lane_bits(result, lane,                          \
                                      ir_f32_standard_result(expression));   \
        }                                                                    \
        return result;                                                       \
    }
IR_VEC_BINARY32_COLD(ir_vec_add32_scalar, x + y)
IR_VEC_BINARY32_COLD(ir_vec_sub32_scalar, x - y)
IR_VEC_BINARY32_COLD(ir_vec_mul32_scalar, x * y)

#if defined(W2048_SSE)
#include <emmintrin.h>
/* Fast path: do the operation with one SSE instruction and use the result when it provably equals
 * the ASIMD standard-FP-environment answer. That holds when no input and no result lane is a NaN
 * or a denormal: ARM flushes denormal inputs and results to zero and returns the default NaN, x86
 * (without FTZ/DAZ) does neither, but for every other value both give the same round-to-nearest
 * IEEE result (infinities, zeros and their signs included). Any such lane sends the whole vector
 * to the scalar path, which does it lane by lane exactly as before. */
/* u128 <-> __m128i without a stack round trip. A memcpy between the two makes gcc store the two
 * 64-bit halves of the __int128 and reload them as one 16-byte vector (a failed store-to-load
 * forward, ~12 cycles) and do the reverse for the result; building the vector from the halves in
 * registers (movq, movq, punpcklqdq) and splitting it back (movq, movhlps+movq) keeps every
 * transfer in registers. Bit-identical: only the route of the same 128 bits changes. */
static inline __attribute__((always_inline)) __m128i ir_u128_to_vec(u128 v) {
    return _mm_unpacklo_epi64(_mm_cvtsi64_si128((long long)(u64)v),
                              _mm_cvtsi64_si128((long long)(u64)(v >> 64)));
}
static inline __attribute__((always_inline)) u128 ir_vec_to_u128(__m128i v) {
    const u64 lo = (u64)_mm_cvtsi128_si64(v);
    const u64 hi = (u64)_mm_cvtsi128_si64(_mm_unpackhi_epi64(v, v));
    return ((u128)hi << 64) | lo;
}
/* All-ones in every lane that is neither a NaN nor a non-zero denormal (zeros, normals and
 * infinities pass), as float compares: |x| >= FLT_MIN is false for a NaN (unordered) and for a
 * denormal, |x| == 0 admits the zeros. Same lane set as the former integer exponent/fraction test
 * (exponent 0 with fraction != 0, or exponent 0xFF with fraction != 0), in four instructions. */
static inline __attribute__((always_inline)) __m128 ir_vec_plain_lanes(__m128 v) {
    const __m128 ax = _mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    return _mm_or_ps(_mm_cmpge_ps(ax, _mm_set1_ps(1.17549435e-38f)),
                     _mm_cmpeq_ps(ax, _mm_setzero_ps()));
}
#define IR_VEC_BINARY32_FAST(name, scalar, sse_op)                                              \
    static inline u128 name(u128 a, u128 b) {                                                   \
        const __m128 va = _mm_castsi128_ps(ir_u128_to_vec(a));                                  \
        const __m128 vb = _mm_castsi128_ps(ir_u128_to_vec(b));                                  \
        const __m128 vr = sse_op(va, vb);                                                       \
        const __m128 ok = _mm_and_ps(_mm_and_ps(ir_vec_plain_lanes(va), ir_vec_plain_lanes(vb)),\
                                     ir_vec_plain_lanes(vr));                                   \
        if (__builtin_expect(_mm_movemask_ps(ok) == 0xF, 1))                                    \
            return ir_vec_to_u128(_mm_castps_si128(vr));                                        \
        return scalar(a, b);                                                                    \
    }
IR_VEC_BINARY32_FAST(ir_vec_add32, ir_vec_add32_scalar, _mm_add_ps)
IR_VEC_BINARY32_FAST(ir_vec_sub32, ir_vec_sub32_scalar, _mm_sub_ps)
IR_VEC_BINARY32_FAST(ir_vec_mul32, ir_vec_mul32_scalar, _mm_mul_ps)
#else
static inline u128 ir_vec_add32(u128 a, u128 b) { return ir_vec_add32_scalar(a, b); }
static inline u128 ir_vec_sub32(u128 a, u128 b) { return ir_vec_sub32_scalar(a, b); }
static inline u128 ir_vec_mul32(u128 a, u128 b) { return ir_vec_mul32_scalar(a, b); }
#endif
/* VMAX/VMIN: the result is compared on bits, because the ISA's answer for equal operands is
 * a bit operation (+0 and -0). */
static inline u128 ir_vec_max32(u128 a, u128 b) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        result = ir_put_lane_bits(result, lane,
                                  ir_vec_max_bits(ir_vec_input(a, lane), ir_vec_input(b, lane)));
    }
    return result;
}
static inline u128 ir_vec_min32(u128 a, u128 b) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        result = ir_put_lane_bits(result, lane,
                                  ir_vec_min_bits(ir_vec_input(a, lane), ir_vec_input(b, lane)));
    }
    return result;
}
/* The fused refinement steps: their special cases (an infinity times a zero gives 2.0 or
 * 1.5) are the algorithm's, not the hardware's. */
static inline u128 ir_vec_recip_step_fused32(u128 a, u128 b) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        result = ir_put_lane_bits(result, lane,
                                  ir_recip_step_fused32(ir_lane_bits32(a, lane),
                                                        ir_lane_bits32(b, lane)));
    }
    return result;
}
static inline u128 ir_vec_rsqrt_step_fused32(u128 a, u128 b) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        result = ir_put_lane_bits(result, lane,
                                  ir_rsqrt_step_fused32(ir_lane_bits32(a, lane),
                                                        ir_lane_bits32(b, lane)));
    }
    return result;
}
IR_VEC_COMPARE32(ir_vec_greater32, x > y)
IR_VEC_COMPARE32(ir_vec_greaterequal32, x >= y)
IR_VEC_COMPARE32(ir_vec_equal32, x == y)

/* VPADD: adjacent pairs of each operand's low 64 bits, and nothing above. Each partial sum
 * is an addition in the ASIMD standard environment like any other. */
static inline u128 ir_vec_paired_add_lower32(u128 a, u128 b) {
    u128 result = 0;
    result = ir_put_lane_bits(result, 0, ir_f32_standard_result(ir_vec_input(a, 0) +
                                                                ir_vec_input(a, 1)));
    result = ir_put_lane_bits(result, 1, ir_f32_standard_result(ir_vec_input(b, 0) +
                                                                ir_vec_input(b, 1)));
    return result;
}

/* VCVT between floating point and fixed point, element-wise and saturating. Both directions
 * run in the ASIMD standard environment (see the FP environments note): the operand is
 * flushed on the way in, and the float result is flushed on the way out.
 *
 * The scaling factor is a power of two applied as a float multiply, which is what dynarmic
 * does (`mulps` with 2^-fbits / 2^fbits); `1u << fbits` is undefined for the fbits values a
 * guest can name, so it is built from the exponent field instead. */
static inline float ir_fixed_scale(u32 fbits) {
    return ir_f32((u32)(127 - (s32)fbits) << 23);
}
/* The other direction: 2^fbits, built from the exponent field the way dynarmic builds it (a
 * u32/u64 shift, so it wraps for the fbits values a guest cannot name and stays exact for
 * the ones it can - 0 to 32). */
static inline float ir_fixed_scale_from32(u32 fbits) {
    return ir_f32((u32)(fbits + 127) << 23);
}
static inline double ir_fixed_scale_from64(u32 fbits) {
    const u64 bits = (u64)(fbits + 1023) << 52;
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}
/* 2^-fbits as a double (the exponent field 1023 - fbits, as dynarmic builds it). */
static inline double ir_fixed_scale64(u32 fbits) {
    const u64 bits = (u64)(1023 - (s64)fbits) << 52;
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}
static inline u32 ir_fixed_s32_to_f32(u32 value, u32 fbits) {
    return ir_f32_bits((float)(s32)value * ir_fixed_scale(fbits));
}
static inline u32 ir_fixed_u32_to_f32(u32 value, u32 fbits) {
    return ir_f32_bits((float)value * ir_fixed_scale(fbits));
}
static inline u64 ir_fixed_s32_to_f64(u32 value, u32 fbits) {
    return ir_f64_bits((double)(s32)value * ((fbits == 0) ? 1.0 : ir_fixed_scale64(fbits)));
}
static inline u64 ir_fixed_u32_to_f64(u32 value, u32 fbits) {
    return ir_f64_bits((double)value * ((fbits == 0) ? 1.0 : ir_fixed_scale64(fbits)));
}
/* The vector forms carry the same rounding-mode argument as the scalar ones (all 147 sites in
 * this image are mode 3 as well), so they are the same conversion lane by lane. */
static inline u128 ir_vec_to_signed_fixed32(u128 a, u32 fbits, u32 rounding) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        result = ir_put_lane_bits(
            result, lane, ir_to_fixed_s32(ir_vec_input(a, lane), fbits, rounding));
    }
    return result;
}
static inline u128 ir_vec_to_unsigned_fixed32(u128 a, u32 fbits, u32 rounding) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        result = ir_put_lane_bits(
            result, lane, ir_to_fixed_u32(ir_vec_input(a, lane), fbits, rounding));
    }
    return result;
}
static inline u128 ir_vec_from_signed_fixed32(u128 a, u32 fbits) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        float element = (float)(s32)(u32)(a >> (32 * lane));
        if (fbits != 0) element *= ir_fixed_scale(fbits);
        result = ir_put_lane_bits(result, lane, ir_f32_standard_result(element));
    }
    return result;
}
static inline u128 ir_vec_from_unsigned_fixed32(u128 a, u32 fbits) {
    u128 result = 0;
    for (int lane = 0; lane < 4; lane++) {
        float element = (float)(u32)(a >> (32 * lane));
        if (fbits != 0) element *= ir_fixed_scale(fbits);
        result = ir_put_lane_bits(result, lane, ir_f32_standard_result(element));
    }
    return result;
}

/* ------------------------------------------------------------ vector values as __m128i (E2)
 * The `irv_*` family is the same set of vector helpers with the value typed `__m128i` instead of
 * `u128`. The function emitter uses it under `--vec` (FN_VEC=1): a vector temporary then lives in
 * an xmm register from its producer to its consumer, where a `u128` is a pair of general registers
 * that the SSE helpers had to split and rebuild (movq/punpcklqdq/movhlps) on every call, and that
 * spilled to the stack as two 8-byte halves reloaded as one 16-byte vector. Every helper is
 * bit-identical to its `u128` counterpart: the ones with a cheap exact SSE2 form are native, the
 * rest convert (ir_u128_to_vec / ir_vec_to_u128 are register moves) and call the old helper.
 * The test is a differential of random lanes from a pool of NaN,
 * denormal, infinity, zero and ordinary values) and the opcode fuzzer built with the --vec tables. */
#if defined(W2048_SSE)
typedef __m128i vec128;   /* the C type of a U128 IR value under --vec */
/* GetVector/SetVector of any class. The class is the extension-register number (S 0..31, D 32..63,
 * Q 64..79) and is a constant at every emitted site, so the branches fold away. A Q read is two
 * 8-byte loads and not one 16-byte load on purpose: the guest writes q registers mostly as two d
 * halves (vld1/vldm), and a 16-byte load across two recent 8-byte stores cannot be forwarded
 * (~12 cycles); 8-byte loads forward from either an 8-byte or a 16-byte store. A Q write is one
 * 16-byte store (the later 8-byte d reads forward from it). */
static inline __attribute__((always_inline)) __m128i irv_get(const GuestCtx* c, u32 index) {
    const u8* base = (const u8*)&c->ext[ir_ext_slot(index)];
    if (index >= 64) {
        return _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i*)base),
                                  _mm_loadl_epi64((const __m128i*)(base + 8)));
    }
    if (index >= 32) return _mm_loadl_epi64((const __m128i*)(base + 8 * ((index - 32) & 1)));
    u32 word;
    memcpy(&word, base + 4 * (index & 3), 4);
    return _mm_cvtsi32_si128((int)word);
}
static inline __attribute__((always_inline)) void irv_set(GuestCtx* c, u32 index, __m128i value) {
    u8* base = (u8*)&c->ext[ir_ext_slot(index)];
    if (index >= 64) {
        _mm_store_si128((__m128i*)base, value);
    } else if (index >= 32) {
        _mm_storel_epi64((__m128i*)(base + 8 * ((index - 32) & 1)), value);
    } else {
        const u32 word = (u32)_mm_cvtsi128_si32(value);
        memcpy(base + 4 * (index & 3), &word, 4);
    }
}
static inline __attribute__((always_inline)) __m128i irv_zero(void) { return _mm_setzero_si128(); }
/* Round-trip wrappers around the u128 helpers that have no SSE form here. */
#define IRV_WRAP1(name, old)                                                              \
    static inline __m128i name(__m128i a) { return ir_u128_to_vec(old(ir_vec_to_u128(a))); }
#define IRV_WRAP2(name, old)                                                              \
    static inline __m128i name(__m128i a, __m128i b) {                                    \
        return ir_u128_to_vec(old(ir_vec_to_u128(a), ir_vec_to_u128(b)));                 \
    }
#define IRV_WRAP1_U(name, old)                                                            \
    static inline __m128i name(__m128i a, u32 n) {                                        \
        return ir_u128_to_vec(old(ir_vec_to_u128(a), n));                                 \
    }
#define IRV_WRAP2_U(name, old)                                                            \
    static inline __m128i name(__m128i a, __m128i b, u32 n) {                             \
        return ir_u128_to_vec(old(ir_vec_to_u128(a), ir_vec_to_u128(b), n));              \
    }
static inline __attribute__((always_inline)) __m128i irv_broadcast8(u32 v) {
    return _mm_set1_epi8((char)(u8)v);
}
static inline __attribute__((always_inline)) __m128i irv_broadcast16(u32 v) {
    return _mm_set1_epi16((short)(u16)v);
}
static inline __attribute__((always_inline)) __m128i irv_broadcast32(u32 v) {
    return _mm_set1_epi32((int)v);
}
static inline __attribute__((always_inline)) __m128i irv_broadcast64(u64 v) {
    return _mm_set1_epi64x((long long)v);
}
static inline __attribute__((always_inline)) u32 irv_element32(__m128i v, u32 lane) {
    switch (lane & 3) {
    case 0: return (u32)_mm_cvtsi128_si32(v);
    case 1: return (u32)_mm_cvtsi128_si32(_mm_shuffle_epi32(v, 0x55));
    case 2: return (u32)_mm_cvtsi128_si32(_mm_shuffle_epi32(v, 0xAA));
    default: return (u32)_mm_cvtsi128_si32(_mm_shuffle_epi32(v, 0xFF));
    }
}
static inline __attribute__((always_inline)) __m128i irv_broadcast_element32(__m128i v, u32 lane) {
    switch (lane & 3) {
    case 0: return _mm_shuffle_epi32(v, 0x00);
    case 1: return _mm_shuffle_epi32(v, 0x55);
    case 2: return _mm_shuffle_epi32(v, 0xAA);
    default: return _mm_shuffle_epi32(v, 0xFF);
    }
}
static inline u32 irv_get_element8(__m128i v, u32 lane) {
    return ir_vector_get_element8(ir_vec_to_u128(v), lane);
}
static inline u32 irv_get_element16(__m128i v, u32 lane) {
    return ir_vector_get_element16(ir_vec_to_u128(v), lane);
}
static inline __m128i irv_set_element32(__m128i v, u32 lane, u32 element) {
    return ir_u128_to_vec(ir_vector_set_element32(ir_vec_to_u128(v), lane, element));
}
/* VEXT: position 0 and 64 (the d-register halves swap) are one instruction; the rest convert. */
static inline __m128i irv_extract(__m128i first, __m128i second, u32 position) {
    if (position == 0) return first;
    if (position == 64) {
        return _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(first), _mm_castsi128_pd(second), 1));
    }
    return ir_u128_to_vec(ir_vector_extract(ir_vec_to_u128(first), ir_vec_to_u128(second), position));
}
/* The low 64 bits of (second.lo:first.lo) >> position; position 0..64 is two 64-bit shifts. */
static inline __m128i irv_extract_lower(__m128i first, __m128i second, u32 position) {
    if (position <= 64) {
        const __m128i lo = _mm_srl_epi64(first, _mm_cvtsi32_si128((int)position));
        const __m128i hi = _mm_sll_epi64(second, _mm_cvtsi32_si128((int)(64 - position)));
        return _mm_move_epi64(_mm_or_si128(lo, hi));
    }
    return ir_u128_to_vec(ir_vector_extract_lower(ir_vec_to_u128(first), ir_vec_to_u128(second), position));
}
static inline __m128i irv_transpose32(__m128i first, __m128i second, u32 odd) {
    const __m128 picked = odd ? _mm_shuffle_ps(_mm_castsi128_ps(first), _mm_castsi128_ps(second),
                                               _MM_SHUFFLE(3, 1, 3, 1))
                              : _mm_shuffle_ps(_mm_castsi128_ps(first), _mm_castsi128_ps(second),
                                               _MM_SHUFFLE(2, 0, 2, 0));
    return _mm_shuffle_epi32(_mm_castps_si128(picked), _MM_SHUFFLE(3, 1, 2, 0));
}
IRV_WRAP1(irv_reverse_elements_long32, ir_vector_reverse_elements_long32)
IRV_WRAP1(irv_narrow64, ir_vector_narrow64)
static inline __attribute__((always_inline)) __m128i irv_add32(__m128i a, __m128i b) { return _mm_add_epi32(a, b); }
static inline __attribute__((always_inline)) __m128i irv_sub32(__m128i a, __m128i b) { return _mm_sub_epi32(a, b); }
IRV_WRAP2(irv_multiply32, ir_vector_multiply32)
static inline __attribute__((always_inline)) __m128i irv_equal32(__m128i a, __m128i b) { return _mm_cmpeq_epi32(a, b); }
static inline __attribute__((always_inline)) __m128i irv_greater_s32(__m128i a, __m128i b) { return _mm_cmpgt_epi32(a, b); }
IRV_WRAP2(irv_min_u32, ir_vector_min_u32)
IRV_WRAP2(irv_max_u32, ir_vector_max_u32)
IRV_WRAP1_U(irv_shift_left32, ir_vector_shift_left32)
IRV_WRAP1_U(irv_shift_right32, ir_vector_shift_right32)
IRV_WRAP1_U(irv_shift_asr32, ir_vector_shift_asr32)
IRV_WRAP2(irv_arithmetic_vshift32, ir_vector_arithmetic_vshift32)
/* A shift count of 64 or more gives 0 in both ir_lsl64/ir_lsr64 and the SSE register-count shifts. */
static inline __attribute__((always_inline)) __m128i irv_shift_left64(__m128i a, u32 shift) {
    return _mm_sll_epi64(a, _mm_cvtsi32_si128((int)shift));
}
static inline __attribute__((always_inline)) __m128i irv_shift_right64(__m128i a, u32 shift) {
    return _mm_srl_epi64(a, _mm_cvtsi32_si128((int)shift));
}
/* ---- the float vector ops. Negate and abs are bit operations. */
static inline __attribute__((always_inline)) __m128i irv_vec_neg32(__m128i a) {
    return _mm_xor_si128(a, _mm_set1_epi32((int)0x80000000u));
}
static inline __attribute__((always_inline)) __m128i irv_vec_abs32(__m128i a) {
    return _mm_and_si128(a, _mm_set1_epi32(0x7FFFFFFF));
}
/* add/sub/mul: the fast path of ir_vec_add32 and friends, with no u128 on the way in or out. */
#define IRV_BINARY32_FAST(name, scalar, sse_op)                                                 \
    static inline __attribute__((always_inline)) __m128i name(__m128i a, __m128i b) {           \
        const __m128 va = _mm_castsi128_ps(a);                                                  \
        const __m128 vb = _mm_castsi128_ps(b);                                                  \
        const __m128 vr = sse_op(va, vb);                                                       \
        const __m128 ok = _mm_and_ps(_mm_and_ps(ir_vec_plain_lanes(va), ir_vec_plain_lanes(vb)),\
                                     ir_vec_plain_lanes(vr));                                   \
        if (__builtin_expect(_mm_movemask_ps(ok) == 0xF, 1)) return _mm_castps_si128(vr);       \
        return ir_u128_to_vec(scalar(ir_vec_to_u128(a), ir_vec_to_u128(b)));                    \
    }
IRV_BINARY32_FAST(irv_vec_add32, ir_vec_add32_scalar, _mm_add_ps)
IRV_BINARY32_FAST(irv_vec_sub32, ir_vec_sub32_scalar, _mm_sub_ps)
IRV_BINARY32_FAST(irv_vec_mul32, ir_vec_mul32_scalar, _mm_mul_ps)
/* All-ones in the lanes that are not a non-zero denormal. A comparison flushes denormal inputs, so
 * with none present the plain SSE compare is the answer (NaN lanes compare false in both). */
static inline __attribute__((always_inline)) __m128 ir_vec_nondenormal_lanes(__m128 v) {
    const __m128 ax = _mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    return _mm_or_ps(_mm_or_ps(_mm_cmpge_ps(ax, _mm_set1_ps(1.17549435e-38f)),
                               _mm_cmpeq_ps(ax, _mm_setzero_ps())),
                     _mm_cmpunord_ps(ax, ax));
}
#define IRV_COMPARE32_FAST(name, old, sse_op)                                                   \
    static inline __attribute__((always_inline)) __m128i name(__m128i a, __m128i b) {           \
        const __m128 va = _mm_castsi128_ps(a);                                                  \
        const __m128 vb = _mm_castsi128_ps(b);                                                  \
        const __m128 ok = _mm_and_ps(ir_vec_nondenormal_lanes(va), ir_vec_nondenormal_lanes(vb));\
        if (__builtin_expect(_mm_movemask_ps(ok) == 0xF, 1))                                    \
            return _mm_castps_si128(sse_op(va, vb));                                            \
        return ir_u128_to_vec(old(ir_vec_to_u128(a), ir_vec_to_u128(b)));                       \
    }
IRV_COMPARE32_FAST(irv_vec_greater32, ir_vec_greater32, _mm_cmpgt_ps)
IRV_COMPARE32_FAST(irv_vec_greaterequal32, ir_vec_greaterequal32, _mm_cmpge_ps)
IRV_COMPARE32_FAST(irv_vec_equal32, ir_vec_equal32, _mm_cmpeq_ps)
/* VPADD: lane 0 = a0 + a1, lane 1 = b0 + b1, lanes 2 and 3 zero; fast when the four inputs and the
 * two sums are plain. */
static inline __attribute__((always_inline)) __m128i irv_vec_paired_add_lower32(__m128i a, __m128i b) {
    const __m128 va = _mm_castsi128_ps(a);
    const __m128 vb = _mm_castsi128_ps(b);
    const __m128 t = _mm_unpacklo_ps(va, vb);                 /* a0 b0 a1 b1 */
    const __m128 sum = _mm_add_ps(t, _mm_movehl_ps(t, t));   /* a0+a1 b0+b1 ... */
    const __m128 in_ok = _mm_and_ps(ir_vec_plain_lanes(t), ir_vec_plain_lanes(_mm_movehl_ps(t, t)));
    const __m128 res_ok = ir_vec_plain_lanes(sum);
    if (__builtin_expect((_mm_movemask_ps(in_ok) & 3) == 3 && (_mm_movemask_ps(res_ok) & 3) == 3, 1))
        return _mm_move_epi64(_mm_castps_si128(sum));
    return ir_u128_to_vec(ir_vec_paired_add_lower32(ir_vec_to_u128(a), ir_vec_to_u128(b)));
}
IRV_WRAP2(irv_vec_max32, ir_vec_max32)
IRV_WRAP2(irv_vec_min32, ir_vec_min32)
IRV_WRAP1(irv_vec_recip_estimate32, ir_vec_recip_estimate32)
IRV_WRAP1(irv_vec_rsqrt_estimate32, ir_vec_rsqrt_estimate32)
IRV_WRAP2(irv_vec_recip_step_fused32, ir_vec_recip_step_fused32)
IRV_WRAP2(irv_vec_rsqrt_step_fused32, ir_vec_rsqrt_step_fused32)
static inline __m128i irv_vec_to_signed_fixed32(__m128i a, u32 fbits, u32 rounding) {
    return ir_u128_to_vec(ir_vec_to_signed_fixed32(ir_vec_to_u128(a), fbits, rounding));
}
static inline __m128i irv_vec_to_unsigned_fixed32(__m128i a, u32 fbits, u32 rounding) {
    return ir_u128_to_vec(ir_vec_to_unsigned_fixed32(ir_vec_to_u128(a), fbits, rounding));
}
IRV_WRAP1_U(irv_vec_from_signed_fixed32, ir_vec_from_signed_fixed32)
IRV_WRAP1_U(irv_vec_from_unsigned_fixed32, ir_vec_from_unsigned_fixed32)
#else /* !W2048_SSE: vec128 is u128 and every irv_* is the u128 helper (identity conversions) */
typedef u128 vec128;
static inline vec128 irv_get(const GuestCtx* c, u32 index) { return ir_get_vector(c, index); }
static inline void irv_set(GuestCtx* c, u32 index, vec128 value) { ir_set_vector(c, index, value); }
static inline vec128 irv_zero(void) { return 0; }
static inline vec128 irv_broadcast8(u32 v) { return ir_vector_broadcast8(v); }
static inline vec128 irv_broadcast16(u32 v) { return ir_vector_broadcast16(v); }
static inline vec128 irv_broadcast32(u32 v) { return ir_vector_broadcast32(v); }
static inline vec128 irv_broadcast64(u64 v) { return ir_vector_broadcast64(v); }
static inline u32 irv_element32(vec128 v, u32 lane) { return ir_vector_element32(v, lane); }
static inline vec128 irv_broadcast_element32(vec128 v, u32 lane) {
    return ir_vector_broadcast32(ir_vector_element32(v, lane));
}
static inline u32 irv_get_element8(vec128 v, u32 lane) { return ir_vector_get_element8(v, lane); }
static inline u32 irv_get_element16(vec128 v, u32 lane) { return ir_vector_get_element16(v, lane); }
static inline vec128 irv_set_element32(vec128 v, u32 lane, u32 e) { return ir_vector_set_element32(v, lane, e); }
static inline vec128 irv_extract(vec128 a, vec128 b, u32 p) { return ir_vector_extract(a, b, p); }
static inline vec128 irv_extract_lower(vec128 a, vec128 b, u32 p) { return ir_vector_extract_lower(a, b, p); }
static inline vec128 irv_transpose32(vec128 a, vec128 b, u32 odd) { return ir_vector_transpose32(a, b, odd); }
static inline vec128 irv_reverse_elements_long32(vec128 a) { return ir_vector_reverse_elements_long32(a); }
static inline vec128 irv_narrow64(vec128 a) { return ir_vector_narrow64(a); }
static inline vec128 irv_add32(vec128 a, vec128 b) { return ir_vector_add32(a, b); }
static inline vec128 irv_sub32(vec128 a, vec128 b) { return ir_vector_sub32(a, b); }
static inline vec128 irv_multiply32(vec128 a, vec128 b) { return ir_vector_multiply32(a, b); }
static inline vec128 irv_equal32(vec128 a, vec128 b) { return ir_vector_equal32(a, b); }
static inline vec128 irv_greater_s32(vec128 a, vec128 b) { return ir_vector_greater_s32(a, b); }
static inline vec128 irv_min_u32(vec128 a, vec128 b) { return ir_vector_min_u32(a, b); }
static inline vec128 irv_max_u32(vec128 a, vec128 b) { return ir_vector_max_u32(a, b); }
static inline vec128 irv_shift_left32(vec128 a, u32 n) { return ir_vector_shift_left32(a, n); }
static inline vec128 irv_shift_right32(vec128 a, u32 n) { return ir_vector_shift_right32(a, n); }
static inline vec128 irv_shift_asr32(vec128 a, u32 n) { return ir_vector_shift_asr32(a, n); }
static inline vec128 irv_arithmetic_vshift32(vec128 a, vec128 b) { return ir_vector_arithmetic_vshift32(a, b); }
static inline vec128 irv_shift_left64(vec128 a, u32 n) { return ir_vector_shift_left64(a, n); }
static inline vec128 irv_shift_right64(vec128 a, u32 n) { return ir_vector_shift_right64(a, n); }
static inline vec128 irv_vec_neg32(vec128 a) { return ir_vec_neg32(a); }
static inline vec128 irv_vec_abs32(vec128 a) { return ir_vec_abs32(a); }
static inline vec128 irv_vec_add32(vec128 a, vec128 b) { return ir_vec_add32(a, b); }
static inline vec128 irv_vec_sub32(vec128 a, vec128 b) { return ir_vec_sub32(a, b); }
static inline vec128 irv_vec_mul32(vec128 a, vec128 b) { return ir_vec_mul32(a, b); }
static inline vec128 irv_vec_greater32(vec128 a, vec128 b) { return ir_vec_greater32(a, b); }
static inline vec128 irv_vec_greaterequal32(vec128 a, vec128 b) { return ir_vec_greaterequal32(a, b); }
static inline vec128 irv_vec_equal32(vec128 a, vec128 b) { return ir_vec_equal32(a, b); }
static inline vec128 irv_vec_paired_add_lower32(vec128 a, vec128 b) { return ir_vec_paired_add_lower32(a, b); }
static inline vec128 irv_vec_max32(vec128 a, vec128 b) { return ir_vec_max32(a, b); }
static inline vec128 irv_vec_min32(vec128 a, vec128 b) { return ir_vec_min32(a, b); }
static inline vec128 irv_vec_recip_estimate32(vec128 a) { return ir_vec_recip_estimate32(a); }
static inline vec128 irv_vec_rsqrt_estimate32(vec128 a) { return ir_vec_rsqrt_estimate32(a); }
static inline vec128 irv_vec_recip_step_fused32(vec128 a, vec128 b) { return ir_vec_recip_step_fused32(a, b); }
static inline vec128 irv_vec_rsqrt_step_fused32(vec128 a, vec128 b) { return ir_vec_rsqrt_step_fused32(a, b); }
static inline vec128 irv_vec_to_signed_fixed32(vec128 a, u32 f, u32 r) { return ir_vec_to_signed_fixed32(a, f, r); }
static inline vec128 irv_vec_to_unsigned_fixed32(vec128 a, u32 f, u32 r) { return ir_vec_to_unsigned_fixed32(a, f, r); }
static inline vec128 irv_vec_from_signed_fixed32(vec128 a, u32 f) { return ir_vec_from_signed_fixed32(a, f); }
static inline vec128 irv_vec_from_unsigned_fixed32(vec128 a, u32 f) { return ir_vec_from_unsigned_fixed32(a, f); }
#endif /* W2048_SSE */

/* The trap an opcode with no rule emits. It records the opcode and stops the run, so a
 * gap in the runtime is a log line rather than a wrong answer. */
/* The guest executed something that raises a CPU exception. Without exception vectors
 * there is nothing to deliver it to, so it stops the run with a precise reason. */
static inline void ir_guest_exception(GuestCtx* c, u64 code) {
    if (!c->faulted) {
        c->faulted = 1;
        snprintf(c->fault, sizeof c->fault, "guest exception %llu (in %s)",
                 (unsigned long long)code, c->last_block ? c->last_block : "?");
    }
}

static inline void ir_unimplemented(GuestCtx* c, const char* opcode) {
    if (!c->faulted) {
        c->faulted = 1;
        snprintf(c->fault, sizeof c->fault, "IR opcode not implemented: %s (in %s)", opcode,
                 c->last_block ? c->last_block : "?");
    }
}

#endif /* GUEST_H */
