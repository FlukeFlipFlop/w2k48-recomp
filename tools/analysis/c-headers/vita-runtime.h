// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Hand-written declarations for imports no public header covers.
 *
 * Two groups, both deliberately separated from the generated suites:
 *
 *  1. The C++ / libgcc runtime ABI (`__cxa_*`, `__aeabi_*`, `__sce_aeabi_*`) and
 *     the mangled libstdc++ helpers the compiler's static-initialisation code
 *     calls. These cannot come from any header: CParser parses C, so C++
 *     classes are out of reach, but their *mangled* names are legal C
 *     identifiers, so they can be declared directly. Signatures follow the
 *     Itanium C++ ABI / ARM EABI and are cross-checked against Vita3K's own
 *     exports where it implements them (e.g. `__cxa_set_dso_handle_main`).
 *
 *  2. Sony's libc/libm internals (`_Stod`, `_Log`, ...), which are the
 *     un-prefixed entry points of the standard routines: `vita-headers/db/360/
 *     SceLibc.yml` lists the whole family (`_Log`, `_FLog`, `_LLog`, `_Sin`,
 *     `_FSin`, `_LSin`, `_Dtest`, `_FDtest`, `_LDtest`, ...), which fixes the
 *     convention at no prefix = double, `F` = float, `L` = long double. The
 *     signatures below are the newlib `strtod`/`strtoll`/`strtoul`/`_dtest`
 *     shapes with that naming applied; they are INFERRED, not recovered, so
 *     treat them as a hypothesis to confirm against the real `libc.suprx` /
 *     `libm.suprx` code if a call site ever looks wrong.
 */
#ifndef _VITA_GHIDRA_RUNTIME_H_
#define _VITA_GHIDRA_RUNTIME_H_

/* ---- C++ / libgcc runtime ABI ------------------------------------------- */

void __cxa_set_dso_handle_main(void *dso);
int __cxa_atexit(void (*func)(void *), void *arg, void *dso_handle);
int __cxa_guard_acquire(long long *guard);
void __cxa_guard_release(long long *guard);
int __aeabi_atexit(void *object, void (*destructor)(void *), void *dso_handle);
int __sce_aeabi_idiv0(void);
int __sce_aeabi_ldiv0(void);

/* libstdc++ out-of-line helpers. The mangled names are the ABI, and every one
 * of them takes `this` in r0; the class layouts are private to libstdc++, so
 * `this` stays a void pointer. */
void _ZNKSt12_String_base5_XlenEv(void *self);
void _ZNKSt12_String_base5_XranEv(void *self);
void _ZNKSt9exception6_RaiseEv(void *self);
void _ZNSt9exceptionC2Ev(void *self);
void _ZNSt12length_errorD1Ev(void *self);
void _ZNSt12out_of_rangeD1Ev(void *self);
void _ZNSt6_WinitC1Ev(void *self);
void _ZNSt6_WinitD1Ev(void *self);
void _ZNSt8ios_base4InitC1Ev(void *self);
void _ZNSt8ios_base4InitD1Ev(void *self);

/* ---- Sony libc / libm internals (signatures inferred, see header) ------- */

double _Stod(const char *nptr, char **endptr);
long long _Stoll(const char *nptr, char **endptr, int base);
unsigned long _Stoul(const char *nptr, char **endptr, int base);

double _Log(double x);
float _FLog(float x);
float _FSin(float x);
int _FDtest(float *value);

#endif
