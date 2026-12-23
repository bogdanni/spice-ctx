/*
 * SPK segment lookup (SPKSFS) hit path and exact-reuse cache for SPKPVN.
 *
 * One SPKEZ/SPKEZP call with light time, stellar aberration, or a dynamic
 * output frame walks the same ephemeris chain several times at the same epoch
 * (observer w.r.t. SSB, target chain, then the frame's own defining vectors).
 * SPKPVN is a pure function of (file, segment descriptor, epoch), so a result
 * already produced by NAIF's evaluator is returned as is when file, segment, and
 * epoch bits are identical. Nothing is interpolated, rounded, or re-derived here.
 *
 * Only successful evaluations of read-only mmapped DAFs are stored; the table is
 * dropped whenever any DAF/DAS handle is closed and is never copied to clones.
 */

#include "spice_ctx_internal.h"
#include "spice_spicelib_decls.h"

#include <string.h>

/* Segment types whose reader/evaluator pair depends on nothing but the
 * segment data and the epoch. Other types always take the stock path. */
#define SPK_PURE_TYPES ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 8) | \
                        (1u << 9) | (1u << 12) | (1u << 13) | (1u << 18) | (1u << 19) | \
                        (1u << 20) | (1u << 21))

void sctx_spk_state_clear(SpiceContext *ctx) {
    for (uint32_t i = 0; i < SPK_STATE_SLOTS; i++) ctx->spk_state[i].handle = 0;
}

/* SPKSFS already remembers, per body, the last segment found and the open epoch
 * interval over which it stays the highest-priority answer (its "reuse interval").
 * Serve that hit directly; every other case runs the stock search. */
int sctx_spksfs_(SpiceContext *ctx, integer *body, doublereal *et, integer *handle,
                 doublereal *descr, char *ident, logical *found, ftnlen ident_len) {
    const struct spice_state_spkbsr_0_ *s = ctx->s_spkbsr_0_;
    if (s && s->nft > 0 && !sctx_return_(ctx)) {
        integer id = *body, n = s->nbt, i = 0;
        while (i < n && s->btbod[i] != id) i++;
        if (i < n && s->btchkp[i] && *et > s->btlb[i] && *et < s->btub[i]) {
            *handle = s->btprvh[i];
            memcpy(descr, &s->btprvd[i * 5], 5 * sizeof(doublereal));
            s_copy(ident, (char *)s->btprvi + (size_t)i * 40u, ident_len, 40);
            *found = TRUE_;
            return 0;
        }
    }
    return sctx_spksfs_uncached_(ctx, body, et, handle, descr, ident, found, ident_len);
}

int sctx_spkpvn_(SpiceContext *ctx, integer *handle, doublereal *descr, doublereal *et,
                 integer *ref, doublereal *state, integer *center) {
    if (sctx_return_(ctx)) return 0;

    /* Integer part of the descriptor: target, center, frame, type, begin, end. */
    integer ic[6];
    memcpy(ic, descr + 2, sizeof(ic));
    integer h = *handle, type = ic[3];
    doublereal t = *et;
    if (h == 0 || sctx_failed_(ctx) || type < 1 || type > 21 ||
        !((SPK_PURE_TYPES >> type) & 1u) || !(t >= descr[0] && t <= descr[1])) {
        return sctx_spkpvn_uncached_(ctx, handle, descr, et, ref, state, center);
    }

    uint64_t bits;
    memcpy(&bits, &t, sizeof(bits));
    uint64_t mix = (bits ^ ((uint64_t)(uint32_t)ic[4] << 20) ^ (uint32_t)h) * 0x9e3779b97f4a7c15ULL;
    SpiceSpkState *e = &ctx->spk_state[mix >> (64 - SPK_STATE_BITS)];
    if (e->et_bits == bits && e->handle == h && e->begin == ic[4] && e->end == ic[5] &&
        e->type == type) {
        *center = ic[1];
        *ref = ic[2];
        memcpy(state, e->state, sizeof(e->state));
        return 0;
    }

    int rc = sctx_spkpvn_uncached_(ctx, handle, descr, et, ref, state, center);
    /* With ERRACT=IGNORE (4) a signalled error leaves FAILED() false: never store then. */
    if (ctx->err_action != 4 && !sctx_failed_(ctx) && f2c_rt_lookup_ro_daf(&ctx->f2c, (int)h)) {
        e->et_bits = bits;
        e->handle = h;
        e->begin = ic[4];
        e->end = ic[5];
        e->type = type;
        memcpy(e->state, state, sizeof(e->state));
    }
    return rc;
}
