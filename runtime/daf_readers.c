/*
 * Direct read-only DAF mmap fast paths for binary SPICE kernel readers:
 *   - sctx_dafgda_:  general contiguous DAF double-precision reads
 *   - sctx_spkr02_, sctx_spkr03_, sctx_pckr02_: fixed-record Chebyshev readers
 *   - sctx_spkr09_:  SPK Type 9 and Type 13 (SPKR13 delegates to SPKR09)
 *   - sctx_spkr19_:  SPK Type 19 piecewise Hermite/Lagrange (mini-segment hit)
 *   - sctx_ckr03_:   CK Type 3 discrete pointing (with 1-slot monotonic hint)
 *
 * Each reader performs exact NAIF directory/group/interval lookups directly in
 * the read-only mmap and copies raw doubles into record[] with zero DAFGDA
 * stack copies. All numerical evaluators (*eNN) run untouched in stock SPICELIB.
 * Non-mmapped/writable DAFs, bad descriptors, and out-of-range/error cases
 * delegate to *_uncached_ for 100% identical NAIF errors and tracebacks.
 */

#include "spice_ctx_internal.h"
#include "mmap_cache.h"
#include "spice_spicelib_decls.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static inline doublereal daf_read_f64(const unsigned char *base, size_t idx) {
    doublereal v;
    memcpy(&v, base + idx * sizeof(doublereal), sizeof(v));
    return v;
}

static inline integer daf_descr_ic(const doublereal *descr, int idx) {
    integer v;
    memcpy(&v, (const char *)(descr + 2) + (size_t)idx * sizeof(integer), sizeof(v));
    return v;
}

/* Return read-only native-IEEE DAF mmap data pointer and usable size truncated
 * to complete 1024-byte physical DAF records (so truncated trailing records
 * fall back to ZZDAFGDR/DAFGDA zero-fill). */
static inline const unsigned char *daf_ro_mmap(SpiceContext *ctx, integer handle,
                                               size_t *usable_bytes) {
    const SpiceMmapEntry *mm = f2c_rt_lookup_ro_daf(&ctx->f2c, (int)handle);
    if (!mm || !mm->data) return NULL;
    *usable_bytes = mm->size & ~(size_t)1023u;
    return mm->data;
}

/* Exact equivalent of SPICELIB LSTLTD on a sorted mmapped double array:
 * returns count of elements strictly < key in base[0..n-1] (0..n). */
static inline integer daf_lstltd(const unsigned char *base, integer n, doublereal key) {
    integer lo = 0, hi = n;
    while (lo < hi) {
        integer mid = lo + (hi - lo) / 2;
        if (daf_read_f64(base, (size_t)mid) < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Exact equivalent of SPICELIB LSTLED on a sorted mmapped double array:
 * returns count of elements <= key in base[0..n-1] (0..n). */
static inline integer daf_lstled(const unsigned char *base, integer n, doublereal key) {
    integer lo = 0, hi = n;
    while (lo < hi) {
        integer mid = lo + (hi - lo) / 2;
        if (daf_read_f64(base, (size_t)mid) <= key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Shared 2-level directory + group LSTLTD search for SPK Type 9/13 and Type 19,
 * accelerated by a self-verifying 1-slot monotonic hint.
 * Sets 1-based `*low_out`, `*at_start_out` (1 if et <= epochs[0]), and bracketing
 * epochs `*lo_ep_out`/`*hi_ep_out`. Returns 1 when bracketed (i < glen), 0 if
 * et > epochs[endidx - 1]. */
static inline int daf_search_lt_epoch(SpiceDafHint *hint, integer handle,
                                      integer base, integer n,
                                      const unsigned char *epochs,
                                      const unsigned char *epdir, integer ndir,
                                      doublereal et, integer *low_out,
                                      int *at_start_out,
                                      doublereal *lo_ep_out, doublereal *hi_ep_out) {
    if (hint->hand == handle && hint->base == base && hint->count == n) {
        integer h = hint->l_idx;
        if (h >= 0 && h + 1 < n) {
            doublereal e0 = daf_read_f64(epochs, (size_t)h);
            doublereal e1 = daf_read_f64(epochs, (size_t)(h + 1));
            if (et > e0 && et <= e1) {
                *low_out = h + 1;
                *at_start_out = 0;
                *lo_ep_out = e0;
                *hi_ep_out = e1;
                return 1;
            }
            if (et > e1 && h + 2 < n) {
                doublereal e2 = daf_read_f64(epochs, (size_t)(h + 2));
                if (et <= e2) {
                    hint->l_idx = h + 1;
                    *low_out = h + 2;
                    *at_start_out = 0;
                    *lo_ep_out = e1;
                    *hi_ep_out = e2;
                    return 1;
                }
            }
        }
    }

    integer group = (ndir == 0) ? 1 : (daf_lstltd(epdir, ndir, et) + 1);
    integer begidx, endidx;
    if (group == 1) {
        begidx = 1;
        endidx = (n < 100) ? n : 100;
    } else {
        begidx = (group - 1) * 100;
        endidx = (begidx + 100 < n) ? (begidx + 100) : n;
    }

    integer glen = endidx - begidx + 1;
    const unsigned char *grp = epochs + (size_t)(begidx - 1) * sizeof(doublereal);
    integer i = daf_lstltd(grp, glen, et);
    if (i == 0) {
        *low_out = 1;
        *at_start_out = 1;
        *lo_ep_out = 0.0;
        *hi_ep_out = 0.0;
        return 1;
    }
    integer low = begidx + i - 1;
    *low_out = low;
    *at_start_out = 0;
    if (i < glen) {
        *lo_ep_out = daf_read_f64(grp, (size_t)(i - 1));
        *hi_ep_out = daf_read_f64(grp, (size_t)i);
        hint->hand = handle;
        hint->base = base;
        hint->count = n;
        hint->l_idx = low - 1;
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* sctx_dafgda_                                                              */
/* ------------------------------------------------------------------------- */

static SCTX_NOINLINE int dafgda_slow(SpiceContext *ctx, integer *handle,
                                     integer *baddr, integer *eaddr, doublereal *data) {
    return sctx_dafgda_uncached_(ctx, handle, baddr, eaddr, data);
}

int sctx_dafgda_(SpiceContext *ctx, integer *handle, integer *baddr, integer *eaddr,
                 doublereal *data) {
    if (sctx_return_(ctx)) return 0;
    integer b = *baddr;
    integer e = *eaddr;
    if (b >= 1 && b <= e) {
        size_t usable_size = 0;
        const unsigned char *base = daf_ro_mmap(ctx, *handle, &usable_size);
        if (base) {
            size_t b0 = (size_t)(uint32_t)(b - 1);
            size_t count = (size_t)(uint32_t)e - (size_t)(uint32_t)b + 1u;
            if (b0 <= SIZE_MAX / sizeof(doublereal) &&
                count <= SIZE_MAX / sizeof(doublereal)) {
                size_t start_off = b0 * sizeof(doublereal);
                size_t nbytes = count * sizeof(doublereal);
                if (start_off <= usable_size && nbytes <= usable_size - start_off) {
                    memcpy(data, base + start_off, nbytes);
                    return 0;
                }
            }
        }
    }
    return dafgda_slow(ctx, handle, baddr, eaddr, data);
}

/* ------------------------------------------------------------------------- */
/* Chebyshev fixed-record DAF readers: sctx_spkr02_, sctx_spkr03_, sctx_pckr02_ */
/* ------------------------------------------------------------------------- */

enum {
    CHEB_SPKR02 = 0,
    CHEB_SPKR03 = 1,
    CHEB_PCKR02 = 2
};

/* Direct read-only DAF mmap fast path for SPK Type 2/3 and PCK Type 2 records.
 * `beg_ic_idx` is 4 for SPK (ND=2, NI=6) and 3 for binary PCK (ND=2, NI=5).
 * Returns:  1 on fast-path hit,
 *           0 on ordinary miss (fall back to uncached SPICELIB reader),
 *          -1 when segment metadata or record index is unrepresentable in int32. */
static inline int cheb_daf_fast(SpiceContext *ctx, integer handle,
                                const doublereal *descr, int beg_ic_idx,
                                doublereal et, doublereal *record) {
    size_t usable_size = 0;
    const unsigned char *base = daf_ro_mmap(ctx, handle, &usable_size);
    if (!base) return 0;
    integer begin = daf_descr_ic(descr, beg_ic_idx);
    integer end   = daf_descr_ic(descr, beg_ic_idx + 1);
    if (begin < 1 || end < 4 || end - 3 < begin) return 0;
    uint64_t tail_off64 = (uint64_t)(uint32_t)(end - 4) * sizeof(doublereal);
    if (tail_off64 > (uint64_t)usable_size ||
        4u * sizeof(doublereal) > (uint64_t)usable_size - tail_off64) {
        return 0;
    }

    doublereal tail[4];
    memcpy(tail, base + (size_t)tail_off64, sizeof(tail));
    doublereal init = tail[0];
    doublereal intlen = tail[1];
    doublereal recsiz_d = tail[2];
    doublereal nrec_d = tail[3];
    if (!isfinite(init) || !isfinite(intlen) || intlen <= 0.0 ||
        !isfinite(recsiz_d) || !isfinite(nrec_d) ||
        recsiz_d < -2147483647.0 || recsiz_d > 2147483647.0 ||
        nrec_d < -2147483647.0 || nrec_d > 2147483647.0) {
        return -1;
    }
    doublereal raw = (et - init) / intlen;
    if (!(raw >= -2147483647.0 && raw <= 2147483646.0)) {
        return -1;
    }
    if (recsiz_d < 1.0 || nrec_d < 1.0 || raw <= -1.0) {
        /* Representable in int32; delegate to uncached reader for exact SPICE error. */
        return 0;
    }
    integer recsiz = (integer)recsiz_d;
    integer nrec = (integer)nrec_d;
    integer recno = (integer)raw + 1;
    if (recno > nrec) recno = nrec;
    if (recno < 1) return 0;

    uint64_t offset_elems = (uint64_t)(uint32_t)(recno - 1) * (uint64_t)(uint32_t)recsiz;
    uint64_t recadr0 = (uint64_t)(uint32_t)(begin - 1) + offset_elems;
    uint64_t rec_off64 = recadr0 * sizeof(doublereal);
    uint64_t rec_bytes64 = (uint64_t)(uint32_t)recsiz * sizeof(doublereal);
    if (rec_off64 > (uint64_t)usable_size ||
        rec_bytes64 > (uint64_t)usable_size - rec_off64) {
        return 0;
    }

    record[0] = recsiz_d;
    memcpy(record + 1, base + (size_t)rec_off64, (size_t)rec_bytes64);
    return 1;
}

static SCTX_NOINLINE int cheb_daf_slow(SpiceContext *ctx, int kind, int status,
                                       integer *handle, doublereal *descr,
                                       doublereal *et, doublereal *record) {
    const char *caller = (kind == CHEB_SPKR03) ? "SPKR03"
                       : (kind == CHEB_PCKR02) ? "PCKR02"
                                               : "SPKR02";
    if (!isfinite(*et)) {
        sctx_signal_error(ctx, caller, "SPICE(INVALIDVALUE)",
                          "Epoch passed to DAF reader must be finite.");
        return 0;
    }
    if (status < 0) {
        sctx_signal_error(ctx, caller, "SPICE(VALUEOUTOFRANGE)",
                          "DAF segment metadata or record index is out of valid range.");
        return 0;
    }
    if (kind == CHEB_SPKR03) return sctx_spkr03_uncached_(ctx, handle, descr, et, record);
    if (kind == CHEB_PCKR02) return sctx_pckr02_uncached_(ctx, handle, descr, et, record);
    return sctx_spkr02_uncached_(ctx, handle, descr, et, record);
}

static inline int cheb_daf_dispatch(SpiceContext *ctx, int kind, int beg_ic_idx,
                                    integer *handle, doublereal *descr,
                                    doublereal *et, doublereal *record) {
    if (sctx_return_(ctx)) return 0;
    if (!isfinite(*et)) {
        return cheb_daf_slow(ctx, kind, 0, handle, descr, et, record);
    }
    int st = cheb_daf_fast(ctx, *handle, descr, beg_ic_idx, *et, record);
    if (st > 0) return 0;
    return cheb_daf_slow(ctx, kind, st, handle, descr, et, record);
}

int sctx_spkr02_(SpiceContext *ctx, integer *handle, doublereal *descr,
                 doublereal *et, doublereal *record) {
    return cheb_daf_dispatch(ctx, CHEB_SPKR02, 4, handle, descr, et, record);
}

int sctx_spkr03_(SpiceContext *ctx, integer *handle, doublereal *descr,
                 doublereal *et, doublereal *record) {
    return cheb_daf_dispatch(ctx, CHEB_SPKR03, 4, handle, descr, et, record);
}

int sctx_pckr02_(SpiceContext *ctx, integer *handle, doublereal *descr,
                 doublereal *et, doublereal *record) {
    return cheb_daf_dispatch(ctx, CHEB_PCKR02, 3, handle, descr, et, record);
}

/* ------------------------------------------------------------------------- */
/* SPK Type 9 / Type 13 reader: sctx_spkr09_ (SPKR13 calls SPKR09 directly)  */
/* ------------------------------------------------------------------------- */

static inline int spkr09_fast(SpiceContext *ctx, integer handle, const doublereal *descr,
                              doublereal et, doublereal *record) {
    if (!isfinite(et) || et < descr[0] || et > descr[1]) return 0;

    integer type__ = daf_descr_ic(descr, 3);
    integer begin  = daf_descr_ic(descr, 4);
    integer end    = daf_descr_ic(descr, 5);
    if (type__ != 9 && type__ != 13) return 0;

    size_t usable_bytes = 0;
    const unsigned char *base = daf_ro_mmap(ctx, handle, &usable_bytes);
    if (!base) return 0;
    uint64_t usable_elems = (uint64_t)usable_bytes / sizeof(doublereal);
    if (begin < 1 || end < 2 || end - 1 < begin || (uint64_t)(uint32_t)end > usable_elems) {
        return 0;
    }

    doublereal tail[2];
    memcpy(tail, base + (size_t)(uint32_t)(end - 2) * sizeof(doublereal), sizeof(tail));
    if (!isfinite(tail[0]) || !isfinite(tail[1]) ||
        tail[0] < 0.0 || tail[0] > 2147483645.0 ||
        tail[1] < 1.0 || tail[1] > 2147483646.0) {
        return 0;
    }
    integer degree = i_dnnt(&tail[0]);
    integer n      = i_dnnt(&tail[1]);
    integer wndsiz = degree + 1;
    if (degree < 0 || wndsiz < 1 || n < wndsiz) return 0;

    integer ndir = (n - 1) / 100;
    uint64_t total_elems = (uint64_t)(uint32_t)n * 7u + (uint64_t)(uint32_t)ndir + 2u;
    if ((uint64_t)(uint32_t)(end - begin + 1) != total_elems ||
        (uint64_t)(uint32_t)(begin - 1) + total_elems > usable_elems) {
        return 0;
    }

    const unsigned char *states = base   + (size_t)(uint32_t)(begin - 1) * sizeof(doublereal);
    const unsigned char *epochs = states   + (size_t)(uint32_t)n * 6u * sizeof(doublereal);
    const unsigned char *epdir  = epochs   + (size_t)(uint32_t)n * sizeof(doublereal);

    integer low = 1;
    int at_start = 0;
    doublereal lo_ep = 0.0, hi_ep = 0.0;
    int has_bracket = daf_search_lt_epoch(&ctx->spkr09_hint, handle, begin, n,
                                          epochs, epdir, ndir, et,
                                          &low, &at_start, &lo_ep, &hi_ep);

    integer first;
    if (wndsiz & 1) {
        integer near__;
        if (at_start) {
            near__ = low;
        } else {
            if (!has_bracket) return 0;
            near__ = (fabs(et - lo_ep) < fabs(et - hi_ep)) ? low : (low + 1);
        }
        first = near__ - degree / 2;
    } else {
        first = low - degree / 2;
    }
    if (first < 1) first = 1;
    if (first > n - degree) first = n - degree;

    record[0] = (doublereal)wndsiz;
    memcpy(record + 1,
           states + (size_t)(first - 1) * 6u * sizeof(doublereal),
           (size_t)wndsiz * 6u * sizeof(doublereal));
    memcpy(record + 1 + (size_t)wndsiz * 6u,
           epochs + (size_t)(first - 1) * sizeof(doublereal),
           (size_t)wndsiz * sizeof(doublereal));
    return 1;
}

static SCTX_NOINLINE int spkr09_slow(SpiceContext *ctx, integer *handle, doublereal *descr,
                                     doublereal *et, doublereal *record) {
    return sctx_spkr09_uncached_(ctx, handle, descr, et, record);
}

int sctx_spkr09_(SpiceContext *ctx, integer *handle, doublereal *descr,
                 doublereal *et, doublereal *record) {
    if (sctx_return_(ctx)) return 0;
    if (spkr09_fast(ctx, *handle, descr, *et, record)) {
        return 0;
    }
    return spkr09_slow(ctx, handle, descr, et, record);
}

/* ------------------------------------------------------------------------- */
/* SPK Type 19 reader: sctx_spkr19_ (mini-segment hit directly on mmap)      */
/* ------------------------------------------------------------------------- */

static inline int spkr19_fast(SpiceContext *ctx, integer handle, const doublereal *descr,
                              doublereal et, doublereal *record) {
    if (!isfinite(et) || et < descr[0] || et > descr[1]) return 0;

    integer type__ = daf_descr_ic(descr, 3);
    integer baddr  = daf_descr_ic(descr, 4);
    if (type__ != 19) return 0;

    const struct spice_state_spkr19_ *S = ctx->s_spkr19_;
    if (!S || !S->svok || handle != S->svhan || baddr != S->svbeg) return 0;

    int samivl;
    if (S->svlast) {
        samivl = (S->svmiix < S->svn)
               ? (et >= S->svbtim && et <  S->svetim)
               : (et >= S->svbtim && et <= S->svetim);
    } else {
        samivl = (S->svmiix > 1)
               ? (et >  S->svbtim && et <= S->svetim)
               : (et >= S->svbtim && et <= S->svetim);
    }
    if (!samivl) return 0;

    size_t usable_bytes = 0;
    const unsigned char *base = daf_ro_mmap(ctx, handle, &usable_bytes);
    if (!base) return 0;
    uint64_t usable_elems = (uint64_t)usable_bytes / sizeof(doublereal);

    integer minib  = S->svminb;
    integer pktsiz = S->svpksz;
    integer npkt   = S->svnpkt;
    integer wndsiz = S->svwnsz;
    integer npkdir = S->svpknd;
    integer pkdbas = S->svpkdb;
    integer subtyp = S->svstyp;
    if (minib < 1 || pktsiz <= 0 || npkt < 1 || wndsiz < 2 || (wndsiz & 1) != 0 ||
        npkdir != (npkt - 1) / 100) {
        return 0;
    }
    uint64_t expect_pkdbas = (uint64_t)(uint32_t)(minib - 1) +
                             (uint64_t)(uint32_t)npkt * (uint64_t)(uint32_t)(pktsiz + 1);
    if (pkdbas < 0 || (uint64_t)(uint32_t)pkdbas != expect_pkdbas ||
        expect_pkdbas + (uint64_t)(uint32_t)npkdir > usable_elems) {
        return 0;
    }

    const unsigned char *pkts   = base   + (size_t)(uint32_t)(minib - 1) * sizeof(doublereal);
    const unsigned char *epochs = pkts     + (size_t)(uint32_t)npkt * (size_t)pktsiz * sizeof(doublereal);
    const unsigned char *pkdir  = epochs   + (size_t)(uint32_t)npkt * sizeof(doublereal);

    integer low = 1;
    int at_start = 0;
    doublereal lo_ep = 0.0, hi_ep = 0.0;
    (void)daf_search_lt_epoch(&ctx->spkr19_hint, handle, minib, npkt,
                              epochs, pkdir, npkdir, et,
                              &low, &at_start, &lo_ep, &hi_ep);
    integer high = low + 1;

    integer half  = wndsiz / 2;
    integer lsize = (half < low) ? half : low;
    integer rrem  = npkt - high + 1;
    integer rsize = (half < rrem) ? half : rrem;
    integer nrcpkt = lsize + rsize;
    integer first  = low - lsize + 1;
    if (first < 1 || nrcpkt < 1 || first + nrcpkt - 1 > npkt) return 0;

    record[0] = (doublereal)subtyp;
    record[1] = (doublereal)nrcpkt;
    memcpy(record + 2,
           pkts + (size_t)(first - 1) * (size_t)pktsiz * sizeof(doublereal),
           (size_t)nrcpkt * (size_t)pktsiz * sizeof(doublereal));
    memcpy(record + 2 + (size_t)nrcpkt * (size_t)pktsiz,
           epochs + (size_t)(first - 1) * sizeof(doublereal),
           (size_t)nrcpkt * sizeof(doublereal));
    return 1;
}

static SCTX_NOINLINE int spkr19_slow(SpiceContext *ctx, integer *handle, doublereal *descr,
                                     doublereal *et, doublereal *record) {
    return sctx_spkr19_uncached_(ctx, handle, descr, et, record);
}

int sctx_spkr19_(SpiceContext *ctx, integer *handle, doublereal *descr,
                 doublereal *et, doublereal *record) {
    if (sctx_return_(ctx)) return 0;
    if (spkr19_fast(ctx, *handle, descr, *et, record)) {
        return 0;
    }
    return spkr19_slow(ctx, handle, descr, et, record);
}

/* ------------------------------------------------------------------------- */
/* CK Type 3 reader: sctx_ckr03_ (direct mmap + 1-slot monotonic hint)       */
/* ------------------------------------------------------------------------- */

static inline void ckr03_fill_single(doublereal *record, doublereal epoch,
                                     const unsigned char *pkt, size_t pkt_bytes,
                                     doublereal sclkdp, logical *found) {
    record[0] = epoch;
    record[8] = epoch;
    memcpy(record + 1, pkt, pkt_bytes);
    memcpy(record + 9, pkt, pkt_bytes);
    record[16] = sclkdp;
    *found = TRUE_;
}

static inline int ckr03_fast(SpiceContext *ctx, integer handle, const doublereal *descr,
                             doublereal sclkdp, doublereal tol, logical needav,
                             doublereal *record, logical *found) {
    if (!isfinite(sclkdp) || !isfinite(tol) || tol < 0.0) return 0;

    integer type__ = daf_descr_ic(descr, 2);
    integer avflag = daf_descr_ic(descr, 3);
    integer beg    = daf_descr_ic(descr, 4);
    integer end    = daf_descr_ic(descr, 5);
    if (type__ != 3) return 0;
    integer psiz = (avflag == 1) ? 7 : 4;
    if (avflag != 1 && needav) return 0;

    size_t usable_bytes = 0;
    const unsigned char *base = daf_ro_mmap(ctx, handle, &usable_bytes);
    if (!base) return 0;
    uint64_t usable_elems = (uint64_t)usable_bytes / sizeof(doublereal);
    if (beg < 1 || end < 2 || end - 1 < beg) return 0;
    if ((uint64_t)(uint32_t)end > usable_elems) return 0;

    doublereal tail[2];
    memcpy(tail, base + (size_t)(uint32_t)(end - 2) * sizeof(doublereal), sizeof(tail));
    if (!isfinite(tail[0]) || !isfinite(tail[1]) ||
        tail[0] < 0.5 || tail[0] > 2147483646.0 ||
        tail[1] < 0.5 || tail[1] > 2147483646.0) {
        return 0;
    }
    integer numint = i_dnnt(&tail[0]);
    integer numrec = i_dnnt(&tail[1]);
    if (numint < 1 || numrec < 1) return 0;

    integer nidir = (numint - 1) / 100;
    integer nrdir = (numrec - 1) / 100;
    uint64_t total_elems = (uint64_t)(uint32_t)(psiz + 1) * (uint64_t)(uint32_t)numrec +
                           (uint64_t)(uint32_t)nrdir + (uint64_t)(uint32_t)numint +
                           (uint64_t)(uint32_t)nidir + 2u;
    if ((uint64_t)(uint32_t)(end - beg + 1) < total_elems ||
        (uint64_t)(uint32_t)(beg - 1) + total_elems > usable_elems) {
        return 0;
    }

    const unsigned char *pkts   = base   + (size_t)(uint32_t)(beg - 1) * sizeof(doublereal);
    const unsigned char *epochs = pkts     + (size_t)(uint32_t)numrec * (size_t)psiz * sizeof(doublereal);
    const unsigned char *epdir  = epochs   + (size_t)(uint32_t)numrec * sizeof(doublereal);
    const unsigned char *intvls = epdir    + (size_t)(uint32_t)nrdir  * sizeof(doublereal);
    const unsigned char *intdir = intvls   + (size_t)(uint32_t)numint * sizeof(doublereal);
    const size_t pkt_bytes = (size_t)psiz * sizeof(doublereal);

    *found = FALSE_;

    doublereal lsclk = 0.0, rsclk = 0.0;
    integer l_idx = 0, r_idx = 0;
    int hit_hint = 0;

    /* Self-verifying O(1) monotonic record hint (skips exact 100-record directory
     * boundaries so exact boundary hits follow the identical single-record path). */
    SpiceDafHint *hint = &ctx->ckr03_hint;
    if (hint->hand == handle && hint->base == beg && hint->count == end) {
        integer h = hint->l_idx;
        if (h >= 0 && h + 1 < numrec) {
            doublereal e0 = daf_read_f64(epochs, (size_t)h);
            doublereal e1 = daf_read_f64(epochs, (size_t)(h + 1));
            if (sclkdp >= e0 && sclkdp < e1 &&
                (sclkdp > e0 || ((h + 1) % 100) != 0)) {
                l_idx = h; r_idx = h + 1;
                lsclk = e0; rsclk = e1;
                hit_hint = 1;
            } else if (sclkdp >= e1 && h + 2 < numrec) {
                doublereal e2 = daf_read_f64(epochs, (size_t)(h + 2));
                if (sclkdp < e2 && (sclkdp > e1 || ((h + 2) % 100) != 0)) {
                    l_idx = h + 1; r_idx = h + 2;
                    lsclk = e1; rsclk = e2;
                    hint->l_idx = l_idx;
                    hit_hint = 1;
                }
            }
        }
    }

    if (!hit_hint) {
        integer group0 = (nrdir == 0) ? 0 : daf_lstltd(epdir, nrdir, sclkdp);
        integer skip = group0 * 100;
        integer n = numrec - skip;
        if (n > 100) n = 100;
        integer idx = daf_lstled(epochs + (size_t)skip * sizeof(doublereal), n, sclkdp);

        if (idx == 0) {
            if (group0 == 0) {
                doublereal e0 = daf_read_f64(epochs, 0);
                if (e0 - sclkdp <= tol) {
                    ckr03_fill_single(record, e0, pkts, pkt_bytes, sclkdp, found);
                }
                return 1;
            }
            l_idx = skip - 1;
            r_idx = skip;
            lsclk = daf_read_f64(epochs, (size_t)l_idx);
            rsclk = daf_read_f64(epochs, (size_t)r_idx);
        } else if (idx == n) {
            integer last = skip + n - 1;
            doublereal en = daf_read_f64(epochs, (size_t)last);
            if (sclkdp - en <= tol) {
                ckr03_fill_single(record, en, pkts + (size_t)last * pkt_bytes,
                                  pkt_bytes, sclkdp, found);
            }
            return 1;
        } else {
            l_idx = skip + idx - 1;
            r_idx = skip + idx;
            lsclk = daf_read_f64(epochs, (size_t)l_idx);
            rsclk = daf_read_f64(epochs, (size_t)r_idx);
        }
        hint->hand = handle;
        hint->base = beg;
        hint->count = end;
        hint->l_idx = l_idx;
    }

    doublereal start, nstart;
    struct spice_state_ckr03_ *S = ctx->s_ckr03_;
    if (S && handle == S->lhand && beg == S->lbeg && end == S->lend &&
        sclkdp >= S->prevs && sclkdp < S->prevn) {
        start = S->prevs;
        nstart = S->prevn;
    } else {
        integer ig0 = (nidir == 0) ? 0 : daf_lstltd(intdir, nidir, sclkdp);
        integer iskip = ig0 * 100;
        integer in = numint - iskip;
        if (in > 100) in = 100;
        integer ii = daf_lstled(intvls + (size_t)iskip * sizeof(doublereal), in, sclkdp);
        if (ii == 0) {
            if (ig0 == 0) return 0; /* Unusual segment: delegate to uncached CKR03. */
            start  = daf_read_f64(intvls, (size_t)(iskip - 1));
            nstart = daf_read_f64(intvls, (size_t)iskip);
        } else if (ii == in) {
            start  = daf_read_f64(intvls, (size_t)(iskip + in - 1));
            nstart = (ig0 == nidir) ? (doublereal)DBL_MAX
                                    : daf_read_f64(intvls, (size_t)(iskip + in));
        } else {
            start  = daf_read_f64(intvls, (size_t)(iskip + ii - 1));
            nstart = daf_read_f64(intvls, (size_t)(iskip + ii));
        }
        if (!S) {
            S = (struct spice_state_ckr03_ *)calloc(1, sizeof(*S));
            if (S) {
                S->prevs = -1.0;
                S->prevn = -1.0;
                ctx->s_ckr03_ = S;
            }
        }
        if (S) {
            S->lhand = handle;
            S->lbeg = beg;
            S->lend = end;
            S->prevs = start;
            S->prevn = nstart;
        }
    }

    if (rsclk < nstart) {
        record[0] = lsclk;
        memcpy(record + 1, pkts + (size_t)l_idx * pkt_bytes, pkt_bytes);
        record[8] = rsclk;
        memcpy(record + 9, pkts + (size_t)r_idx * pkt_bytes, pkt_bytes);
        record[16] = sclkdp;
        *found = TRUE_;
    } else {
        doublereal ldiff = sclkdp - lsclk;
        doublereal rdiff = rsclk - sclkdp;
        if (ldiff <= tol || rdiff <= tol) {
            if (ldiff < rdiff) {
                ckr03_fill_single(record, lsclk, pkts + (size_t)l_idx * pkt_bytes,
                                  pkt_bytes, sclkdp, found);
            } else {
                ckr03_fill_single(record, rsclk, pkts + (size_t)r_idx * pkt_bytes,
                                  pkt_bytes, sclkdp, found);
            }
        }
    }
    return 1;
}

static SCTX_NOINLINE int ckr03_slow(SpiceContext *ctx, integer *handle, doublereal *descr,
                                    doublereal *sclkdp, doublereal *tol, logical *needav,
                                    doublereal *record, logical *found) {
    return sctx_ckr03_uncached_(ctx, handle, descr, sclkdp, tol, needav, record, found);
}

int sctx_ckr03_(SpiceContext *ctx, integer *handle, doublereal *descr,
                doublereal *sclkdp, doublereal *tol, logical *needav,
                doublereal *record, logical *found) {
    if (sctx_return_(ctx)) return 0;
    if (ckr03_fast(ctx, *handle, descr, *sclkdp, *tol, *needav, record, found)) {
        return 0;
    }
    return ckr03_slow(ctx, handle, descr, sclkdp, tol, needav, record, found);
}
