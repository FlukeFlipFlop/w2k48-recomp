// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* src/overlays/overlays.c - the overlay table: names, block counts and counters.
 *
 * An overlay reaches the runtime through the *linker*, not through this table: it defines
 * `guest_fn_<entry>` strong, which replaces the weak mechanical function of the same name
 * (`W2048_OVERLAY` in overlays.h). What is here is what a reader and a bisect need - which entry
 * addresses are overlays, what to call them, how many blocks they have, and how often each one ran
 * or handed back to the mechanical code. The dispatcher prints it under `W2048_TRACE_FN=1`.
 *
 * Every `overlay_fn_<entry>` in `src/overlays/*.c` has a row here. A row for a function that
 * does not exist is a link error only indirectly (the strong definition is what the link needed);
 * a function with no row still works but has no counters, so the row is the convention, and a
 * registered overlay that never ran shows as a zero instead of being invisible.
 *
 * Overlays that live in the private companion repository (a build with PRIVATE_DIR) register their
 * rows in a second table, `guest_overlays_private[]`, defined strong by the companion's
 * overlays/private_table.c; here it is an empty weak default.
 */
#include "guest.h"
#include "overlays.h"

u64 guest_overlay_calls;
u64 guest_overlay_delegated;

/* Weak defaults: no private overlays. A PRIVATE_DIR build links a strong definition of both. */
GuestOverlayEntry* guest_overlays_private __attribute__((weak)) = NULL; /* a pointer, not an array: a 1-element weak array lets the compiler drop every index above 0 */
/* not const: a const weak definition is folded to 0 by the compiler in this unit, hiding the strong one */
unsigned guest_overlay_private_count __attribute__((weak)) = 0;

GuestOverlayEntry guest_overlays[] = {
    {0x812f2d28u, "mesh stream append", 12, 0, 0},
};

const unsigned guest_overlay_count = sizeof guest_overlays / sizeof guest_overlays[0];

GuestOverlayEntry* overlay_entry(u32 entry_pc) {
    for (unsigned i = 0; i < guest_overlay_count; i++) {
        if (guest_overlays[i].entry_pc == entry_pc) {
            return &guest_overlays[i];
        }
    }
    for (unsigned i = 0; i < guest_overlay_private_count; i++) {
        if (guest_overlays_private[i].entry_pc == entry_pc) {
            return &guest_overlays_private[i];
        }
    }
    return NULL;
}
