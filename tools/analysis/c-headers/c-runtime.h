// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* Include list for the "C runtime" translation unit that
 * tools/analysis/c_runtime_headers_to_ghidra.sh feeds to Ghidra.
 *
 * The SDK suite (vita_headers_to_ghidra.sh, in the private companion) covers the psp2 API, but
 * the game also imports plain C library calls -- printf, malloc, memcpy, the
 * float math functions, time -- which only the toolchain's newlib headers
 * declare. This list is deliberately a curated set rather than every header in
 * the sysroot: each addition costs parse time and adds types nobody asked for.
 *
 * Preprocessed with the real target preprocessor (arm-vita-eabi-gcc), so these
 * are the actual newlib headers, not host glibc shadows.
 */
#ifndef _VITA_GHIDRA_C_RUNTIME_TU_H_
#define _VITA_GHIDRA_C_RUNTIME_TU_H_

/* libc core */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <time.h>
#include <ctype.h>
#include <errno.h>
#include <assert.h>
#include <setjmp.h>
#include <signal.h>
#include <locale.h>
#include <wchar.h>
#include <wctype.h>
#include <malloc.h>
#include <alloca.h>
#include <stdint.h>
#include <stddef.h>
#include <inttypes.h>
#include <limits.h>
#include <float.h>
#include <stdarg.h>
#include <stdbool.h>
#include <fenv.h>
/* <complex.h> is deliberately absent: CParser has no _Complex support, and none
 * of the game's imports are complex-number entry points. */

/* file, filesystem and process entry points */
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <utime.h>

/* threads and synchronisation (newlib has no sys/mman.h on this sysroot) */
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>

/* networking (the title talks to PSN) */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/* Sony's own libc/libm internals plus the C++/libgcc runtime ABI. */
#include <vita-runtime.h>

#endif
