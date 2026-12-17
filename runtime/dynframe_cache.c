#include "dynframe_cache.h"
#include "spice_ctx_internal.h"
#include "spice_spicelib_decls.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Pool-counter-validated cache for SPICE parameterized dynamic frame
 * definitions (TWO-VECTOR and OF-DATE families).
 *
 * In upstream SPICELIB, ZZDYNROT / ZZDYNFRM re-construct ~15 kernel-pool
 * variable names and re-hash POOL on every single evaluation epoch.
 * Here we parse each dynamic frame's definition once per kernel-pool
 * generation (checked in O(1) via ctx->s_pool_0_->subctr) and execute the
 * exact same SPICELIB math routines (TWOVEC, ZZTWOVXF, ZZEPRC76, ZZENUT80,
 * ZZMOBLIQ, ZZSPKZP0/1, ZZSPKEZ0/1, ZZREFCH0/1, ZZFRMCH0/1) directly.
 *
 * Any malformed frame, degenerate separation, or rare/exotic option falls
 * back transparently to the original translated ZZDYNROT_UNCACHED_ /
 * ZZDYNFRM_UNCACHED_ routine for 100% identical error messages & coverage.
 */

#define DYN_CACHE_SLOTS    64u
#define DYN_CACHE_MASK     (DYN_CACHE_SLOTS - 1u)
#define DYN_CACHE_MAX_LOAD 40u
#define DYN_CONST_CAPACITY 16
#define DYN_VEC_CAPACITY   32
#define FRAME_J2000        1
#define BODY_EARTH         399
#define DEFAULT_MINSEP     1.0e-3

enum {
    DYN_FALLBACK = 0,
    DYN_TWO_VECTOR,
    DYN_MEAN_EQ,
    DYN_TRUE_EQ,
    DYN_MEAN_EC
};

enum {
    VEC_POS = 1,
    VEC_CONST = 2,
    VEC_VEL = 3
};

enum {
    VEC_FLAG_CAN_CACHE  = 1 << 0, /* VEC_CONST: invariant in J2000 */
    VEC_FLAG_VEL_HAS_LT = 1 << 1  /* VEC_VEL:   abcorr != NONE */
};

typedef struct {
    int8_t axis;        /* 1=X, 2=Y, 3=Z */
    int8_t negate;      /* 0 or 1 */
    int8_t kind;        /* VEC_POS, VEC_CONST, or VEC_VEL */
    uint8_t flags;      /* VEC_FLAG_* */
    uint8_t abcorr_len; /* VEC_POS / VEC_VEL */
    uint8_t velfrm_len; /* VEC_VEL */
    union {
        struct {
            integer targ;
            integer obs;
            char abcorr[8];     /* truncated to 5 chars per zzdynrot.f */
        } pos;
        struct {
            integer targ;
            integer obs;
            integer frid;
            integer frctr;
            integer frcls;
            char abcorr[8];     /* truncated to 5 chars per zzdynrot.f */
            char velfrm[32];
        } vel;
        struct {
            integer frid;
            int8_t vec_slot;    /* index into SpiceDynFrameCache::vecs, or -1 */
            double dirvec[3];   /* immutable original constant vector in frid */
        } cnst;
    } u;
} DynVecSpec;

typedef struct {
    int8_t rot_valid;
    int8_t xf_valid;
    double rot_vec[3];
    double xf_st[6];
} DynConstVec;

typedef struct {
    int8_t rot_valid;
    int8_t xform_valid;
    double rot[9];
    double xform[36];
} DynConstMat;

typedef struct {
    uint32_t gen;
    integer infram;
    integer center;
    integer basfrm;
    int8_t kind;
    int8_t frozen;
    int8_t is_inertial;
    int8_t basfrm_is_inertial;
    int8_t can_cache_const;
    int8_t const_slot;      /* index into SpiceDynFrameCache::consts, or -1 */
    double freeze_et;
    double sin_minsep;
    /* TWO-VECTOR */
    DynVecSpec vec[2];
} DynFrameSpec;

struct SpiceDynFrameCache {
    integer pool_ctr[2];
    int pool_ctr_valid;
    integer bod_ctr[2];
    int bod_ctr_valid;
    integer pck_nft;
    integer pck_next;
    uint32_t gen;
    uint32_t used;
    int const_used;
    int vec_used;
    DynFrameSpec entries[DYN_CACHE_SLOTS];
    DynConstMat consts[DYN_CONST_CAPACITY];
    DynConstVec vecs[DYN_VEC_CAPACITY];
};

SpiceDynFrameCache *spice_dynframe_cache_clone(const SpiceDynFrameCache *src) {
    if (!src) return NULL;
    SpiceDynFrameCache *dst = (SpiceDynFrameCache *)malloc(sizeof(*dst));
    if (!dst) return NULL;
    memcpy(dst, src, sizeof(*dst));
    return dst;
}

void spice_dynframe_cache_destroy(SpiceDynFrameCache *cache) {
    free(cache);
}

static void trim_upper_nospace(const char *ftn, int flen, char *out, size_t cap) {
    size_t n = 0;
    for (int i = 0; i < flen && n + 1 < cap; i++) {
        unsigned char c = (unsigned char)ftn[i];
        if (c != ' ' && c != '\0') {
            out[n++] = (char)toupper(c);
        }
    }
    out[n] = '\0';
}

static void read_pck_state(const SpiceContext *ctx, integer *nft, integer *next) {
    const struct spice_state_pckbsr_0_ *p = ctx->s_pckbsr_0_;
    if (p) {
        *nft = p->nft;
        *next = p->next;
    } else {
        *nft = 0;
        *next = 0;
    }
}

static int counters_unchanged(SpiceContext *ctx, const SpiceDynFrameCache *c) {
    if (!c->pool_ctr_valid) return 0;
    int p_init = 0, b_init = 0;
    integer p_ctr[2], b_ctr[2];
    sctx_read_pool_state(ctx, &p_init, p_ctr);
    if (!p_init || p_ctr[0] != c->pool_ctr[0] || p_ctr[1] != c->pool_ctr[1]) {
        return 0;
    }
    sctx_read_bod_state(ctx, &b_init, b_ctr);
    if (b_init != c->bod_ctr_valid) return 0;
    if (b_init && (b_ctr[0] != c->bod_ctr[0] || b_ctr[1] != c->bod_ctr[1])) {
        return 0;
    }
    integer pck_nft = 0, pck_next = 0;
    read_pck_state(ctx, &pck_nft, &pck_next);
    if (pck_nft != c->pck_nft || pck_next != c->pck_next) {
        return 0;
    }
    return 1;
}

static void sync_counters(SpiceContext *ctx, SpiceDynFrameCache *c) {
    sctx_read_pool_state(ctx, &c->pool_ctr_valid, c->pool_ctr);
    sctx_read_bod_state(ctx, &c->bod_ctr_valid, c->bod_ctr);
    read_pck_state(ctx, &c->pck_nft, &c->pck_next);
}

static inline uint32_t hash_dyn_key(integer infram, integer center) {
    uint32_t x = (uint32_t)infram ^ ((uint32_t)center * 0x9e3779b1u);
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    return x;
}

static void reset_cache_table(SpiceDynFrameCache *c) {
    c->gen++;
    if (c->gen == 0) {
        memset(c->entries, 0, sizeof(c->entries));
        c->gen = 1;
    }
    c->used = 0;
    c->const_used = 0;
    c->vec_used = 0;
}

static SpiceDynFrameCache *get_cache(SpiceContext *ctx) {
    SpiceDynFrameCache *c = ctx->dyn_cache;
    if (!c) {
        c = (SpiceDynFrameCache *)calloc(1, sizeof(*c));
        if (!c) return NULL;
        c->gen = 1;
        ctx->dyn_cache = c;
    }
    if (!counters_unchanged(ctx, c)) {
        reset_cache_table(c);
        sync_counters(ctx, c);
    }
    return c;
}

/* ThinLTO-friendly inline level-0 / level-1 dispatch helpers. */
static inline void call_zzspkzp(SpiceContext *ctx, int level, integer *targ, doublereal *et,
                                char *ref, char *abcorr, integer *obs, doublereal *ptarg,
                                doublereal *lt, ftnlen ref_len, ftnlen abc_len) {
    if (level == 0) sctx_zzspkzp0_(ctx, targ, et, ref, abcorr, obs, ptarg, lt, ref_len, abc_len);
    else            sctx_zzspkzp1_(ctx, targ, et, ref, abcorr, obs, ptarg, lt, ref_len, abc_len);
}

static inline void call_zzspkez(SpiceContext *ctx, int level, integer *targ, doublereal *et,
                                char *ref, char *abcorr, integer *obs, doublereal *starg,
                                doublereal *lt, ftnlen ref_len, ftnlen abc_len) {
    if (level == 0) sctx_zzspkez0_(ctx, targ, et, ref, abcorr, obs, starg, lt, ref_len, abc_len);
    else            sctx_zzspkez1_(ctx, targ, et, ref, abcorr, obs, starg, lt, ref_len, abc_len);
}

static inline void call_zzrefch(SpiceContext *ctx, int level, integer *from, integer *to,
                                doublereal *et, doublereal *rot) {
    if (level == 0) sctx_zzrefch0_(ctx, from, to, et, rot);
    else            sctx_zzrefch1_(ctx, from, to, et, rot);
}

static inline void call_zzfrmch(SpiceContext *ctx, int level, integer *from, integer *to,
                                doublereal *et, doublereal *xf) {
    if (level == 0) sctx_zzfrmch0_(ctx, from, to, et, xf);
    else            sctx_zzfrmch1_(ctx, from, to, et, xf);
}

static inline int call_zzdynrot_uncached(SpiceContext *ctx, int level, integer *infram,
                                         integer *center, doublereal *et,
                                         doublereal *rotate, integer *basfrm) {
    return (level == 0)
        ? sctx_zzdynrot_uncached_(ctx, infram, center, et, rotate, basfrm)
        : sctx_zzdynrt0_uncached_(ctx, infram, center, et, rotate, basfrm);
}

static inline int call_zzdynfrm_uncached(SpiceContext *ctx, int level, integer *infram,
                                         integer *center, doublereal *et,
                                         doublereal *xform, integer *basfrm) {
    return (level == 0)
        ? sctx_zzdynfrm_uncached_(ctx, infram, center, et, xform, basfrm)
        : sctx_zzdynfr0_uncached_(ctx, infram, center, et, xform, basfrm);
}

/* Non-signaling pool lookup matching SPICELIB's FRAME_<id>_<item> / FRAME_<name>_<item>
 * precedence and 32-character pool variable name limit (zzdynbid/vac/vad/oad/oac).
 * Returns:  1 if found (sets var, out_len, out_n, out_dtype),
 *           0 if absent (and at least one candidate name was <= 32 chars),
 *          -1 if both candidate names exceed 32 chars (delegate for VARNAMETOOLONG). */
static int ns_dyn_lookup_var(SpiceContext *ctx, const char *inname, integer infram,
                             const char *item, char var[36], ftnlen *out_len,
                             integer *out_n, char *out_dtype) {
    char tmp[80];
    logical found = FALSE_;
    integer n = 0;
    char dtype[4] = " ";

    int len_id = snprintf(tmp, sizeof(tmp), "FRAME_%d_%s", (int)infram, item);
    if (len_id > 0 && len_id <= 32) {
        sctx_dtpool_(ctx, tmp, &found, &n, dtype, (ftnlen)len_id, 1);
        if (found) {
            memcpy(var, tmp, (size_t)len_id + 1);
            *out_len = (ftnlen)len_id;
            *out_n = n;
            *out_dtype = dtype[0];
            return 1;
        }
    }

    char trimmed[40];
    sctx_trim_ftn_to_c(inname, 32, trimmed, sizeof(trimmed));
    int len_nam = snprintf(tmp, sizeof(tmp), "FRAME_%s_%s", trimmed, item);
    if (len_nam <= 0 || len_nam > 32) {
        return (len_id <= 0 || len_id > 32) ? -1 : 0;
    }
    sctx_dtpool_(ctx, tmp, &found, &n, dtype, (ftnlen)len_nam, 1);
    if (found) {
        memcpy(var, tmp, (size_t)len_nam + 1);
        *out_len = (ftnlen)len_nam;
        *out_n = n;
        *out_dtype = dtype[0];
        return 1;
    }
    return 0;
}

static int ns_dyn_get_char(SpiceContext *ctx, const char *inname, integer infram,
                           const char *item, char *val, size_t val_cap) {
    char var[36], dtype = ' ';
    ftnlen vlen = 0;
    integer one = 1, n = 0;
    logical found = FALSE_;

    if (ns_dyn_lookup_var(ctx, inname, infram, item, var, &vlen, &n, &dtype) != 1 ||
        n != 1 || dtype != 'C') {
        return 0;
    }
    memset(val, ' ', val_cap);
    sctx_gcpool_(ctx, var, &one, &one, &n, val, &found, vlen, (ftnlen)val_cap);
    return (found && n == 1 && !sctx_failed_(ctx)) ? 1 : 0;
}

static int ns_dyn_get_opt_char(SpiceContext *ctx, const char *inname, integer infram,
                               const char *item, char *val, size_t val_cap, int *present) {
    char var[36], dtype = ' ';
    ftnlen vlen = 0;
    integer one = 1, n = 0;
    logical found = FALSE_;

    *present = 0;
    int st = ns_dyn_lookup_var(ctx, inname, infram, item, var, &vlen, &n, &dtype);
    if (st < 0) return 0;
    if (st == 0) return 1;
    if (n != 1 || dtype != 'C') return 0;

    memset(val, ' ', val_cap);
    sctx_gcpool_(ctx, var, &one, &one, &n, val, &found, vlen, (ftnlen)val_cap);
    if (!found || n != 1 || sctx_failed_(ctx)) return 0;
    *present = 1;
    return 1;
}

static int ns_dyn_get_dp(SpiceContext *ctx, const char *inname, integer infram,
                         const char *item, int expected_n, doublereal *vals) {
    char var[36], dtype = ' ';
    ftnlen vlen = 0;
    integer one = 1, room = expected_n, n = 0;
    logical found = FALSE_;

    if (ns_dyn_lookup_var(ctx, inname, infram, item, var, &vlen, &n, &dtype) != 1 ||
        n != expected_n || dtype != 'N') {
        return 0;
    }
    sctx_gdpool_(ctx, var, &one, &room, &n, vals, &found, vlen);
    return (found && n == expected_n && !sctx_failed_(ctx)) ? 1 : 0;
}

static int ns_dyn_get_opt_dp(SpiceContext *ctx, const char *inname, integer infram,
                             const char *item, doublereal *val, int *present) {
    char var[36], dtype = ' ';
    ftnlen vlen = 0;
    integer one = 1, n = 0;
    logical found = FALSE_;

    *present = 0;
    int st = ns_dyn_lookup_var(ctx, inname, infram, item, var, &vlen, &n, &dtype);
    if (st < 0) return 0;
    if (st == 0) return 1;
    if (n != 1 || dtype != 'N') return 0;

    sctx_gdpool_(ctx, var, &one, &one, &n, val, &found, vlen);
    if (!found || n != 1 || sctx_failed_(ctx)) return 0;
    *present = 1;
    return 1;
}

static int ns_dyn_get_frame_id(SpiceContext *ctx, const char *inname, integer infram,
                               const char *item, integer *out_fid) {
    /* Match upstream FRNMLN = 32 character frame-name buffer. */
    char buf[32];
    if (!ns_dyn_get_char(ctx, inname, infram, item, buf, sizeof(buf))) return 0;
    integer fid = 0;
    sctx_namfrm_(ctx, buf, &fid, (ftnlen)sizeof(buf));
    if (fid == 0 || sctx_failed_(ctx)) return 0;
    *out_fid = fid;
    return 1;
}

static int ns_dyn_get_body_id(SpiceContext *ctx, const char *inname, integer infram,
                              const char *item, integer *out_bid) {
    char var[36], dtype = ' ';
    ftnlen vlen = 0;
    integer one = 1, n = 0;
    logical found = FALSE_;

    if (ns_dyn_lookup_var(ctx, inname, infram, item, var, &vlen, &n, &dtype) != 1 || n != 1) {
        return 0;
    }
    if (dtype == 'N') {
        doublereal dv = 0.0;
        sctx_gdpool_(ctx, var, &one, &one, &n, &dv, &found, vlen);
        if (!found || n != 1 || sctx_failed_(ctx)) return 0;
        if (!(dv >= -2147483647.0 && dv <= 2147483647.0)) return 0;
        *out_bid = (integer)(dv >= 0.0 ? (dv + 0.5) : (dv - 0.5));
        return 1;
    }
    if (dtype == 'C') {
        /* Match upstream ZZDYNBID MAXL = 36 character body-name buffer. */
        char buf[36];
        memset(buf, ' ', sizeof(buf));
        sctx_gcpool_(ctx, var, &one, &one, &n, buf, &found, vlen, (ftnlen)sizeof(buf));
        if (!found || n != 1 || sctx_failed_(ctx)) return 0;
        integer bid = 0;
        logical bfnd = FALSE_;
        sctx_bods2c_(ctx, buf, &bid, &bfnd, (ftnlen)sizeof(buf));
        if (!bfnd || sctx_failed_(ctx)) return 0;
        *out_bid = bid;
        return 1;
    }
    return 0;
}

/* Parse SPK aberration correction (truncated to 5 chars per zzdynrot.f). */
static int parse_spk_abcorr5(const char *buf, char out_abcorr[8],
                             uint8_t *out_len, int *out_has_lt) {
    size_t alen = sctx_trim_ftn_to_c(buf, 5, out_abcorr, 8);
    if (alen == 0) return 0;
    char up5[6];
    trim_upper_nospace(buf, 5, up5, sizeof(up5));
    int is_none = (strcmp(up5, "NONE") == 0);
    if (!is_none && strcmp(up5, "LT") != 0 && strcmp(up5, "LT+S") != 0 &&
        strcmp(up5, "CN") != 0 && strcmp(up5, "CN+S") != 0 &&
        strcmp(up5, "XLT") != 0 && strcmp(up5, "XLT+S") != 0 &&
        strcmp(up5, "XCN") != 0 && strcmp(up5, "XCN+S") != 0) {
        return 0;
    }
    *out_len = (uint8_t)alen;
    if (out_has_lt) *out_has_lt = is_none ? 0 : 1;
    return 1;
}

static int parse_dynframe_spec_depth(SpiceContext *ctx, integer infram, integer center,
                                     DynFrameSpec *spec, int depth);

/* Return 1 iff no loaded binary PCK file has any segment for `body` at any epoch. */
static int body_has_no_binary_pck(SpiceContext *ctx, integer body) {
    const struct spice_state_pckbsr_0_ *p = ctx->s_pckbsr_0_;
    if (!p || p->nft == 0) return 1;

    integer handle = 0;
    doublereal descr[5];
    char ident[40];
    logical found = FALSE_;
    doublereal et0 = 0.0;
    sctx_pcksfs_(ctx, &body, &et0, &handle, descr, ident, &found, (ftnlen)sizeof(ident));
    if (sctx_failed_(ctx) || found) return 0;

    p = ctx->s_pckbsr_0_;
    if (!p || p->nft == 0) return 1;
    for (integer i = 0; i < p->nbt; i++) {
        if (p->btbod[i] == body) {
            return (p->btbeg[i] == 0 &&
                    p->bthfs[i] == p->ftnum[p->nft - 1] &&
                    p->btlfs[i] <= p->ftnum[0]) ? 1 : 0;
        }
    }
    return 0;
}

/* Return 1 iff `body` is governed by a text PCK with time-invariant pole RA/DEC
 * (zero rate terms, no nutation terms, and no binary PCK segments). In that case
 * any vector along +/-Z (0, 0, z) in the body-fixed frame is strictly constant in
 * J2000 with zero time derivative. */
static int is_fixed_pole_text_pck(SpiceContext *ctx, integer body) {
    if (!body_has_no_binary_pck(ctx, body)) return 0;

    char var[64];
    integer one = 1, room = 3, n = 0;
    logical found = FALSE_;
    char dtype[4] = " ";
    doublereal vals[3];

    snprintf(var, sizeof(var), "BODY%d_PM", (int)body);
    sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    if (!found || n < 1 || dtype[0] != 'N') return 0;

    snprintf(var, sizeof(var), "BODY%d_POLE_RA", (int)body);
    sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    if (!found || n < 1 || n > 3 || dtype[0] != 'N') return 0;
    vals[0] = vals[1] = vals[2] = 0.0;
    sctx_gdpool_(ctx, var, &one, &room, &n, vals, &found, (ftnlen)strlen(var));
    if (!found || sctx_failed_(ctx) || vals[1] != 0.0 || vals[2] != 0.0) return 0;

    snprintf(var, sizeof(var), "BODY%d_POLE_DEC", (int)body);
    sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    if (!found || n < 1 || n > 3 || dtype[0] != 'N') return 0;
    vals[0] = vals[1] = vals[2] = 0.0;
    sctx_gdpool_(ctx, var, &one, &room, &n, vals, &found, (ftnlen)strlen(var));
    if (!found || sctx_failed_(ctx) || vals[1] != 0.0 || vals[2] != 0.0) return 0;

    if (sctx_bodfnd_(ctx, &body, "NUT_PREC_RA", 11)) return 0;
    if (sctx_bodfnd_(ctx, &body, "NUT_PREC_DEC", 12)) return 0;
    if (sctx_bodfnd_(ctx, &body, "NUT_PREC_PM", 11)) return 0;
    integer refid = sctx_zzbodbry_(ctx, &body);
    if (sctx_bodfnd_(ctx, &refid, "NUT_PREC_ANGLES", 15)) return 0;
    if (sctx_failed_(ctx)) return 0;

    return 1;
}

/* Return 1 iff `dirvec` expressed in `frid` (with abcorr == NONE) is guaranteed to
 * transform to a strictly time-invariant vector (zero derivative) in J2000. */
static int ns_is_const_vec_in_j2000(SpiceContext *ctx, integer frid,
                                    const double dirvec[3], int depth) {
    if (depth > 2) return 0;
    if (frid == FRAME_J2000) return 1;

    integer cent = 0, frclss = 0, clssid = 0;
    logical found = FALSE_;
    sctx_frinfo_(ctx, &frid, &cent, &frclss, &clssid, &found);
    if (!found || sctx_failed_(ctx)) return 0;

    if (frclss == 1) {
        /* Inertial frame (e.g. ECLIPJ2000). */
        return 1;
    }
    if (frclss == 2) {
        /* Body-fixed PCK frame: +/-Z axis is invariant iff pole RA/DEC are constant. */
        if (dirvec[0] == 0.0 && dirvec[1] == 0.0 && is_fixed_pole_text_pck(ctx, clssid)) {
            return 1;
        }
        return 0;
    }
    if (frclss == 5) {
        /* Dynamic frame (e.g. frozen EARTH_MECL_MEQX_J2000, SOLO_GAE, SOLO_HCI). */
        DynFrameSpec sub;
        if (parse_dynframe_spec_depth(ctx, frid, cent, &sub, depth + 1) && sub.can_cache_const) {
            return 1;
        }
        return 0;
    }
    return 0;
}

/* Parse a dynamic frame definition from POOL into `spec` without ever calling SIGERR.
 * Returns 1 if parsed into a fast-path spec, 0 to delegate cleanly to *_uncached_. */
static int parse_dynframe_spec_depth(SpiceContext *ctx, integer infram, integer center,
                                     DynFrameSpec *spec, int depth) {
    memset(spec, 0, sizeof(*spec));
    spec->infram = infram;
    spec->center = center;
    spec->kind = DYN_FALLBACK;
    spec->const_slot = -1;

    char inname[32];
    memset(inname, ' ', sizeof(inname));
    sctx_frmnam_(ctx, &infram, inname, (ftnlen)sizeof(inname));
    if (sctx_failed_(ctx) || inname[0] == ' ') return 0;

    integer basfrm = 0;
    if (!ns_dyn_get_frame_id(ctx, inname, infram, "RELATIVE", &basfrm)) return 0;
    spec->basfrm = basfrm;

    char basnam[32];
    memset(basnam, ' ', sizeof(basnam));
    sctx_frmnam_(ctx, &basfrm, basnam, (ftnlen)sizeof(basnam));
    integer irf = 0;
    sctx_irfnum_(ctx, basnam, &irf, (ftnlen)sizeof(basnam));
    spec->basfrm_is_inertial = (irf > 0);

    char buf[80];
    char clean[80];

    if (!ns_dyn_get_char(ctx, inname, infram, "DEF_STYLE", buf, sizeof(buf))) return 0;
    trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));
    if (strcmp(clean, "PARAMETERIZED") != 0) return 0;

    if (!ns_dyn_get_char(ctx, inname, infram, "FAMILY", buf, sizeof(buf))) return 0;
    trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));

    int is_meaneq = (strcmp(clean, "MEAN_EQUATOR_AND_EQUINOX_OF_DATE") == 0);
    int is_trueeq = (strcmp(clean, "TRUE_EQUATOR_AND_EQUINOX_OF_DATE") == 0);
    int is_meanec = (strcmp(clean, "MEAN_ECLIPTIC_AND_EQUINOX_OF_DATE") == 0);
    int is_2vec   = (strcmp(clean, "TWO-VECTOR") == 0);
    int is_ofdate = is_meaneq || is_trueeq || is_meanec;

    if (!is_ofdate && !is_2vec) return 0;

    /* Freeze epoch & rotation state checks (exact same validation as ZZDYNROT/FRM) */
    int frozen = 0;
    doublereal freeze_et = 0.0;
    if (!ns_dyn_get_opt_dp(ctx, inname, infram, "FREEZE_EPOCH", &freeze_et, &frozen)) return 0;
    if (frozen && !isfinite(freeze_et)) return 0;
    spec->frozen = frozen;
    spec->freeze_et = freeze_et;

    int has_rotsta = 0;
    if (!ns_dyn_get_opt_char(ctx, inname, infram, "ROTATION_STATE", buf, sizeof(buf), &has_rotsta)) return 0;

    if (has_rotsta) {
        trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));
        if (strcmp(clean, "INERTIAL") == 0) {
            spec->is_inertial = 1;
        } else if (strcmp(clean, "ROTATING") == 0) {
            spec->is_inertial = 0;
        } else {
            return 0; /* let uncached signal SPICE(NOTSUPPORTED) */
        }
    }
    if (spec->frozen && has_rotsta) return 0; /* SPICE(FRAMEDEFERROR) */
    if (is_ofdate && !spec->frozen && !has_rotsta) return 0; /* SPICE(FRAMEDEFERROR) */

    if (is_ofdate) {
        integer earth_id = 0;
        logical earth_found = FALSE_;
        sctx_bods2c_(ctx, "EARTH", &earth_id, &earth_found, 5);
        if (sctx_failed_(ctx) || !earth_found || earth_id != BODY_EARTH || center != earth_id) return 0;
        if (!ns_dyn_get_char(ctx, inname, infram, "PREC_MODEL", buf, sizeof(buf))) return 0;
        trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));
        if (strcmp(clean, "EARTH_IAU_1976") != 0) return 0;

        if (is_trueeq) {
            if (!ns_dyn_get_char(ctx, inname, infram, "NUT_MODEL", buf, sizeof(buf))) return 0;
            trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));
            if (strcmp(clean, "EARTH_IAU_1980") != 0) return 0;
            spec->kind = DYN_TRUE_EQ;
        } else if (is_meanec) {
            if (!ns_dyn_get_char(ctx, inname, infram, "OBLIQ_MODEL", buf, sizeof(buf))) return 0;
            trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));
            if (strcmp(clean, "EARTH_IAU_1980") != 0) return 0;
            spec->kind = DYN_MEAN_EC;
        } else {
            spec->kind = DYN_MEAN_EQ;
        }
        spec->can_cache_const = (spec->frozen && spec->basfrm_is_inertial) ? 1 : 0;
        return 1;
    }

    /* TWO-VECTOR family (upstream NAIF keywords: PRI_RA/PRI_DEC, SEC_RA/SEC_DEC) */
    static const char *const KW_AXIS[2]   = { "PRI_AXIS",       "SEC_AXIS" };
    static const char *const KW_VDEF[2]   = { "PRI_VECTOR_DEF", "SEC_VECTOR_DEF" };
    static const char *const KW_TARG[2]   = { "PRI_TARGET",     "SEC_TARGET" };
    static const char *const KW_OBS[2]    = { "PRI_OBSERVER",   "SEC_OBSERVER" };
    static const char *const KW_ABCORR[2] = { "PRI_ABCORR",     "SEC_ABCORR" };
    static const char *const KW_FRAME[2]  = { "PRI_FRAME",      "SEC_FRAME" };
    static const char *const KW_SPEC[2]   = { "PRI_SPEC",       "SEC_SPEC" };
    static const char *const KW_VEC[2]    = { "PRI_VECTOR",     "SEC_VECTOR" };
    static const char *const KW_UNITS[2]  = { "PRI_UNITS",      "SEC_UNITS" };
    static const char *const KW_LON[2]    = { "PRI_LONGITUDE",  "SEC_LONGITUDE" };
    static const char *const KW_LAT[2]    = { "PRI_LATITUDE",   "SEC_LATITUDE" };
    static const char *const KW_RA[2]     = { "PRI_RA",         "SEC_RA" };
    static const char *const KW_DEC[2]    = { "PRI_DEC",        "SEC_DEC" };

    for (int i = 0; i < 2; i++) {
        DynVecSpec *vs = &spec->vec[i];

        if (!ns_dyn_get_char(ctx, inname, infram, KW_AXIS[i], buf, sizeof(buf))) return 0;
        trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));
        vs->negate = (clean[0] == '-') ? 1 : 0;
        const char *ax = (clean[0] == '-' || clean[0] == '+') ? clean + 1 : clean;
        if (strcmp(ax, "X") == 0)      vs->axis = 1;
        else if (strcmp(ax, "Y") == 0) vs->axis = 2;
        else if (strcmp(ax, "Z") == 0) vs->axis = 3;
        else return 0;

        if (!ns_dyn_get_char(ctx, inname, infram, KW_VDEF[i], buf, sizeof(buf))) return 0;
        trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));

        if (strcmp(clean, "OBSERVER_TARGET_POSITION") == 0) {
            vs->kind = VEC_POS;
            if (!ns_dyn_get_body_id(ctx, inname, infram, KW_TARG[i], &vs->u.pos.targ)) return 0;
            if (!ns_dyn_get_body_id(ctx, inname, infram, KW_OBS[i], &vs->u.pos.obs)) return 0;
            if (!ns_dyn_get_char(ctx, inname, infram, KW_ABCORR[i], buf, sizeof(buf))) return 0;
            if (!parse_spk_abcorr5(buf, vs->u.pos.abcorr, &vs->abcorr_len, NULL)) return 0;
        } else if (strcmp(clean, "CONSTANT") == 0) {
            vs->kind = VEC_CONST;
            vs->u.cnst.vec_slot = -1;
            if (!ns_dyn_get_frame_id(ctx, inname, infram, KW_FRAME[i], &vs->u.cnst.frid)) return 0;

            int has_abc = 0;
            if (!ns_dyn_get_opt_char(ctx, inname, infram, KW_ABCORR[i], buf, sizeof(buf), &has_abc)) return 0;
            if (has_abc) {
                trim_upper_nospace(buf, 5, clean, sizeof(clean));
                if (strcmp(clean, "NONE") != 0) return 0; /* rare LT/S on constant vector -> fallback */
            }

            if (!ns_dyn_get_char(ctx, inname, infram, KW_SPEC[i], buf, sizeof(buf))) return 0;
            trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));

            if (strcmp(clean, "RECTANGULAR") == 0) {
                if (!ns_dyn_get_dp(ctx, inname, infram, KW_VEC[i], 3, vs->u.cnst.dirvec)) return 0;
            } else if (strcmp(clean, "LATITUDINAL") == 0 || strcmp(clean, "RA/DEC") == 0) {
                int is_lat = (strcmp(clean, "LATITUDINAL") == 0);
                char units[40];
                if (!ns_dyn_get_char(ctx, inname, infram, KW_UNITS[i], units, sizeof(units))) return 0;
                char uclean[40];
                trim_upper_nospace(units, (int)sizeof(units), uclean, sizeof(uclean));
                if (strcmp(uclean, "RADIANS") != 0 && strcmp(uclean, "DEGREES") != 0 &&
                    strcmp(uclean, "ARCSECONDS") != 0 && strcmp(uclean, "ARCMINUTES") != 0 &&
                    strcmp(uclean, "HOURANGLE") != 0 && strcmp(uclean, "MINUTEANGLE") != 0 &&
                    strcmp(uclean, "SECONDANGLE") != 0) {
                    return 0;
                }
                doublereal a1 = 0.0, a2 = 0.0, r1 = 0.0, r2 = 0.0, unit_r = 1.0;
                const char *k1 = is_lat ? KW_LON[i] : KW_RA[i];
                const char *k2 = is_lat ? KW_LAT[i] : KW_DEC[i];
                if (!ns_dyn_get_dp(ctx, inname, infram, k1, 1, &a1)) return 0;
                if (!ns_dyn_get_dp(ctx, inname, infram, k2, 1, &a2)) return 0;
                sctx_convrt_(ctx, &a1, units, "RADIANS", &r1, (ftnlen)sizeof(units), (ftnlen)7);
                sctx_convrt_(ctx, &a2, units, "RADIANS", &r2, (ftnlen)sizeof(units), (ftnlen)7);
                if (sctx_failed_(ctx)) return 0;
                sctx_latrec_(ctx, &unit_r, &r1, &r2, vs->u.cnst.dirvec);
            } else {
                return 0;
            }
            if (vs->u.cnst.frid != FRAME_J2000 &&
                ns_is_const_vec_in_j2000(ctx, vs->u.cnst.frid, vs->u.cnst.dirvec, depth)) {
                vs->flags |= VEC_FLAG_CAN_CACHE;
            }
        } else if (strcmp(clean, "OBSERVER_TARGET_VELOCITY") == 0) {
            vs->kind = VEC_VEL;
            int has_lt = 0;
            if (!ns_dyn_get_body_id(ctx, inname, infram, KW_TARG[i], &vs->u.vel.targ)) return 0;
            if (!ns_dyn_get_body_id(ctx, inname, infram, KW_OBS[i], &vs->u.vel.obs)) return 0;
            if (!ns_dyn_get_char(ctx, inname, infram, KW_ABCORR[i], buf, sizeof(buf))) return 0;
            if (!parse_spk_abcorr5(buf, vs->u.vel.abcorr, &vs->abcorr_len, &has_lt)) return 0;
            if (has_lt) vs->flags |= VEC_FLAG_VEL_HAS_LT;
            if (!ns_dyn_get_frame_id(ctx, inname, infram, KW_FRAME[i], &vs->u.vel.frid)) return 0;
            char fbuf[32];
            memset(fbuf, ' ', sizeof(fbuf));
            sctx_frmnam_(ctx, &vs->u.vel.frid, fbuf, (ftnlen)sizeof(fbuf));
            vs->velfrm_len = (uint8_t)sctx_trim_ftn_to_c(fbuf, (ftnlen)sizeof(fbuf),
                                                         vs->u.vel.velfrm, sizeof(vs->u.vel.velfrm));
            if (vs->velfrm_len == 0 || sctx_failed_(ctx)) return 0;
            integer clssid = 0;
            logical ffnd = FALSE_;
            sctx_frinfo_(ctx, &vs->u.vel.frid, &vs->u.vel.frctr, &vs->u.vel.frcls, &clssid, &ffnd);
            if (!ffnd || sctx_failed_(ctx)) return 0;
        } else {
            return 0; /* TARGET_NEAR_POINT -> fallback */
        }
    }

    int has_sep = 0;
    doublereal minsep = DEFAULT_MINSEP;
    if (!ns_dyn_get_opt_dp(ctx, inname, infram, "ANGLE_SEP_TOL", &minsep, &has_sep)) return 0;
    if (!has_sep) minsep = DEFAULT_MINSEP;
    if (!isfinite(minsep)) return 0;
    spec->sin_minsep = sin(minsep);
    spec->kind = DYN_TWO_VECTOR;
    if (spec->basfrm_is_inertial &&
        spec->vec[0].kind == VEC_CONST && spec->vec[1].kind == VEC_CONST &&
        (spec->vec[0].u.cnst.frid == FRAME_J2000 || (spec->vec[0].flags & VEC_FLAG_CAN_CACHE)) &&
        (spec->vec[1].u.cnst.frid == FRAME_J2000 || (spec->vec[1].flags & VEC_FLAG_CAN_CACHE))) {
        spec->can_cache_const = 1;
    }
    return 1;
}

static int parse_dynframe_spec(SpiceContext *ctx, integer infram, integer center, DynFrameSpec *spec) {
    return parse_dynframe_spec_depth(ctx, infram, center, spec, 0);
}

static DynFrameSpec *valid_entry_at(SpiceContext *ctx, uint32_t slot, uint32_t gen) {
    SpiceDynFrameCache *c = ctx->dyn_cache;
    if (!c || c->gen != gen || slot >= DYN_CACHE_SLOTS || !counters_unchanged(ctx, c)) {
        return NULL;
    }
    DynFrameSpec *e = &c->entries[slot];
    return (e->gen == gen) ? e : NULL;
}

static DynConstVec *ensure_vec_slot(SpiceContext *ctx, DynFrameSpec *e, int vec_idx) {
    SpiceDynFrameCache *c = ctx->dyn_cache;
    if (!c || !e || e->kind != DYN_TWO_VECTOR) return NULL;
    DynVecSpec *vs = &e->vec[vec_idx];
    if (vs->kind != VEC_CONST || !(vs->flags & VEC_FLAG_CAN_CACHE)) return NULL;
    if (vs->u.cnst.vec_slot < 0) {
        if (c->vec_used >= DYN_VEC_CAPACITY) return NULL;
        int slot = c->vec_used++;
        memset(&c->vecs[slot], 0, sizeof(c->vecs[slot]));
        vs->u.cnst.vec_slot = (int8_t)slot;
    }
    return &c->vecs[vs->u.cnst.vec_slot];
}

static void store_cached_j2000_rot(SpiceContext *ctx, uint32_t slot, uint32_t gen,
                                   int vec_idx, const double v[3]) {
    DynFrameSpec *e = valid_entry_at(ctx, slot, gen);
    DynConstVec *vc = ensure_vec_slot(ctx, e, vec_idx);
    if (vc) {
        memcpy(vc->rot_vec, v, 3 * sizeof(double));
        vc->rot_valid = 1;
    }
}

static void store_cached_j2000_xf(SpiceContext *ctx, uint32_t slot, uint32_t gen,
                                  int vec_idx, const double st[6]) {
    DynFrameSpec *e = valid_entry_at(ctx, slot, gen);
    DynConstVec *vc = ensure_vec_slot(ctx, e, vec_idx);
    if (vc) {
        memcpy(vc->xf_st, st, 6 * sizeof(double));
        vc->xf_valid = 1;
    }
}

static DynConstMat *ensure_const_slot(SpiceContext *ctx, DynFrameSpec *e) {
    SpiceDynFrameCache *c = ctx->dyn_cache;
    if (!c || !e || !e->can_cache_const) return NULL;
    if (e->const_slot < 0) {
        if (c->const_used >= DYN_CONST_CAPACITY) return NULL;
        int slot = c->const_used++;
        memset(&c->consts[slot], 0, sizeof(c->consts[slot]));
        e->const_slot = (int8_t)slot;
    }
    return &c->consts[e->const_slot];
}

static void store_cached_const_rot(SpiceContext *ctx, uint32_t slot, uint32_t gen,
                                   const doublereal rot[9]) {
    DynFrameSpec *e = valid_entry_at(ctx, slot, gen);
    DynConstMat *cm = ensure_const_slot(ctx, e);
    if (cm) {
        memcpy(cm->rot, rot, 9 * sizeof(doublereal));
        cm->rot_valid = 1;
    }
}

static void store_cached_const_xform(SpiceContext *ctx, uint32_t slot, uint32_t gen,
                                     const doublereal xf[36]) {
    DynFrameSpec *e = valid_entry_at(ctx, slot, gen);
    DynConstMat *cm = ensure_const_slot(ctx, e);
    if (cm) {
        memcpy(cm->xform, xf, 36 * sizeof(doublereal));
        cm->xform_valid = 1;
    }
}

static SCTX_NOINLINE const DynFrameSpec *parse_and_insert(SpiceContext *ctx,
                                                          integer infram, integer center) {
    DynFrameSpec parsed;
    int ok = parse_dynframe_spec(ctx, infram, center, &parsed);
    if (sctx_failed_(ctx)) {
        /* Never cache a fallback entry when an error occurred during parsing. */
        return NULL;
    }
    if (!ok) {
        /* Cache a negative DYN_FALLBACK entry for this (pool, body, pck) generation so
         * unsupported dynamic frames (e.g. TARGET_NEAR_POINT) skip re-parsing on every call. */
        memset(&parsed, 0, sizeof(parsed));
        parsed.infram = infram;
        parsed.center = center;
        parsed.kind = DYN_FALLBACK;
        parsed.const_slot = -1;
    }

    /* Re-fetch cache in case parse triggered pool/pck initialization. */
    SpiceDynFrameCache *c = get_cache(ctx);
    if (!c) return NULL;
    if (c->used >= DYN_CACHE_MAX_LOAD) {
        reset_cache_table(c);
    }
    uint32_t g = c->gen;
    parsed.gen = g;
    uint32_t idx = hash_dyn_key(infram, center) & DYN_CACHE_MASK;
    for (uint32_t probe = 0; probe < DYN_CACHE_SLOTS; probe++) {
        DynFrameSpec *sl = &c->entries[(idx + probe) & DYN_CACHE_MASK];
        if (sl->gen != g) {
            *sl = parsed;
            c->used++;
            sync_counters(ctx, c);
            return sl;
        }
        if (sl->infram == infram && sl->center == center) {
            *sl = parsed;
            sync_counters(ctx, c);
            return sl;
        }
    }
    return NULL;
}

static inline const DynFrameSpec *lookup_or_parse(SpiceContext *ctx,
                                                  integer infram, integer center) {
    SpiceDynFrameCache *c = ctx->dyn_cache;
    if (c && counters_unchanged(ctx, c)) {
        uint32_t g = c->gen;
        uint32_t idx = hash_dyn_key(infram, center) & DYN_CACHE_MASK;
        for (uint32_t probe = 0; probe < DYN_CACHE_SLOTS; probe++) {
            const DynFrameSpec *sl = &c->entries[(idx + probe) & DYN_CACHE_MASK];
            if (sl->gen != g) break;
            if (sl->infram == infram && sl->center == center) {
                return sl;
            }
        }
    }
    return parse_and_insert(ctx, infram, center);
}

/* -------------------------------------------------------------------------
 * Fast cached 3x3 rotation evaluation (ZZDYNROT / ZZDYNRT0)
 * ------------------------------------------------------------------------- */

static int eval_vel_epoch(SpiceContext *ctx, int level, const DynVecSpec *vs,
                          doublereal t0, doublereal *vet_out) {
    doublereal vet = t0;
    if ((vs->flags & VEC_FLAG_VEL_HAS_LT) && vs->u.vel.frcls != 1) {
        integer frctr = vs->u.vel.frctr;
        integer obs = vs->u.vel.obs;
        doublereal ctrpos[3], vflt = 0.0;
        call_zzspkzp(ctx, level, &frctr, &t0, "J2000", (char *)vs->u.vel.abcorr, &obs,
                     ctrpos, &vflt, (ftnlen)5, vs->abcorr_len);
        sctx_zzcorepc_(ctx, (char *)vs->u.vel.abcorr, &t0, &vflt, &vet, vs->abcorr_len);
        if (sctx_failed_(ctx)) return 0;
    }
    *vet_out = vet;
    return 1;
}

static SCTX_NOINLINE int eval_dynrot_vel(SpiceContext *ctx, int level, const DynVecSpec *vs,
                                         doublereal t0, doublereal out_v[3]) {
    integer targ = vs->u.vel.targ, obs = vs->u.vel.obs;
    integer j2000 = FRAME_J2000;
    doublereal stemp[6], lt = 0.0;
    call_zzspkez(ctx, level, &targ, &t0, (char *)vs->u.vel.velfrm, (char *)vs->u.vel.abcorr, &obs,
                 stemp, &lt, vs->velfrm_len, vs->abcorr_len);
    if (sctx_failed_(ctx)) return 0;
    sctx_vhat_(ctx, &stemp[3], out_v);

    doublereal vet = t0;
    if (!eval_vel_epoch(ctx, level, vs, t0, &vet)) return 0;

    if (vs->u.vel.frid != FRAME_J2000) {
        integer frid = vs->u.vel.frid;
        doublereal r2000[9], ptemp[3];
        call_zzrefch(ctx, level, &frid, &j2000, &vet, r2000);
        if (sctx_failed_(ctx)) return 0;
        sctx_mxv_(ctx, r2000, out_v, ptemp);
        memcpy(out_v, ptemp, 3 * sizeof(double));
    }
    return 1;
}

static int eval_dynrot_ofdate(SpiceContext *ctx, int level, const DynFrameSpec *spec,
                              uint32_t slot, doublereal *et, doublereal *rotate, integer *basfrm) {
    uint32_t gen = spec->gen;
    integer bf = spec->basfrm;
    int kind = spec->kind;
    int can_cache_const = spec->can_cache_const;
    doublereal t0 = spec->frozen ? spec->freeze_et : *et;
    integer j2000 = FRAME_J2000;

    const char *rname = (level == 0) ? "ZZDYNROT" : "ZZDYNRT0";
    int trace = !ctx->trace_off;
    if (trace) sctx_chkin_(ctx, (char *)rname, 8);

    *basfrm = bf;

    doublereal precxf[36], rprec[9], rtemp[9];
    doublereal *dst = (bf == FRAME_J2000) ? rotate : rtemp;
    sctx_zzeprc76_(ctx, &t0, precxf);
    /* Extract top-left 3x3 of 6x6 column-major PRECXF */
    memcpy(rprec + 0, precxf + 0,  3 * sizeof(double));
    memcpy(rprec + 3, precxf + 6,  3 * sizeof(double));
    memcpy(rprec + 6, precxf + 12, 3 * sizeof(double));

    if (kind == DYN_MEAN_EQ) {
        sctx_xpose_(ctx, rprec, dst);
    } else if (kind == DYN_TRUE_EQ) {
        doublereal nutxf[36], rnut[9], rinv[9];
        sctx_zzenut80_(ctx, &t0, nutxf);
        memcpy(rnut + 0, nutxf + 0,  3 * sizeof(double));
        memcpy(rnut + 3, nutxf + 6,  3 * sizeof(double));
        memcpy(rnut + 6, nutxf + 12, 3 * sizeof(double));
        sctx_mxm_(ctx, rnut, rprec, rinv);
        sctx_xpose_(ctx, rinv, dst);
    } else { /* DYN_MEAN_EC */
        doublereal mob = 0.0, dmob = 0.0, zero = 0.0;
        integer a1 = 1, a3 = 3;
        doublereal oblr[9], rinv[9];
        sctx_zzmobliq_(ctx, &t0, &mob, &dmob);
        sctx_eul2m_(ctx, &zero, &zero, &mob, &a1, &a3, &a1, oblr);
        sctx_mxm_(ctx, oblr, rprec, rinv);
        sctx_xpose_(ctx, rinv, dst);
    }

    if (bf != FRAME_J2000) {
        doublereal r2000[9];
        call_zzrefch(ctx, level, &j2000, &bf, &t0, r2000);
        if (sctx_failed_(ctx)) goto done;
        sctx_mxm_(ctx, r2000, rtemp, rotate);
    }
    if (can_cache_const && !sctx_failed_(ctx)) {
        store_cached_const_rot(ctx, slot, gen, rotate);
    }
done:
    if (trace) sctx_chkout_(ctx, (char *)rname, 8);
    return 0;
}

static int eval_dynrot(SpiceContext *ctx, int level, integer *infram, integer *center,
                       doublereal *et, doublereal *rotate, integer *basfrm) {
    if (sctx_return_(ctx)) return 0;
    if (sctx_failed_(ctx)) {
        return call_zzdynrot_uncached(ctx, level, infram, center, et, rotate, basfrm);
    }

    const DynFrameSpec *spec = lookup_or_parse(ctx, *infram, *center);
    if (!spec || spec->kind == DYN_FALLBACK || (!spec->frozen && !isfinite(*et))) {
        return call_zzdynrot_uncached(ctx, level, infram, center, et, rotate, basfrm);
    }

    if (spec->const_slot >= 0) {
        const DynConstMat *cm = &ctx->dyn_cache->consts[spec->const_slot];
        if (cm->rot_valid) {
            *basfrm = spec->basfrm;
            memcpy(rotate, cm->rot, 9 * sizeof(doublereal));
            return 0;
        }
    }

    uint32_t slot = (uint32_t)(spec - ctx->dyn_cache->entries);
    if (spec->kind != DYN_TWO_VECTOR) {
        return eval_dynrot_ofdate(ctx, level, spec, slot, et, rotate, basfrm);
    }

    /* Copy compact spec locally in case recursive evaluation resets the hash table. */
    DynFrameSpec s = *spec;
    const char *rname = (level == 0) ? "ZZDYNROT" : "ZZDYNRT0";
    int trace = !ctx->trace_off;
    if (trace) sctx_chkin_(ctx, (char *)rname, 8);

    *basfrm = s.basfrm;
    doublereal t0 = s.frozen ? s.freeze_et : *et;
    integer j2000 = FRAME_J2000;

    doublereal v[2][3];
    for (int i = 0; i < 2; i++) {
        const DynVecSpec *vs = &s.vec[i];
        if (vs->kind == VEC_POS) {
            integer targ = vs->u.pos.targ, obs = vs->u.pos.obs;
            doublereal lt = 0.0;
            call_zzspkzp(ctx, level, &targ, &t0, "J2000", (char *)vs->u.pos.abcorr, &obs,
                         v[i], &lt, (ftnlen)5, vs->abcorr_len);
            if (sctx_failed_(ctx)) goto done;
        } else if (vs->kind == VEC_VEL) {
            if (!eval_dynrot_vel(ctx, level, vs, t0, v[i])) goto done;
        } else {
            if (vs->u.cnst.frid == FRAME_J2000) {
                memcpy(v[i], vs->u.cnst.dirvec, 3 * sizeof(double));
            } else {
                const SpiceDynFrameCache *dc = ctx->dyn_cache;
                if (vs->u.cnst.vec_slot >= 0 && dc && dc->gen == s.gen &&
                    dc->vecs[vs->u.cnst.vec_slot].rot_valid) {
                    memcpy(v[i], dc->vecs[vs->u.cnst.vec_slot].rot_vec, 3 * sizeof(double));
                } else {
                    integer frid = vs->u.cnst.frid;
                    doublereal r2000[9];
                    call_zzrefch(ctx, level, &frid, &j2000, &t0, r2000);
                    if (sctx_failed_(ctx)) goto done;
                    doublereal dv[3] = {
                        vs->u.cnst.dirvec[0], vs->u.cnst.dirvec[1], vs->u.cnst.dirvec[2]
                    };
                    sctx_mxv_(ctx, r2000, dv, v[i]);
                    if (vs->flags & VEC_FLAG_CAN_CACHE) {
                        store_cached_j2000_rot(ctx, slot, s.gen, i, v[i]);
                    }
                }
            }
        }
        if (vs->negate) {
            v[i][0] = -v[i][0];
            v[i][1] = -v[i][1];
            v[i][2] = -v[i][2];
        }
    }

    doublereal sep = sctx_vsep_(ctx, v[0], v[1]);
    if (sin(sep) < s.sin_minsep) {
        if (trace) sctx_chkout_(ctx, (char *)rname, 8);
        /* Delegate degenerate case to uncached for exact SPICE(DEGENERATECASE) message. */
        return call_zzdynrot_uncached(ctx, level, infram, center, et, rotate, basfrm);
    }

    integer ax0 = s.vec[0].axis, ax1 = s.vec[1].axis;
    doublereal rinv[9];
    sctx_twovec_(ctx, v[0], &ax0, v[1], &ax1, rinv);
    if (sctx_failed_(ctx)) goto done;
    sctx_xpose_(ctx, rinv, rotate);

    if (s.basfrm != FRAME_J2000) {
        doublereal rtemp[9], r2000[9];
        memcpy(rtemp, rotate, sizeof(rtemp));
        integer bf = s.basfrm;
        call_zzrefch(ctx, level, &j2000, &bf, &t0, r2000);
        if (sctx_failed_(ctx)) goto done;
        sctx_mxm_(ctx, r2000, rtemp, rotate);
    }
    if (s.can_cache_const && !sctx_failed_(ctx)) {
        store_cached_const_rot(ctx, slot, s.gen, rotate);
    }
done:
    if (trace) sctx_chkout_(ctx, (char *)rname, 8);
    return 0;
}

/* -------------------------------------------------------------------------
 * Fast cached 6x6 state-transform evaluation (ZZDYNFRM / ZZDYNFR0)
 * ------------------------------------------------------------------------- */

static void zero_deriv_block_6x6(doublereal xform[36]) {
    /* Column-major 6x6: columns 0..2, rows 3..5 are the lower-left 3x3 block. */
    for (int col = 0; col < 3; col++) {
        xform[col * 6 + 3] = 0.0;
        xform[col * 6 + 4] = 0.0;
        xform[col * 6 + 5] = 0.0;
    }
}

static SCTX_NOINLINE int eval_dynfrm_vel(SpiceContext *ctx, int level, const DynVecSpec *vs,
                                         doublereal t0, doublereal out_st[6]) {
    integer targ = vs->u.vel.targ, obs = vs->u.vel.obs;
    integer j2000 = FRAME_J2000;
    integer six = 6;
    /* Matches upstream zzdynfrm.f: DELTA = MAX(1.D0, (2.D0**(-27)) * T0). */
    doublereal delta = t0 * (1.0 / 134217728.0);
    if (delta < 1.0) delta = 1.0;
    doublereal tarray[3] = { t0 - delta, t0, t0 + delta };
    doublereal varray[9];
    for (int j = 0; j < 3; j++) {
        doublereal stemp[6], lt = 0.0;
        call_zzspkez(ctx, level, &targ, &tarray[j], (char *)vs->u.vel.velfrm,
                     (char *)vs->u.vel.abcorr, &obs, stemp, &lt,
                     vs->velfrm_len, vs->abcorr_len);
        if (sctx_failed_(ctx)) return 0;
        sctx_vhat_(ctx, &stemp[3], &varray[j * 3]);
    }
    integer three = 3;
    doublereal acc[3];
    sctx_qderiv_(ctx, &three, &varray[0], &varray[6], &delta, acc);
    memcpy(&out_st[0], &varray[3], 3 * sizeof(double));
    memcpy(&out_st[3], acc, 3 * sizeof(double));

    doublereal vet = t0;
    if (!eval_vel_epoch(ctx, level, vs, t0, &vet)) return 0;

    if (vs->u.vel.frid != FRAME_J2000) {
        integer frid = vs->u.vel.frid;
        doublereal xf2000[36], stemp[6];
        call_zzfrmch(ctx, level, &frid, &j2000, &vet, xf2000);
        if (sctx_failed_(ctx)) return 0;
        sctx_mxvg_(ctx, xf2000, out_st, &six, &six, stemp);
        memcpy(out_st, stemp, sizeof(stemp));
    }
    return 1;
}

static SCTX_NOINLINE void apply_inertial_noninertial_base(SpiceContext *ctx, int level,
                                                          integer bf, doublereal t0,
                                                          doublereal xform[36]) {
    integer j2000 = FRAME_J2000;
    integer six = 6;
    doublereal xf2000[36], xftemp[36], xfinv[36], xout[36];
    call_zzfrmch(ctx, level, &bf, &j2000, &t0, xf2000);
    if (sctx_failed_(ctx)) return;
    sctx_mxmg_(ctx, xf2000, xform, &six, &six, &six, xftemp);
    zero_deriv_block_6x6(xftemp);
    sctx_invstm_(ctx, xf2000, xfinv);
    sctx_mxmg_(ctx, xfinv, xftemp, &six, &six, &six, xout);
    for (int col = 0; col < 3; col++) {
        memcpy(xform + col * 6 + 3, xout + col * 6 + 3, 3 * sizeof(double));
    }
}

static SCTX_NOINLINE int eval_dynfrm_ofdate(SpiceContext *ctx, int level, const DynFrameSpec *spec,
                                            uint32_t slot, doublereal *et, doublereal *xform,
                                            integer *basfrm) {
    uint32_t gen = spec->gen;
    integer bf = spec->basfrm;
    int kind = spec->kind;
    int frozen = spec->frozen;
    int is_inertial = spec->is_inertial;
    int basfrm_is_inertial = spec->basfrm_is_inertial;
    int can_cache_const = spec->can_cache_const;
    doublereal t0 = frozen ? spec->freeze_et : *et;
    integer j2000 = FRAME_J2000;
    integer six = 6;

    const char *rname = (level == 0) ? "ZZDYNFRM" : "ZZDYNFR0";
    int trace = !ctx->trace_off;
    if (trace) sctx_chkin_(ctx, (char *)rname, 8);

    *basfrm = bf;

    doublereal precxf[36], xftemp[36];
    doublereal *dst = (bf == FRAME_J2000) ? xform : xftemp;
    sctx_zzeprc76_(ctx, &t0, precxf);

    if (kind == DYN_MEAN_EQ) {
        sctx_invstm_(ctx, precxf, dst);
    } else if (kind == DYN_TRUE_EQ) {
        doublereal nutxf[36], xfinv[36];
        sctx_zzenut80_(ctx, &t0, nutxf);
        sctx_mxmg_(ctx, nutxf, precxf, &six, &six, &six, xfinv);
        sctx_invstm_(ctx, xfinv, dst);
    } else { /* DYN_MEAN_EC */
        doublereal mob = 0.0, dmob = 0.0;
        doublereal eulang[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
        integer a1 = 1, a3 = 3;
        doublereal oblxf[36], xfinv[36];
        sctx_zzmobliq_(ctx, &t0, &mob, &dmob);
        eulang[2] = mob;
        eulang[5] = dmob;
        sctx_eul2xf_(ctx, eulang, &a1, &a3, &a1, oblxf);
        sctx_mxmg_(ctx, oblxf, precxf, &six, &six, &six, xfinv);
        sctx_invstm_(ctx, xfinv, dst);
    }

    if (bf != FRAME_J2000) {
        doublereal xf2000[36];
        call_zzfrmch(ctx, level, &j2000, &bf, &t0, xf2000);
        if (sctx_failed_(ctx)) goto done;
        sctx_mxmg_(ctx, xf2000, xftemp, &six, &six, &six, xform);
    }

    if (sctx_failed_(ctx)) goto done;

    if (is_inertial) {
        if (basfrm_is_inertial) {
            zero_deriv_block_6x6(xform);
        } else {
            apply_inertial_noninertial_base(ctx, level, bf, t0, xform);
            if (sctx_failed_(ctx)) goto done;
        }
    }
    if (frozen) {
        zero_deriv_block_6x6(xform);
    }
    if (can_cache_const && !sctx_failed_(ctx)) {
        store_cached_const_xform(ctx, slot, gen, xform);
    }
done:
    if (trace) sctx_chkout_(ctx, (char *)rname, 8);
    return 0;
}

static int eval_dynfrm(SpiceContext *ctx, int level, integer *infram, integer *center,
                       doublereal *et, doublereal *xform, integer *basfrm) {
    if (sctx_return_(ctx)) return 0;
    if (sctx_failed_(ctx)) {
        return call_zzdynfrm_uncached(ctx, level, infram, center, et, xform, basfrm);
    }

    const DynFrameSpec *spec = lookup_or_parse(ctx, *infram, *center);
    if (!spec || spec->kind == DYN_FALLBACK || (!spec->frozen && !isfinite(*et))) {
        return call_zzdynfrm_uncached(ctx, level, infram, center, et, xform, basfrm);
    }

    if (spec->const_slot >= 0) {
        const DynConstMat *cm = &ctx->dyn_cache->consts[spec->const_slot];
        if (cm->xform_valid) {
            *basfrm = spec->basfrm;
            memcpy(xform, cm->xform, 36 * sizeof(doublereal));
            return 0;
        }
    }

    uint32_t slot = (uint32_t)(spec - ctx->dyn_cache->entries);
    if (spec->kind != DYN_TWO_VECTOR) {
        return eval_dynfrm_ofdate(ctx, level, spec, slot, et, xform, basfrm);
    }

    DynFrameSpec s = *spec;
    const char *rname = (level == 0) ? "ZZDYNFRM" : "ZZDYNFR0";
    int trace = !ctx->trace_off;
    if (trace) sctx_chkin_(ctx, (char *)rname, 8);

    *basfrm = s.basfrm;
    doublereal t0 = s.frozen ? s.freeze_et : *et;
    integer j2000 = FRAME_J2000;
    integer six = 6;

    doublereal st[2][6];
    for (int i = 0; i < 2; i++) {
        const DynVecSpec *vs = &s.vec[i];
        if (vs->kind == VEC_POS) {
            integer targ = vs->u.pos.targ, obs = vs->u.pos.obs;
            doublereal lt = 0.0;
            call_zzspkez(ctx, level, &targ, &t0, "J2000", (char *)vs->u.pos.abcorr, &obs,
                         st[i], &lt, (ftnlen)5, vs->abcorr_len);
            if (sctx_failed_(ctx)) goto done;
        } else if (vs->kind == VEC_VEL) {
            if (!eval_dynfrm_vel(ctx, level, vs, t0, st[i])) goto done;
        } else {
            if (vs->u.cnst.frid == FRAME_J2000) {
                st[i][0] = vs->u.cnst.dirvec[0];
                st[i][1] = vs->u.cnst.dirvec[1];
                st[i][2] = vs->u.cnst.dirvec[2];
                st[i][3] = 0.0;
                st[i][4] = 0.0;
                st[i][5] = 0.0;
            } else {
                const SpiceDynFrameCache *dc = ctx->dyn_cache;
                if (vs->u.cnst.vec_slot >= 0 && dc && dc->gen == s.gen &&
                    dc->vecs[vs->u.cnst.vec_slot].xf_valid) {
                    memcpy(st[i], dc->vecs[vs->u.cnst.vec_slot].xf_st, 6 * sizeof(double));
                } else {
                    st[i][0] = vs->u.cnst.dirvec[0];
                    st[i][1] = vs->u.cnst.dirvec[1];
                    st[i][2] = vs->u.cnst.dirvec[2];
                    st[i][3] = 0.0;
                    st[i][4] = 0.0;
                    st[i][5] = 0.0;
                    integer frid = vs->u.cnst.frid;
                    doublereal xipm[36], stemp[6];
                    call_zzfrmch(ctx, level, &frid, &j2000, &t0, xipm);
                    if (sctx_failed_(ctx)) goto done;
                    sctx_mxvg_(ctx, xipm, st[i], &six, &six, stemp);
                    memcpy(st[i], stemp, sizeof(stemp));
                    if (vs->flags & VEC_FLAG_CAN_CACHE) {
                        store_cached_j2000_xf(ctx, slot, s.gen, i, st[i]);
                    }
                }
            }
        }
        if (vs->negate) {
            for (int k = 0; k < 6; k++) st[i][k] = -st[i][k];
        }
    }

    doublereal sep = sctx_vsep_(ctx, st[0], st[1]);
    if (sin(sep) < s.sin_minsep) {
        if (trace) sctx_chkout_(ctx, (char *)rname, 8);
        return call_zzdynfrm_uncached(ctx, level, infram, center, et, xform, basfrm);
    }

    integer ax0 = s.vec[0].axis, ax1 = s.vec[1].axis;
    sctx_zztwovxf_(ctx, st[0], &ax0, st[1], &ax1, xform);
    if (sctx_failed_(ctx)) goto done;

    if (s.basfrm != FRAME_J2000) {
        doublereal xftemp[36], xf2000[36];
        memcpy(xftemp, xform, sizeof(xftemp));
        integer bf = s.basfrm;
        call_zzfrmch(ctx, level, &j2000, &bf, &t0, xf2000);
        if (sctx_failed_(ctx)) goto done;
        sctx_mxmg_(ctx, xf2000, xftemp, &six, &six, &six, xform);
    }

    if (sctx_failed_(ctx)) goto done;

    if (s.is_inertial) {
        if (s.basfrm_is_inertial) {
            zero_deriv_block_6x6(xform);
        } else {
            apply_inertial_noninertial_base(ctx, level, s.basfrm, t0, xform);
            if (sctx_failed_(ctx)) goto done;
        }
    }

    if (s.frozen) {
        zero_deriv_block_6x6(xform);
    }
    if (s.can_cache_const && !sctx_failed_(ctx)) {
        store_cached_const_xform(ctx, slot, s.gen, xform);
    }
done:
    if (trace) sctx_chkout_(ctx, (char *)rname, 8);
    return 0;
}

int sctx_zzdynrot_(SpiceContext *ctx, integer *infram, integer *center, doublereal *et,
              doublereal *rotate, integer *basfrm) {
    return eval_dynrot(ctx, 0, infram, center, et, rotate, basfrm);
}

int sctx_zzdynrt0_(SpiceContext *ctx, integer *infram, integer *center, doublereal *et,
              doublereal *rotate, integer *basfrm) {
    return eval_dynrot(ctx, 1, infram, center, et, rotate, basfrm);
}

int sctx_zzdynfrm_(SpiceContext *ctx, integer *infram, integer *center, doublereal *et,
              doublereal *xform, integer *basfrm) {
    return eval_dynfrm(ctx, 0, infram, center, et, xform, basfrm);
}

int sctx_zzdynfr0_(SpiceContext *ctx, integer *infram, integer *center, doublereal *et,
              doublereal *xform, integer *basfrm) {
    return eval_dynfrm(ctx, 1, infram, center, et, xform, basfrm);
}
