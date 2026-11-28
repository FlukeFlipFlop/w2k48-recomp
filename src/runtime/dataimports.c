// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Variable (data) imports: the loader's other half.
 *
 * A function import is a stub the runtime intercepts. A *variable* import is different: the
 * guest reads the slot as a value - `_Ctype` is a `const short *`, `_Stdout` is a `FILE *`, a
 * C++ vtable import is the vtable itself - so the loader's job is to put a *usable address* in
 * the slot before any of the guest's code runs.
 *
 * This is not a detail. The eboot imports nine variables, and with their slots left holding
 * the module format's unresolved records, the game read a table of library records as if it
 * were the ctype table: characters it should not have touched compared equal and were
 * rewritten, which showed up as impossible resource paths (`app0:P/P2/data.p/ar/`) and as
 * nonsense printed where an exception message belonged. The tables below are the ones the
 * guest actually reads:
 *
 *   _Ctype, _Tolotab, _Touptab   by the SDK's own ctype.h: `const short *` to a 256-entry
 *                                table. The class bits are the SDK's (_CTYPE_*), so a guest
 *                                testing `table[c] & _LO` gets the right answer;
 *   _Stdin, _Stdout, _Stderr     FILE objects. Printing goes to the runtime's own output, so
 *                                what the guest needs is a valid, distinct, non-null address;
 *   _ZTVSt11logic_error, ...     C++ vtables for the standard exception classes. Their layout
 *                                is fixed by the C++ ABI: offset-to-top, typeinfo, then the
 *                                virtual functions. A call through one means the game threw an
 *                                exception, which this runtime does not support yet, so the
 *                                entries point at the runtime's "invalid address" sentinel:
 *                                the call stops the run with a *named* reason instead of
 *                                jumping into whatever happened to be there.
 */
#include <stdio.h>
#include <string.h>

#include "hle.h"
#include "memory.h"

/* Where the resolved variables live: above the GXM objects, outside every other region this
 * runtime owns. */
#define DATA_IMPORT_BASE 0xA5000000u
#define DATA_IMPORT_SIZE 0x00010000u
#define FILE_OBJECT_SIZE 64

/* The SDK's class bits (target/include/ctype.h), which the guest's own tests use. */
#define CTYPE_XB 0x400u      /* extra blank: locale-dependent, 0 in the C locale */
#define CTYPE_XA 0x200u      /* extra alphabetic: locale-dependent, 0 in the C locale */
#define CTYPE_XS 0x100u      /* extra space: locale-dependent, 0 in the C locale */
#define CTYPE_BB 0x080u      /* control: BEL, BS, ... */
#define CTYPE_CN 0x040u      /* control: CR, FF, HT, NL, VT */
#define CTYPE_DI 0x020u      /* '0'-'9' */
#define CTYPE_LO 0x010u      /* 'a'-'z' */
#define CTYPE_PU 0x008u      /* punctuation */
#define CTYPE_SP 0x004u      /* ' ' */
#define CTYPE_UP 0x002u      /* 'A'-'Z' */
#define CTYPE_XD 0x001u      /* '0'-'9', 'A'-'F', 'a'-'f' */

static u8* memory;
static u32 next_data = DATA_IMPORT_BASE;
static u32 resolved_count;
static u32 table_address;
static u32 lower_address;
static u32 upper_address;
static u32 file_object[3];

static u32 data_alloc(u32 size) {
    const u32 aligned = (size + 15u) & ~15u;
    if (memory == NULL || next_data + aligned > DATA_IMPORT_BASE + DATA_IMPORT_SIZE) {
        return 0;
    }
    const u32 address = next_data;
    next_data += aligned;
    memset(memory + address, 0, aligned);
    return address;
}

static void store16(u32 address, u32 value) {
    const u16 narrowed = (u16)value;
    memcpy(memory + address, &narrowed, sizeof narrowed);
}

static void store32(u32 address, u32 value) {
    memcpy(memory + address, &value, sizeof value);
}

/* The class of one character, as the C locale defines it. The guest uses these two ways: to
 * compare classes (a locale-aware character match, which is why two different characters with
 * the same class compare equal) and to test bits (`table[c] & _DI`). */
static u32 ctype_class(int character) {
    u32 bits = 0;
    if (character >= 0x00 && character <= 0x08) {
        bits |= CTYPE_BB;
    }
    if (character >= 0x09 && character <= 0x0D) {
        bits |= CTYPE_CN;
    }
    if (character >= 0x0E && character <= 0x1F) {
        bits |= CTYPE_BB;
    }
    if (character == 0x7F) {
        bits |= CTYPE_BB;
    }
    if (character == ' ') {
        bits |= CTYPE_SP;
    }
    if (character >= '0' && character <= '9') {
        bits |= CTYPE_DI | CTYPE_XD;
    }
    if (character >= 'A' && character <= 'Z') {
        bits |= CTYPE_UP;
    }
    if (character >= 'a' && character <= 'z') {
        bits |= CTYPE_LO;
    }
    if ((character >= 'A' && character <= 'F') || (character >= 'a' && character <= 'f')) {
        bits |= CTYPE_XD;
    }
    if (character > ' ' && character < 0x7F && (bits & (CTYPE_DI | CTYPE_LO | CTYPE_UP)) == 0) {
        bits |= CTYPE_PU;
    }
    return bits;
}

static u32 build_ctype_table(void) {
    const u32 table = data_alloc(256 * 2);
    for (int character = 0; character < 256; character++) {
        store16(table + (u32)character * 2, ctype_class(character));
    }
    return table;
}

static u32 build_case_table(int to_upper) {
    const u32 table = data_alloc(256 * 2);
    for (int character = 0; character < 256; character++) {
        int mapped = character;
        if (to_upper && character >= 'a' && character <= 'z') {
            mapped = character - 32;
        } else if (!to_upper && character >= 'A' && character <= 'Z') {
            mapped = character + 32;
        }
        store16(table + (u32)character * 2, (u32)mapped);
    }
    return table;
}

/* A FILE object the guest can hold and pass around. The runtime's own printing goes to its
 * output regardless of the stream, so what the object needs to be is valid, distinct and
 * non-null. */
static u32 build_file_object(int descriptor) {
    const u32 object = data_alloc(FILE_OBJECT_SIZE);
    store32(object, 0x454C4946u);           /* 'FILE' */
    store32(object + 4, (u32)descriptor);
    return object;
}

/* A vtable whose function entries all point at the runtime's invalid-address sentinel, so that
 * a virtual call on a standard exception stops the run with a named reason. */
static u32 build_vtable(void) {
    const u32 vtable = data_alloc(64);
    store32(vtable + 0, 0);                 /* offset to top */
    store32(vtable + 4, 0);                 /* typeinfo */
    for (u32 entry = 8; entry < 64; entry += 4) {
        store32(vtable + entry, 0xFFFFFFF0u);
    }
    return vtable;
}

void hle_data_imports_init(u8* guest_memory) {
    memory = guest_memory;
    next_data = DATA_IMPORT_BASE;
    resolved_count = 0;
    table_address = build_ctype_table();
    lower_address = build_case_table(0);
    upper_address = build_case_table(1);
    file_object[0] = build_file_object(0);
    file_object[1] = build_file_object(1);
    file_object[2] = build_file_object(2);
}

static int name_is(const char* name, const char* wanted) {
    return name != NULL && strcmp(name, wanted) == 0;
}

/* The value the guest should find in a variable import's slot: an address it can use. 0 means
 * this runtime has nothing to put there, which the caller reports rather than guesses at. */
u32 hle_data_import_value(const char* name) {
    if (name_is(name, "_Ctype")) {
        return table_address;
    }
    if (name_is(name, "_Tolotab")) {
        return lower_address;
    }
    if (name_is(name, "_Touptab")) {
        return upper_address;
    }
    if (name_is(name, "_Stdin")) {
        return file_object[0];
    }
    if (name_is(name, "_Stdout")) {
        return file_object[1];
    }
    if (name_is(name, "_Stderr")) {
        return file_object[2];
    }
    if (name != NULL && strncmp(name, "_ZTV", 4) == 0) {
        return build_vtable();
    }
    return 0;
}

u32 hle_data_import_resolve(u32 slot_address, const char* library, const char* name) {
    const u32 value = hle_data_import_value(name);
    if (value == 0) {
        fprintf(stderr, "hle: no value for the imported variable %s::%s (slot 0x%08x)\\n",
                library != NULL ? library : "?", name != NULL ? name : "?", slot_address);
        return 0;
    }
    store32(slot_address, value);
    resolved_count++;
    return value;
}

/* The other half of a variable import, and the one that is easy to miss: the image also
 * contains *literals* that name the import - a pointer to the slot, put there by the compiler
 * for code that caches the address. On the console the loader rewrites those literals to the
 * resolved address (a variable relocation); without that step the guest reads the slot's
 * *address* and uses it as the table, so it indexes memory that happens to hold something
 * else. That was this project's "impossible resource paths" bug: the game's locale-aware
 * character classifier compared against a table of library records, so characters it should
 * not have touched were rewritten.
 *
 * Only the loaded image is scanned, and only for the exact slot address: those addresses are
 * unique to the import tables, so a match is a reference to this import and nothing else. The
 * count is reported, because a wildly different number would mean that assumption is wrong. */
u32 hle_data_import_patch_literals(u32 low, u32 high, u32 slot, u32 value) {
    if (memory == NULL || slot == 0 || value == 0) {
        return 0;
    }
    u32 patches = 0;
    for (u32 address = low; address + 4 <= high; address += 4) {
        u32 found;
        memcpy(&found, memory + address, sizeof found);
        if (found == slot) {
            store32(address, value);
            patches++;
        }
    }
    return patches;
}

void hle_data_imports_report(FILE* out) {
    if (resolved_count != 0) {
        fprintf(out, "data imports    : %u variables resolved (ctype tables, stdio, vtables)\n",
                resolved_count);
    }
}
