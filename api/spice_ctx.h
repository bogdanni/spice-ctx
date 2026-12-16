#ifndef SPICE_CTX_H
#define SPICE_CTX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#  if defined(SPICE_CTX_SHARED)
#    if defined(SPICE_CTX_BUILDING)
#      define SPICE_CTX_API __declspec(dllexport)
#    else
#      define SPICE_CTX_API __declspec(dllimport)
#    endif
#  else
#    define SPICE_CTX_API
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define SPICE_CTX_API __attribute__((visibility("default")))
#else
#  define SPICE_CTX_API
#endif

/* Opaque, self-contained SPICE state (loaded kernels, kernel pool, error state,
 * GF callback table, and internal caches). A SpiceContext is not bound to any
 * OS thread: it may be created on one thread, passed or migrated across threads
 * (including virtual threads / goroutines / async tasks) with external
 * synchronization, or cloned into independent instances for lock-free parallel
 * execution. */
typedef struct SpiceContext SpiceContext;

/* NAIF SPICE data types, structures, and constants */
#include "SpiceZpl.h"
#include "SpiceZdf.h"
#include "SpiceErr.h"
#include "SpiceEK.h"
#include "SpiceFrm.h"
#include "SpiceCel.h"
#include "SpiceCK.h"
#include "SpiceSCLK.h"
#include "SpiceSPK.h"
#include "SpiceGF.h"
#include "SpiceOccult.h"
#include "SpiceDAS.h"
#include "SpiceDLA.h"
#include "SpiceDSK.h"
#include "SpiceDtl.h"
#include "SpiceSrf.h"
#include "SpiceOsc.h"

/* =========================================================================
 * Context lifecycle
 *
 * - spice_ctx_new(): allocates a fresh context initialized with nonfatal error
 *   action "RETURN" and quiet error device "NULL" (tracing enabled by default;
 *   call spice_trcoff(ctx) to disable tracing and skip chkin/chkout overhead,
 *   which clones inherit). Returns NULL on allocation failure.
 * - spice_ctx_clone(src): deep-clones `src` (sharing immutable mmap views of
 *   read-only binary kernels across clones). Does not mutate `src`, so multiple
 *   threads may call spice_ctx_clone(src) concurrently as long as no other
 *   spice_* routine is running on `src`. Returns NULL if `src` is NULL, has a
 *   pending error, is inside a GF search/callback, has open writable/scratch
 *   files, a sequential text file cannot be reopened, or allocation fails.
 * - spice_ctx_free(ctx): frees a context (NULL is a no-op).
 * ========================================================================= */
SPICE_CTX_API SpiceContext *spice_ctx_new(void);
SPICE_CTX_API SpiceContext *spice_ctx_clone(const SpiceContext *src);
SPICE_CTX_API void          spice_ctx_free(SpiceContext *ctx);

/* =========================================================================
 * Full explicit-context SPICE API (all 651 NAIF CSPICE N0067 routines,
 * renamed foo_c -> spice_foo and taking `SpiceContext *ctx` first)
 *
 * Usage notes:
 * - Only spice_failed(NULL), spice_reset(NULL), spice_ctx_clone(NULL),
 *   spice_ctx_free(NULL), spice_gfinth(NULL, SIGINT), and spice_brckti(NULL, ...)
 *   (used by NAIF's SPICE_CELL_GET_C/SET_C macros) accept a NULL context;
 *   all other spice_* routines require a valid non-NULL SpiceContext *.
 * - NAIF's SPICEDOUBLE_CELL / SPICEINT_CELL / SPICECHAR_CELL macros declare
 *   `static` storage; multithreaded callers must allocate per-thread SpiceCell
 *   structs on the stack or heap.
 * - SIGINT delivery is process-wide (forwarding via spice_gfinth(NULL, SIGINT)
 *   is async-signal-safe), while spice_gfclrh(ctx) acknowledges and clears the
 *   interrupt flag independently for `ctx` only. Newly created and cloned
 *   contexts start with no pending SIGINT.
 * - spice_getcml(ctx, &argc, &argv) returns context-owned copies valid until
 *   spice_ctx_free(ctx).
 * ========================================================================= */
#include "spice_ctx_api.h"

/* =========================================================================
 * Batch evaluation (GIL/FFI-friendly native C batch routines)
 *
 * All return 0 on success (including n <= 0 when no error is pending) or -1 on
 * error (stopping at the first error with spice_failed(ctx) set; earlier
 * elements may already have been written to the output buffer).
 * - Epoch arguments must be finite; spice_et2utc_batch also requires |et| <= 1e14 s.
 * - `lt` in spice_spkezp_batch / spice_spkez_batch may be NULL.
 * - `rotate` / `r` hold n C row-major 3x3 matrices.
 * - `utcstr` / `sclkch` hold NUL-terminated strings at buf + (size_t)i * lenout;
 *   signals SPICE(STRINGTOOSHORT) if any formatted result does not fit in lenout.
 * - `out` in spice_recgeo_batch holds (lon, lat, alt) triples;
 *   `out` in spice_m2eul_batch holds (angle3, angle2, angle1) triples.
 * ========================================================================= */
SPICE_CTX_API int spice_unitim_batch(SpiceContext *ctx, int n, const double *epochs,
                                     const char *insys, const char *outsys, double *out);
SPICE_CTX_API int spice_spkezp_batch(SpiceContext *ctx, int targ, int n, const double *ets,
                                     const char *ref, const char *abcorr, int obs,
                                     double ptarg[][3], double *lt);
SPICE_CTX_API int spice_spkez_batch (SpiceContext *ctx, int targ, int n, const double *ets,
                                     const char *ref, const char *abcorr, int obs,
                                     double starg[][6], double *lt);
SPICE_CTX_API int spice_pxform_batch(SpiceContext *ctx, const char *from, const char *to,
                                     int n, const double *ets, double rotate[][3][3]);
SPICE_CTX_API int spice_et2utc_batch(SpiceContext *ctx, int n, const double *ets,
                                     const char *format, int prec, int lenout, char *utcstr);
SPICE_CTX_API int spice_sce2s_batch (SpiceContext *ctx, int sc, int n, const double *ets,
                                     int lenout, char *sclkch);
SPICE_CTX_API int spice_recgeo_batch(SpiceContext *ctx, int n, const double rectan[][3],
                                     double re, double f, double out[][3]);
SPICE_CTX_API int spice_m2eul_batch (SpiceContext *ctx, int n, const double r[][3][3],
                                     int axis3, int axis2, int axis1, double out[][3]);
SPICE_CTX_API int spice_m2q_batch   (SpiceContext *ctx, int n, const double r[][3][3],
                                     double out[][4]);

#ifdef __cplusplus
}
#endif

#endif /* SPICE_CTX_H */
