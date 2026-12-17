/*
 * Explicit-context replacements for CSPICE's GF callback registry (zzadsave_c.c),
 * GF SIGINT interrupt status (zzgfsavh_c.c), SIGINT handler (gfinth_c.c),
 * GF progress display (zzgfdsps.c), and per-context command-line storage (zzgetcml_c.c).
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "SpiceUsr.h"
#include "SpiceZad.h"
#include "spice_ctx.h"
#include "spice_ctx_internal.h"

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(SPICE_N_PASSED_IN_FUNC <= 8, "SpiceContext::gf_funcs array too small");
#endif

#ifdef _WIN32
static SRWLOCK g_sigint_lock = SRWLOCK_INIT;
#define LOCK_SIGINT()   AcquireSRWLockExclusive(&g_sigint_lock)
#define UNLOCK_SIGINT() ReleaseSRWLockExclusive(&g_sigint_lock)
#else
static pthread_mutex_t g_sigint_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK_SIGINT()   pthread_mutex_lock(&g_sigint_lock)
#define UNLOCK_SIGINT() pthread_mutex_unlock(&g_sigint_lock)
#endif

/* Process-wide monotonic SIGINT generation counter (async-signal-safe).
 * Each SpiceContext tracks its own acknowledged generation (`ctx->gf_sigint_ack`),
 * so `spice_gfclrh(ctx)` clears only `ctx` without erasing pending interrupts
 * observed by other contexts. */
#if defined(_MSC_VER) && !defined(__clang__)
static volatile LONG64 g_gf_sigint_gen = 0;
static inline uint64_t sig_gen_load(void) {
    return (uint64_t)InterlockedCompareExchange64(&g_gf_sigint_gen, 0, 0);
}
static inline void sig_gen_bump(void) {
    (void)InterlockedIncrement64(&g_gf_sigint_gen);
}
#else
#include <stdatomic.h>
#if ATOMIC_LLONG_LOCK_FREE == 2
static _Atomic uint64_t g_gf_sigint_gen = 0;
static inline uint64_t sig_gen_load(void) {
    return atomic_load_explicit(&g_gf_sigint_gen, memory_order_acquire);
}
static inline void sig_gen_bump(void) {
    (void)atomic_fetch_add_explicit(&g_gf_sigint_gen, 1u, memory_order_release);
}
#elif ATOMIC_INT_LOCK_FREE == 2
static _Atomic unsigned int g_gf_sigint_gen = 0;
static inline uint64_t sig_gen_load(void) {
    return (uint64_t)atomic_load_explicit(&g_gf_sigint_gen, memory_order_acquire);
}
static inline void sig_gen_bump(void) {
    (void)atomic_fetch_add_explicit(&g_gf_sigint_gen, 1u, memory_order_release);
}
#else
#error "spice-ctx requires lock-free C11 atomics for async-signal-safe SIGINT handling"
#endif
#endif

static int g_sigint_refcount = 0;
#ifdef _WIN32
static BOOL WINAPI sctx_gf_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT) {
        sig_gen_bump();
        return TRUE;
    }
    return FALSE;
}
#else
static struct sigaction g_saved_sigaction;

static void sctx_gf_sigint_handler(int sigcode) {
    if (sigcode == SIGINT) {
        sig_gen_bump();
    }
}
#endif

uint64_t sctx_gf_sigint_gen(void) {
    return sig_gen_load();
}

int sctx_gf_sigint_acquire(void) {
    LOCK_SIGINT();
    if (g_sigint_refcount == 0) {
#ifdef _WIN32
        if (!SetConsoleCtrlHandler(sctx_gf_ctrl_handler, TRUE)) {
            UNLOCK_SIGINT();
            return -1;
        }
#else
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = sctx_gf_sigint_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        if (sigaction(SIGINT, &sa, &g_saved_sigaction) != 0) {
            UNLOCK_SIGINT();
            return -1;
        }
#endif
    }
    g_sigint_refcount++;
    UNLOCK_SIGINT();
    return 0;
}

int sctx_gf_sigint_release(void) {
    LOCK_SIGINT();
    if (g_sigint_refcount <= 0) {
        UNLOCK_SIGINT();
        return 0;
    }
    g_sigint_refcount--;
    int rc = 0;
    if (g_sigint_refcount == 0) {
#ifdef _WIN32
        if (!SetConsoleCtrlHandler(sctx_gf_ctrl_handler, FALSE)) {
            rc = -1;
        }
#else
        if (sigaction(SIGINT, &g_saved_sigaction, NULL) != 0) {
            rc = -1;
        }
        memset(&g_saved_sigaction, 0, sizeof(g_saved_sigaction));
#endif
    }
    UNLOCK_SIGINT();
    return rc;
}

void sctx_zzgfsavh_c(SpiceContext *ctx, SpiceBoolean status) {
    uint64_t gen = sig_gen_load();
    if (status) {
        ctx->gf_sigint_ack = gen - 1u;
    } else {
        ctx->gf_sigint_ack = gen;
    }
}

SpiceBoolean sctx_zzgfgeth_c(SpiceContext *ctx) {
    return (sig_gen_load() != ctx->gf_sigint_ack) ? SPICETRUE : SPICEFALSE;
}

SPICE_CTX_API void spice_gfinth(SpiceContext *ctx, int sigcode) {
    if (sigcode == SIGINT) {
        sig_gen_bump();
    } else if (ctx) {
        spice_chkin(ctx, "spice_gfinth");
        spice_setmsg(ctx, "A signal other than SIGINT was received. The signal code was #.");
        spice_errint(ctx, "#", (SpiceInt)sigcode);
        spice_sigerr(ctx, "SPICE(INVALIDSIGNAL)");
        spice_chkout(ctx, "spice_gfinth");
    }
}

void sctx_zzadsave_c(SpiceContext *ctx, SpicePassedInFunc funcID, void *funcPtr) {
    spice_chkin(ctx, "zzadsave_c");
    if ((int)funcID < 0 || (int)funcID >= SPICE_N_PASSED_IN_FUNC) {
        spice_setmsg(ctx, "Input function ID was #; valid range is 0:#. "
                          "Function ID doesn't correspond to a known "
                          "passed-in function argument.");
        spice_errint(ctx, "#", (SpiceInt)funcID);
        spice_errint(ctx, "#", (SpiceInt)(SPICE_N_PASSED_IN_FUNC - 1));
        spice_sigerr(ctx, "SPICE(VALUEOUTOFRANGE)");
        spice_chkout(ctx, "zzadsave_c");
        return;
    }
    if (ctx->gf_search_depth > 0) {
        spice_setmsg(ctx, "Nested GF searches on the same context are not supported.");
        spice_sigerr(ctx, "SPICE(RECURSIVECALL)");
        spice_chkout(ctx, "zzadsave_c");
        return;
    }
    ctx->gf_funcs.fn[(int)funcID] = funcPtr;
    spice_chkout(ctx, "zzadsave_c");
}

void *sctx_zzadget_c(SpiceContext *ctx, SpicePassedInFunc funcID) {
    spice_chkin(ctx, "zzadget_c");
    if ((int)funcID < 0 || (int)funcID >= SPICE_N_PASSED_IN_FUNC) {
        spice_setmsg(ctx, "Input function ID was #; valid range is 0:#. "
                          "Function ID doesn't correspond to a known "
                          "passed-in function argument.");
        spice_errint(ctx, "#", (SpiceInt)funcID);
        spice_errint(ctx, "#", (SpiceInt)(SPICE_N_PASSED_IN_FUNC - 1));
        spice_sigerr(ctx, "SPICE(VALUEOUTOFRANGE)");
        spice_chkout(ctx, "zzadget_c");
        return NULL;
    }
    void *fn = ctx->gf_funcs.fn[(int)funcID];
    spice_chkout(ctx, "zzadget_c");
    return fn;
}

/* Match stock CSPICE zzgfdsps.c: print progress string using backspaces
 * instead of Fortran's ANSI terminal escape codes. */
int sctx_zzgfdsps_(SpiceContext *ctx, integer *nlead, char *string, char *fmt,
                   integer *ntrail, ftnlen string_len, ftnlen fmt_len) {
    (void)ctx;
    (void)fmt;
    (void)fmt_len;
    integer nl = nlead ? *nlead : 0;
    integer nt = ntrail ? *ntrail : 0;
    ftnlen outlen = string_len > 0 ? string_len : 0;
    while (outlen > 0 && string[outlen - 1] == ' ') outlen--;

    for (integer i = 0; i < nl; i++) {
        fputc('\n', stdout);
    }
    if (outlen > 0) {
        (void)fwrite(string, 1, (size_t)outlen, stdout);
    }
    (void)fflush(stdout);
    for (ftnlen i = 0; i < outlen; i++) {
        fputc('\b', stdout);
    }
    for (integer i = 0; i < nt; i++) {
        fputc('\n', stdout);
    }
    return 0;
}

/* Per-context command-line storage (replaces static globals in zzgetcml_c.c). */
void sctx_zzgetcml_c(SpiceContext *ctx, SpiceInt *argc, SpiceChar ***argv, SpiceBoolean init) {
    spice_chkin(ctx, "zzgetcml_c");

    if (!argc || !argv) {
        spice_setmsg(ctx, "Null argc or argv pointer passed to zzgetcml_c.");
        spice_sigerr(ctx, "SPICE(NULLPOINTER)");
        spice_chkout(ctx, "zzgetcml_c");
        return;
    }

    if (!ctx->cml_set && init) {
        SpiceInt n = *argc;
        if (n < 0) {
            spice_setmsg(ctx, "Argument count must be non-negative; was #.");
            spice_errint(ctx, "#", n);
            spice_sigerr(ctx, "SPICE(INVALIDCOUNT)");
            spice_chkout(ctx, "zzgetcml_c");
            return;
        }
        char **copy = NULL;
        if (n > 0) {
            if (!(*argv)) {
                spice_setmsg(ctx, "Null argv array with positive argc.");
                spice_sigerr(ctx, "SPICE(NULLPOINTER)");
                spice_chkout(ctx, "zzgetcml_c");
                return;
            }
            for (SpiceInt i = 0; i < n; i++) {
                if (!(*argv)[i]) {
                    spice_setmsg(ctx, "Null string element in argv at index #.");
                    spice_errint(ctx, "#", i);
                    spice_sigerr(ctx, "SPICE(NULLPOINTER)");
                    spice_chkout(ctx, "zzgetcml_c");
                    return;
                }
            }
            copy = (char **)calloc((size_t)n, sizeof(char *));
            if (!copy) {
                spice_setmsg(ctx, "Malloc failed to allocate space for a SpiceChar* array of length #.");
                spice_errint(ctx, "#", n);
                spice_sigerr(ctx, "SPICE(MALLOCFAILED)");
                spice_chkout(ctx, "zzgetcml_c");
                return;
            }
            for (SpiceInt i = 0; i < n; i++) {
                size_t len = strlen((*argv)[i]);
                copy[i] = (char *)malloc(len + 1);
                if (!copy[i]) {
                    for (SpiceInt j = 0; j < i; j++) free(copy[j]);
                    free(copy);
                    spice_setmsg(ctx, "Malloc failed to allocate space for a SpiceChar array of length #.");
                    spice_errint(ctx, "#", (SpiceInt)(len + 1));
                    spice_sigerr(ctx, "SPICE(MALLOCFAILED)");
                    spice_chkout(ctx, "zzgetcml_c");
                    return;
                }
                memcpy(copy[i], (*argv)[i], len + 1);
            }
        }
        ctx->cml_argc = (int)n;
        ctx->cml_argv = copy;
        ctx->cml_set = 1;
    } else if (!ctx->cml_set && !init) {
        spice_setmsg(ctx, "spice_getcml called without spice_putcml initialization");
        spice_sigerr(ctx, "SPICE(PUTCMLNOTCALLED)");
    } else if (ctx->cml_set && init) {
        spice_setmsg(ctx, "Illegal attempt to reinitialize with spice_putcml");
        spice_sigerr(ctx, "SPICE(PUTCMLCALLEDTWICE)");
    } else {
        *argc = (SpiceInt)ctx->cml_argc;
        *argv = (SpiceChar **)ctx->cml_argv;
    }

    spice_chkout(ctx, "zzgetcml_c");
}
