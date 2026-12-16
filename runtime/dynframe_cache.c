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

#define DYN_CACHE_CAPACITY 64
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
    VEC_CONST = 2
};

typedef struct {
    int axis;       /* 1=X, 2=Y, 3=Z */
    int negate;     /* 0 or 1 */
    int kind;       /* VEC_POS or VEC_CONST */
    /* VEC_POS */
    integer targ;
    integer obs;
    char abcorr[32];
    ftnlen abcorr_len;
    /* VEC_CONST (abcorr == NONE only; non-NONE falls back) */
    integer frid;
    double dirvec[3];
} DynVecSpec;

typedef struct {
    integer infram;
    integer center;
    integer basfrm;
    int kind;
    int frozen;
    double freeze_et;
    int is_inertial;
    int basfrm_is_inertial;
    /* TWO-VECTOR */
    DynVecSpec vec[2];
    double sin_minsep;
} DynFrameSpec;

struct SpiceDynFrameCache {
    integer pool_ctr[2];
    int pool_ctr_valid;
    integer bod_ctr[2];
    int bod_ctr_valid;
    int count;
    DynFrameSpec entries[DYN_CACHE_CAPACITY];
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

static void trim_ftn_copy(const char *ftn, int flen, char *out, size_t cap, ftnlen *out_len) {
    while (flen > 0 && (ftn[flen - 1] == ' ' || ftn[flen - 1] == '\0')) flen--;
    int start = 0;
    while (start < flen && ftn[start] == ' ') start++;
    int len = flen - start;
    if (len < 0) len = 0;
    if ((size_t)len >= cap) len = (int)cap - 1;
    if (len > 0) memcpy(out, ftn + start, (size_t)len);
    out[len] = '\0';
    if (out_len) *out_len = (ftnlen)len;
}

static int counters_unchanged(SpiceContext *ctx, const SpiceDynFrameCache *c) {
    if (!c->pool_ctr_valid) return 0;
    struct spice_state_pool_0_ *p = ctx->s_pool_0_;
    if (!p || p->first || p->subctr[0] != c->pool_ctr[0] || p->subctr[1] != c->pool_ctr[1]) {
        return 0;
    }
    struct spice_state_zzbodtrn_0_ *b = ctx->s_zzbodtrn_0_;
    int b_valid = (b != NULL && !b->first && !b->nodata);
    if (b_valid != c->bod_ctr_valid) return 0;
    if (b_valid && (b->subctr[0] != c->bod_ctr[0] || b->subctr[1] != c->bod_ctr[1])) {
        return 0;
    }
    return 1;
}

static void sync_counters(SpiceContext *ctx, SpiceDynFrameCache *c) {
    struct spice_state_pool_0_ *p = ctx->s_pool_0_;
    if (p && !p->first) {
        c->pool_ctr[0] = p->subctr[0];
        c->pool_ctr[1] = p->subctr[1];
        c->pool_ctr_valid = 1;
    } else {
        c->pool_ctr_valid = 0;
    }
    struct spice_state_zzbodtrn_0_ *b = ctx->s_zzbodtrn_0_;
    if (b && !b->first && !b->nodata) {
        c->bod_ctr[0] = b->subctr[0];
        c->bod_ctr[1] = b->subctr[1];
        c->bod_ctr_valid = 1;
    } else {
        c->bod_ctr_valid = 0;
    }
}

static SpiceDynFrameCache *get_cache(SpiceContext *ctx) {
    SpiceDynFrameCache *c = ctx->dyn_cache;
    if (!c) {
        c = (SpiceDynFrameCache *)calloc(1, sizeof(*c));
        if (!c) abort();
        ctx->dyn_cache = c;
    }
    if (!counters_unchanged(ctx, c)) {
        c->count = 0;
        sync_counters(ctx, c);
    }
    return c;
}

/* Non-signaling pool lookup helpers matching SPICELIB's FRAME_<id>_<item> / FRAME_<name>_<item>
 * precedence without calling SIGERR (safe under ERRACT=ABORT and avoids double reporting). */
static void build_frame_var_id(integer infram, const char *item, char *out, size_t cap) {
    snprintf(out, cap, "FRAME_%d_%s", (int)infram, item);
}

static void build_frame_var_name(const char *inname, int inname_len, const char *item, char *out, size_t cap) {
    char trimmed[40];
    trim_ftn_copy(inname, inname_len, trimmed, sizeof(trimmed), NULL);
    snprintf(out, cap, "FRAME_%s_%s", trimmed, item);
}

static int ns_dyn_get_char(SpiceContext *ctx, const char *inname, integer infram,
                           const char *item, char *val, size_t val_cap) {
    char var[80];
    integer one = 1, n = 0;
    logical found = FALSE_;
    char dtype[4] = " ";

    build_frame_var_id(infram, item, var, sizeof(var));
    sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    if (!found) {
        build_frame_var_name(inname, 32, item, var, sizeof(var));
        sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    }
    if (!found || n != 1 || dtype[0] != 'C') return 0;

    memset(val, ' ', val_cap);
    sctx_gcpool_(ctx, var, &one, &one, &n, val, &found, (ftnlen)strlen(var), (ftnlen)val_cap);
    return (found && n == 1 && !sctx_failed_(ctx)) ? 1 : 0;
}

static int ns_dyn_get_opt_char(SpiceContext *ctx, const char *inname, integer infram,
                               const char *item, char *val, size_t val_cap, int *present) {
    char var[80];
    integer one = 1, n = 0;
    logical found = FALSE_;
    char dtype[4] = " ";

    *present = 0;
    build_frame_var_id(infram, item, var, sizeof(var));
    sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    if (!found) {
        build_frame_var_name(inname, 32, item, var, sizeof(var));
        sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    }
    if (!found) return 1;
    if (n != 1 || dtype[0] != 'C') return 0;

    memset(val, ' ', val_cap);
    sctx_gcpool_(ctx, var, &one, &one, &n, val, &found, (ftnlen)strlen(var), (ftnlen)val_cap);
    if (!found || n != 1 || sctx_failed_(ctx)) return 0;
    *present = 1;
    return 1;
}

static int ns_dyn_get_dp(SpiceContext *ctx, const char *inname, integer infram,
                         const char *item, int expected_n, doublereal *vals) {
    char var[80];
    integer one = 1, room = expected_n, n = 0;
    logical found = FALSE_;
    char dtype[4] = " ";

    build_frame_var_id(infram, item, var, sizeof(var));
    sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    if (!found) {
        build_frame_var_name(inname, 32, item, var, sizeof(var));
        sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    }
    if (!found || n != expected_n || dtype[0] != 'N') return 0;

    sctx_gdpool_(ctx, var, &one, &room, &n, vals, &found, (ftnlen)strlen(var));
    return (found && n == expected_n && !sctx_failed_(ctx)) ? 1 : 0;
}

static int ns_dyn_get_opt_dp(SpiceContext *ctx, const char *inname, integer infram,
                             const char *item, doublereal *val, int *present) {
    char var[80];
    integer one = 1, n = 0;
    logical found = FALSE_;
    char dtype[4] = " ";

    *present = 0;
    build_frame_var_id(infram, item, var, sizeof(var));
    sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    if (!found) {
        build_frame_var_name(inname, 32, item, var, sizeof(var));
        sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    }
    if (!found) return 1;
    if (n != 1 || dtype[0] != 'N') return 0;

    sctx_gdpool_(ctx, var, &one, &one, &n, val, &found, (ftnlen)strlen(var));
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
    char var[80];
    integer one = 1, n = 0;
    logical found = FALSE_;
    char dtype[4] = " ";

    build_frame_var_id(infram, item, var, sizeof(var));
    sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    if (!found) {
        build_frame_var_name(inname, 32, item, var, sizeof(var));
        sctx_dtpool_(ctx, var, &found, &n, dtype, (ftnlen)strlen(var), 1);
    }
    if (!found || n != 1) return 0;

    if (dtype[0] == 'N') {
        doublereal dv = 0.0;
        sctx_gdpool_(ctx, var, &one, &one, &n, &dv, &found, (ftnlen)strlen(var));
        if (!found || n != 1 || sctx_failed_(ctx)) return 0;
        if (dv < -2147483647.0 || dv > 2147483647.0) return 0;
        *out_bid = (integer)(dv >= 0.0 ? (dv + 0.5) : (dv - 0.5));
        return 1;
    }
    if (dtype[0] == 'C') {
        /* Match upstream ZZDYNBID MAXL = 36 character body-name buffer. */
        char buf[36];
        memset(buf, ' ', sizeof(buf));
        sctx_gcpool_(ctx, var, &one, &one, &n, buf, &found, (ftnlen)strlen(var), (ftnlen)sizeof(buf));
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

/* Parse a dynamic frame definition from POOL into `spec` without ever calling SIGERR.
 * Returns 1 if parsed into a fast-path spec, 0 to delegate cleanly to *_uncached_. */
static int parse_dynframe_spec(SpiceContext *ctx, integer infram, integer center, DynFrameSpec *spec) {
    memset(spec, 0, sizeof(*spec));
    spec->infram = infram;
    spec->center = center;
    spec->kind = DYN_FALLBACK;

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
            if (!ns_dyn_get_body_id(ctx, inname, infram, KW_TARG[i], &vs->targ)) return 0;
            if (!ns_dyn_get_body_id(ctx, inname, infram, KW_OBS[i], &vs->obs)) return 0;
            if (!ns_dyn_get_char(ctx, inname, infram, KW_ABCORR[i], buf, sizeof(buf))) return 0;
            /* Upstream zzdynrot.f stores ABCORR in CHARACTER*5 (truncating after 5 chars). */
            trim_ftn_copy(buf, 5, vs->abcorr, sizeof(vs->abcorr), &vs->abcorr_len);
            if (vs->abcorr_len == 0) return 0;
            char up5[6];
            trim_upper_nospace(buf, 5, up5, sizeof(up5));
            if (strcmp(up5, "NONE") != 0 && strcmp(up5, "LT") != 0 &&
                strcmp(up5, "LT+S") != 0 && strcmp(up5, "CN") != 0 &&
                strcmp(up5, "CN+S") != 0 && strcmp(up5, "XLT") != 0 &&
                strcmp(up5, "XLT+S") != 0 && strcmp(up5, "XCN") != 0 &&
                strcmp(up5, "XCN+S") != 0) {
                return 0;
            }
        } else if (strcmp(clean, "CONSTANT") == 0) {
            vs->kind = VEC_CONST;
            if (!ns_dyn_get_frame_id(ctx, inname, infram, KW_FRAME[i], &vs->frid)) return 0;

            int has_abc = 0;
            if (!ns_dyn_get_opt_char(ctx, inname, infram, KW_ABCORR[i], buf, sizeof(buf), &has_abc)) return 0;
            if (has_abc) {
                trim_upper_nospace(buf, 5, clean, sizeof(clean));
                if (strcmp(clean, "NONE") != 0) return 0; /* rare LT/S on constant vector -> fallback */
            }

            if (!ns_dyn_get_char(ctx, inname, infram, KW_SPEC[i], buf, sizeof(buf))) return 0;
            trim_upper_nospace(buf, (int)sizeof(buf), clean, sizeof(clean));

            if (strcmp(clean, "RECTANGULAR") == 0) {
                if (!ns_dyn_get_dp(ctx, inname, infram, KW_VEC[i], 3, vs->dirvec)) return 0;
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
                sctx_latrec_(ctx, &unit_r, &r1, &r2, vs->dirvec);
            } else {
                return 0;
            }
        } else {
            return 0; /* VELOCITY / TARGET_NEAR_POINT -> fallback */
        }
    }

    int has_sep = 0;
    doublereal minsep = DEFAULT_MINSEP;
    if (!ns_dyn_get_opt_dp(ctx, inname, infram, "ANGLE_SEP_TOL", &minsep, &has_sep)) return 0;
    if (!has_sep) minsep = DEFAULT_MINSEP;
    spec->sin_minsep = sin(minsep);
    spec->kind = DYN_TWO_VECTOR;
    return 1;
}

static const DynFrameSpec *lookup_or_parse(SpiceContext *ctx, integer infram, integer center) {
    SpiceDynFrameCache *c = get_cache(ctx);
    for (int i = 0; i < c->count; i++) {
        if (c->entries[i].infram == infram && c->entries[i].center == center) {
            /* Move-to-front on hit for O(1) repeated lookups */
            if (i > 0) {
                DynFrameSpec hit = c->entries[i];
                memmove(&c->entries[1], &c->entries[0], (size_t)i * sizeof(DynFrameSpec));
                c->entries[0] = hit;
            }
            return &c->entries[0];
        }
    }

    DynFrameSpec parsed;
    int ok = parse_dynframe_spec(ctx, infram, center, &parsed);
    if (!ok) {
        /* Cache a negative DYN_FALLBACK entry for this (pool, body) generation so
         * unsupported dynamic frames (e.g. velocity/RTN) skip re-parsing on every call. */
        memset(&parsed, 0, sizeof(parsed));
        parsed.infram = infram;
        parsed.center = center;
        parsed.kind = DYN_FALLBACK;
    }

    /* Insert at front (evicting LRU slot if full). */
    int shift = c->count < DYN_CACHE_CAPACITY ? c->count : (DYN_CACHE_CAPACITY - 1);
    if (shift > 0) {
        memmove(&c->entries[1], &c->entries[0], (size_t)shift * sizeof(DynFrameSpec));
    }
    c->entries[0] = parsed;
    if (c->count < DYN_CACHE_CAPACITY) c->count++;
    sync_counters(ctx, c);
    return &c->entries[0];
}

/* -------------------------------------------------------------------------
 * Fast cached 3x3 rotation evaluation (ZZDYNROT / ZZDYNRT0)
 * ------------------------------------------------------------------------- */

static int eval_dynrot(SpiceContext *ctx, int level, integer *infram, integer *center,
                       doublereal *et, doublereal *rotate, integer *basfrm) {
    if (sctx_return_(ctx)) return 0;

    const DynFrameSpec *spec = lookup_or_parse(ctx, *infram, *center);
    if (!spec || spec->kind == DYN_FALLBACK) {
        return level == 0
            ? sctx_zzdynrot_uncached_(ctx, infram, center, et, rotate, basfrm)
            : sctx_zzdynrt0_uncached_(ctx, infram, center, et, rotate, basfrm);
    }

    /* Copy spec locally because recursive calls (zzrefch0/1) can mutate LRU order. */
    DynFrameSpec s = *spec;
    const char *rname = (level == 0) ? "ZZDYNROT" : "ZZDYNRT0";
    int trace = !ctx->trace_off;
    if (trace) sctx_chkin_(ctx, (char *)rname, 8);

    *basfrm = s.basfrm;
    doublereal t0 = s.frozen ? s.freeze_et : *et;
    integer j2000 = FRAME_J2000;

    if (s.kind == DYN_TWO_VECTOR) {
        doublereal v[2][3];
        for (int i = 0; i < 2; i++) {
            const DynVecSpec *vs = &s.vec[i];
            if (vs->kind == VEC_POS) {
                integer targ = vs->targ, obs = vs->obs;
                doublereal lt = 0.0;
                if (level == 0) {
                    sctx_zzspkzp0_(ctx, &targ, &t0, "J2000", (char *)vs->abcorr, &obs,
                              v[i], &lt, (ftnlen)5, vs->abcorr_len);
                } else {
                    sctx_zzspkzp1_(ctx, &targ, &t0, "J2000", (char *)vs->abcorr, &obs,
                              v[i], &lt, (ftnlen)5, vs->abcorr_len);
                }
                if (sctx_failed_(ctx)) goto done;
            } else {
                if (vs->frid == FRAME_J2000) {
                    memcpy(v[i], vs->dirvec, 3 * sizeof(double));
                } else {
                    integer frid = vs->frid;
                    doublereal r2000[9];
                    if (level == 0) {
                        sctx_zzrefch0_(ctx, &frid, &j2000, &t0, r2000);
                    } else {
                        sctx_zzrefch1_(ctx, &frid, &j2000, &t0, r2000);
                    }
                    if (sctx_failed_(ctx)) goto done;
                    doublereal dv[3] = { vs->dirvec[0], vs->dirvec[1], vs->dirvec[2] };
                    sctx_mxv_(ctx, r2000, dv, v[i]);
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
            return level == 0
                ? sctx_zzdynrot_uncached_(ctx, infram, center, et, rotate, basfrm)
                : sctx_zzdynrt0_uncached_(ctx, infram, center, et, rotate, basfrm);
        }

        integer ax0 = s.vec[0].axis, ax1 = s.vec[1].axis;
        doublereal rinv[9];
        sctx_twovec_(ctx, v[0], &ax0, v[1], &ax1, rinv);
        sctx_xpose_(ctx, rinv, rotate);

        if (s.basfrm != FRAME_J2000) {
            doublereal rtemp[9], r2000[9];
            memcpy(rtemp, rotate, sizeof(rtemp));
            integer bf = s.basfrm;
            if (level == 0) {
                sctx_zzrefch0_(ctx, &j2000, &bf, &t0, r2000);
            } else {
                sctx_zzrefch1_(ctx, &j2000, &bf, &t0, r2000);
            }
            if (sctx_failed_(ctx)) goto done;
            sctx_mxm_(ctx, r2000, rtemp, rotate);
        }
        goto done;
    }

    /* OF-DATE families (MEAN_EQ / TRUE_EQ / MEAN_EC) */
    doublereal precxf[36], rprec[9], rtemp[9];
    sctx_zzeprc76_(ctx, &t0, precxf);
    /* Extract top-left 3x3 of 6x6 column-major PRECXF */
    memcpy(rprec + 0, precxf + 0,  3 * sizeof(double));
    memcpy(rprec + 3, precxf + 6,  3 * sizeof(double));
    memcpy(rprec + 6, precxf + 12, 3 * sizeof(double));

    if (s.kind == DYN_MEAN_EQ) {
        sctx_xpose_(ctx, rprec, rtemp);
    } else if (s.kind == DYN_TRUE_EQ) {
        doublereal nutxf[36], rnut[9], rinv[9];
        sctx_zzenut80_(ctx, &t0, nutxf);
        memcpy(rnut + 0, nutxf + 0,  3 * sizeof(double));
        memcpy(rnut + 3, nutxf + 6,  3 * sizeof(double));
        memcpy(rnut + 6, nutxf + 12, 3 * sizeof(double));
        sctx_mxm_(ctx, rnut, rprec, rinv);
        sctx_xpose_(ctx, rinv, rtemp);
    } else { /* DYN_MEAN_EC */
        doublereal mob = 0.0, dmob = 0.0, zero = 0.0;
        integer a1 = 1, a3 = 3;
        doublereal oblr[9], rinv[9];
        sctx_zzmobliq_(ctx, &t0, &mob, &dmob);
        sctx_eul2m_(ctx, &zero, &zero, &mob, &a1, &a3, &a1, oblr);
        sctx_mxm_(ctx, oblr, rprec, rinv);
        sctx_xpose_(ctx, rinv, rtemp);
    }

    if (s.basfrm != FRAME_J2000) {
        doublereal r2000[9];
        integer bf = s.basfrm;
        if (level == 0) {
            sctx_zzrefch0_(ctx, &j2000, &bf, &t0, r2000);
        } else {
            sctx_zzrefch1_(ctx, &j2000, &bf, &t0, r2000);
        }
        if (sctx_failed_(ctx)) goto done;
        sctx_mxm_(ctx, r2000, rtemp, rotate);
    } else {
        memcpy(rotate, rtemp, sizeof(rtemp));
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

static int eval_dynfrm(SpiceContext *ctx, int level, integer *infram, integer *center,
                       doublereal *et, doublereal *xform, integer *basfrm) {
    if (sctx_return_(ctx)) return 0;

    const DynFrameSpec *spec = lookup_or_parse(ctx, *infram, *center);
    if (!spec || spec->kind == DYN_FALLBACK) {
        return level == 0
            ? sctx_zzdynfrm_uncached_(ctx, infram, center, et, xform, basfrm)
            : sctx_zzdynfr0_uncached_(ctx, infram, center, et, xform, basfrm);
    }

    DynFrameSpec s = *spec;
    const char *rname = (level == 0) ? "ZZDYNFRM" : "ZZDYNFR0";
    int trace = !ctx->trace_off;
    if (trace) sctx_chkin_(ctx, (char *)rname, 8);

    *basfrm = s.basfrm;
    doublereal t0 = s.frozen ? s.freeze_et : *et;
    integer j2000 = FRAME_J2000;
    integer six = 6;

    if (s.kind == DYN_TWO_VECTOR) {
        doublereal st[2][6];
        for (int i = 0; i < 2; i++) {
            const DynVecSpec *vs = &s.vec[i];
            if (vs->kind == VEC_POS) {
                integer targ = vs->targ, obs = vs->obs;
                doublereal lt = 0.0;
                if (level == 0) {
                    sctx_zzspkez0_(ctx, &targ, &t0, "J2000", (char *)vs->abcorr, &obs,
                              st[i], &lt, (ftnlen)5, vs->abcorr_len);
                } else {
                    sctx_zzspkez1_(ctx, &targ, &t0, "J2000", (char *)vs->abcorr, &obs,
                              st[i], &lt, (ftnlen)5, vs->abcorr_len);
                }
                if (sctx_failed_(ctx)) goto done;
            } else {
                st[i][0] = vs->dirvec[0];
                st[i][1] = vs->dirvec[1];
                st[i][2] = vs->dirvec[2];
                st[i][3] = 0.0;
                st[i][4] = 0.0;
                st[i][5] = 0.0;
                if (vs->frid != FRAME_J2000) {
                    integer frid = vs->frid;
                    doublereal xipm[36], stemp[6];
                    if (level == 0) {
                        sctx_zzfrmch0_(ctx, &frid, &j2000, &t0, xipm);
                    } else {
                        sctx_zzfrmch1_(ctx, &frid, &j2000, &t0, xipm);
                    }
                    if (sctx_failed_(ctx)) goto done;
                    sctx_mxvg_(ctx, xipm, st[i], &six, &six, stemp);
                    memcpy(st[i], stemp, sizeof(stemp));
                }
            }
            if (vs->negate) {
                for (int k = 0; k < 6; k++) st[i][k] = -st[i][k];
            }
        }

        doublereal sep = sctx_vsep_(ctx, st[0], st[1]);
        if (sin(sep) < s.sin_minsep) {
            if (trace) sctx_chkout_(ctx, (char *)rname, 8);
            return level == 0
                ? sctx_zzdynfrm_uncached_(ctx, infram, center, et, xform, basfrm)
                : sctx_zzdynfr0_uncached_(ctx, infram, center, et, xform, basfrm);
        }

        integer ax0 = s.vec[0].axis, ax1 = s.vec[1].axis;
        sctx_zztwovxf_(ctx, st[0], &ax0, st[1], &ax1, xform);

        if (s.basfrm != FRAME_J2000) {
            doublereal xftemp[36], xf2000[36];
            memcpy(xftemp, xform, sizeof(xftemp));
            integer bf = s.basfrm;
            if (level == 0) {
                sctx_zzfrmch0_(ctx, &j2000, &bf, &t0, xf2000);
            } else {
                sctx_zzfrmch1_(ctx, &j2000, &bf, &t0, xf2000);
            }
            if (sctx_failed_(ctx)) goto done;
            sctx_mxmg_(ctx, xf2000, xftemp, &six, &six, &six, xform);
        }
    } else {
        /* OF-DATE 6x6 */
        doublereal precxf[36], xftemp[36];
        sctx_zzeprc76_(ctx, &t0, precxf);

        if (s.kind == DYN_MEAN_EQ) {
            sctx_invstm_(ctx, precxf, xftemp);
        } else if (s.kind == DYN_TRUE_EQ) {
            doublereal nutxf[36], xfinv[36];
            sctx_zzenut80_(ctx, &t0, nutxf);
            sctx_mxmg_(ctx, nutxf, precxf, &six, &six, &six, xfinv);
            sctx_invstm_(ctx, xfinv, xftemp);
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
            sctx_invstm_(ctx, xfinv, xftemp);
        }

        if (s.basfrm != FRAME_J2000) {
            doublereal xf2000[36];
            integer bf = s.basfrm;
            if (level == 0) {
                sctx_zzfrmch0_(ctx, &j2000, &bf, &t0, xf2000);
            } else {
                sctx_zzfrmch1_(ctx, &j2000, &bf, &t0, xf2000);
            }
            if (sctx_failed_(ctx)) goto done;
            sctx_mxmg_(ctx, xf2000, xftemp, &six, &six, &six, xform);
        } else {
            memcpy(xform, xftemp, sizeof(xftemp));
        }
    }

    if (sctx_failed_(ctx)) goto done;

    if (s.is_inertial) {
        if (s.basfrm_is_inertial) {
            zero_deriv_block_6x6(xform);
        } else {
            doublereal xf2000[36], xftemp[36], xfinv[36], xout[36];
            integer bf = s.basfrm;
            if (level == 0) {
                sctx_zzfrmch0_(ctx, &bf, &j2000, &t0, xf2000);
            } else {
                sctx_zzfrmch1_(ctx, &bf, &j2000, &t0, xf2000);
            }
            if (sctx_failed_(ctx)) goto done;
            sctx_mxmg_(ctx, xf2000, xform, &six, &six, &six, xftemp);
            zero_deriv_block_6x6(xftemp);
            sctx_invstm_(ctx, xf2000, xfinv);
            sctx_mxmg_(ctx, xfinv, xftemp, &six, &six, &six, xout);
            for (int col = 0; col < 3; col++) {
                memcpy(xform + col * 6 + 3, xout + col * 6 + 3, 3 * sizeof(double));
            }
        }
    }

    if (s.frozen) {
        zero_deriv_block_6x6(xform);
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
