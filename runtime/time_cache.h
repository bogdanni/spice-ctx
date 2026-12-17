#ifndef SPICE_CTX_TIME_CACHE_H
#define SPICE_CTX_TIME_CACHE_H

#include "f2c_rt.h"

typedef struct SpiceTimeCache SpiceTimeCache;

/* Safe symmetric epoch bound for SPICELIB calendar formatting (~ +/-3.17 Myr from J2000),
 * keeping TTRANS 32-bit day numbers well within INT32_MIN..INT32_MAX. */
#define SPICE_ET2UTC_MAX_ABS_ET 1.0e14

SpiceTimeCache *spice_time_cache_clone(const SpiceTimeCache *src);
void            spice_time_cache_destroy(SpiceTimeCache *cache);

/* Fast internal helpers used by both sctx_unitim_/sctx_et2utc_ and public APIs.
 * - spice_time_cache_unitim_batch returns 1 on fast-path success, 0 if caller
 *   should delegate to SPICELIB, or -1 if an error was signaled on `ctx`.
 * - spice_time_cache_et2utc_isoc returns 1 on fast-path success, 0 otherwise
 *   (check sctx_failed_(ctx) before delegating). */
int spice_time_cache_is_format_isoc(const char *fmt, ftnlen len);
int spice_time_cache_unitim_batch(SpiceContext *ctx, const char *insys, const char *outsys,
                                  const double *in_epochs, int count, double *out_epochs);
int spice_time_cache_et2utc_isoc(SpiceContext *ctx, double et, int prec,
                                 char *out, size_t *out_len);

#endif /* SPICE_CTX_TIME_CACHE_H */
