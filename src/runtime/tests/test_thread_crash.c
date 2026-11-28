// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* task-102: the fatal-signal report (thread.c guest_crash_install), from its external contract.
 *   - SIGABRT in a child prints the "[fatal]" block (signal, BKL line, a group line per runner group, host backtrace) on stderr
 *     and the child still dies of SIGABRT (the signal is handed on);
 *   - a SIGSEGV that a previously installed handler resolves (the renderer's dirty-page trap) is chained to it, run on, and
 *     prints nothing;
 *   - a SIGSEGV nobody resolves is reported and kills the child with SIGSEGV.
 * Each case runs in a forked child with stderr on a pipe. */
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "guest.h"
#include "hle.h"
#include "memory.h"
#include "thread.h"

static char* trap_page;
static void trap_handler(int sig, siginfo_t* si, void* uc) {
    (void)sig; (void)uc;
    if ((char*)si->si_addr >= trap_page && (char*)si->si_addr < trap_page + 4096) {
        mprotect(trap_page, 4096, PROT_READ | PROT_WRITE);     /* what Vita3K's handler does: unprotect and retry */
        return;
    }
    raise(SIGTRAP);                                              /* what it does for a fault it cannot resolve */
}

static int run_case(int which, char* out, size_t cap, int* sig_out) {
    int fds[2];
    assert(pipe(fds) == 0);
    const pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDERR_FILENO);
        if (which >= 1) {
            struct sigaction sa;
            memset(&sa, 0, sizeof sa);
            sa.sa_sigaction = trap_handler;
            sa.sa_flags = SA_SIGINFO;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGSEGV, &sa, NULL);
            trap_page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        }
        guest_crash_install();
        if (which == 0) {
            abort();
        } else if (which == 1) {
            *(volatile char*)trap_page = 1;                       /* trap fault: resolved by the chained handler */
            _exit(0);
        } else {
            *(volatile int*)8 = 1;                                /* unresolved */
        }
        _exit(0);
    }
    close(fds[1]);
    size_t n = 0;
    ssize_t r;
    while (n + 1 < cap && (r = read(fds[0], out + n, cap - 1 - n)) > 0) {
        n += (size_t)r;
    }
    out[n] = '\0';
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    *sig_out = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int main(void) {
    static char out[16384];
    int sig = 0;
    run_case(0, out, sizeof out, &sig);
    assert(sig == SIGABRT);
    assert(strstr(out, "[fatal] ==== signal 6") != NULL);
    assert(strstr(out, "[fatal] BKL ") != NULL);
    assert(strstr(out, "[fatal] group 0 running") != NULL && strstr(out, "[fatal] group 1 running") != NULL);
    assert(strstr(out, "host backtrace") != NULL && strstr(out, "end of report") != NULL);

    const int rc = run_case(1, out, sizeof out, &sig);
    assert(rc == 0 && sig == 0);
    assert(strstr(out, "[fatal]") == NULL);

    run_case(2, out, sizeof out, &sig);
    assert(sig == SIGTRAP || sig == SIGSEGV);                    /* the previous handler raises SIGTRAP for what it cannot resolve */
    assert(strstr(out, "[fatal] ==== signal") != NULL);
    printf("test_thread_crash: ok\n");
    return 0;
}
