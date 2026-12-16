#ifndef SPICE_CTX_DYNFRAME_CACHE_H
#define SPICE_CTX_DYNFRAME_CACHE_H

#include "f2c_rt.h"

typedef struct SpiceDynFrameCache SpiceDynFrameCache;

SpiceDynFrameCache *spice_dynframe_cache_clone(const SpiceDynFrameCache *src);
void                spice_dynframe_cache_destroy(SpiceDynFrameCache *cache);

/* Cached replacements for SPICELIB's ZZDYNROT / ZZDYNRT0 / ZZDYNFRM / ZZDYNFR0. */
int sctx_zzdynrot_(SpiceContext *ctx, integer *infram, integer *center, doublereal *et,
                   doublereal *rotate, integer *basfrm);
int sctx_zzdynrt0_(SpiceContext *ctx, integer *infram, integer *center, doublereal *et,
                   doublereal *rotate, integer *basfrm);
int sctx_zzdynfrm_(SpiceContext *ctx, integer *infram, integer *center, doublereal *et,
                   doublereal *xform, integer *basfrm);
int sctx_zzdynfr0_(SpiceContext *ctx, integer *infram, integer *center, doublereal *et,
                   doublereal *xform, integer *basfrm);

#endif /* SPICE_CTX_DYNFRAME_CACHE_H */
