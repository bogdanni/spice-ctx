/*
 * Multi-slot O(1) per-context caches for SPICELIB name/frame/abcorr lookups:
 *   - Frame names:   sctx_zznamfrm_ / sctx_namfrm_   (validated vs POOL subctr)
 *   - Body names:    sctx_zzbods2c_ / sctx_bods2c_   (validated vs POOL + ZZBODTRN subctr)
 *   - Abcorr strings: sctx_zzprscor_                 (pure 15-entry fast parser)
 *
 * Eliminates NAIF's 1-slot SVCTR cache thrashing when alternating across
 * multiple targets, observers, reference frames, or aberration corrections.
 * All error/unrecognized cases delegate to SPICELIB's *_uncached_ routines so
 * NAIF error messages and traces stay 100% bit-for-bit identical.
 */

#include "spice_ctx_internal.h"
#include "spice_spicelib_decls.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NAME_CACHE_SLOTS 128u /* Power of 2; ~50% max load before reset */
#define NAME_CACHE_MASK  (NAME_CACHE_SLOTS - 1u)
#define NAME_CACHE_MAX_LOAD 80u
#define NAME_KEY_MAX     64u

#define FRINFO_CACHE_SLOTS 64u
#define FRINFO_CACHE_MASK  (FRINFO_CACHE_SLOTS - 1u)
#define FRINFO_CACHE_MAX_LOAD 40u

typedef struct {
    uint32_t gen;
    integer  frcode;
    integer  cent;
    integer  frclss;
    integer  clssid;
} FrinfoSlot;

typedef struct {
    uint64_t hash;
    uint32_t gen;
    uint16_t len;
    integer  code;
    char     key[NAME_KEY_MAX];
} NameSlot;

struct SpiceNameCache {
    /* Frame-name table (invalidated on POOL subctr change) */
    int      frm_pool_init;
    integer  frm_pool_ctr[2];
    uint32_t frm_gen;
    uint32_t frm_used;
    NameSlot frm[NAME_CACHE_SLOTS];

    /* Frame-info table (frinfo_, invalidated on POOL subctr change) */
    int        fri_pool_init;
    integer    fri_pool_ctr[2];
    uint32_t   fri_gen;
    uint32_t   fri_used;
    FrinfoSlot fri[FRINFO_CACHE_SLOTS];

    /* Body-name table (invalidated on POOL or ZZBODTRN subctr change) */
    int      bod_pool_init;
    integer  bod_pool_ctr[2];
    int      bod_sub_init;
    integer  bod_sub_ctr[2];
    uint32_t bod_gen;
    uint32_t bod_used;
    NameSlot bod[NAME_CACHE_SLOTS];
};

static inline SpiceNameCache *ensure_name_cache(SpiceContext *ctx) {
    if (!ctx->name_cache) {
        ctx->name_cache = (SpiceNameCache *)calloc(1, sizeof(SpiceNameCache));
        if (!ctx->name_cache) abort();
        ctx->name_cache->frm_gen = 1;
        ctx->name_cache->fri_gen = 1;
        ctx->name_cache->bod_gen = 1;
    }
    return ctx->name_cache;
}

SpiceNameCache *spice_name_cache_clone(const SpiceNameCache *src) {
    if (!src) return NULL;
    SpiceNameCache *dst = (SpiceNameCache *)malloc(sizeof(SpiceNameCache));
    if (!dst) return NULL;
    memcpy(dst, src, sizeof(SpiceNameCache));
    return dst;
}

void spice_name_cache_destroy(SpiceNameCache *cache) {
    free(cache);
}

static inline int all_spaces(const char *s, ftnlen len) {
    const uint64_t sp8 = 0x2020202020202020ULL;
    ftnlen i = 0;
    while (i + 8 <= len) {
        uint64_t w;
        memcpy(&w, s + i, 8);
        if (w != sp8) return 0;
        i += 8;
    }
    while (i < len) {
        if (s[i] != ' ') return 0;
        i++;
    }
    return 1;
}

static inline int ftn_str_eq(const char *a, ftnlen la, const char *b, ftnlen lb) {
    if (la < 0) la = 0;
    if (lb < 0) lb = 0;
    ftnlen n = la < lb ? la : lb;
    ftnlen i = 0;
    while (i + 8 <= n) {
        uint64_t wa, wb;
        memcpy(&wa, a + i, 8);
        memcpy(&wb, b + i, 8);
        if (wa != wb) return 0;
        i += 8;
    }
    while (i < n) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    if (la > n) return all_spaces(a + n, la - n);
    if (lb > n) return all_spaces(b + n, lb - n);
    return 1;
}

static inline size_t trim_right_len(const char *s, ftnlen n) {
    if (!s || n <= 0) return 0;
    size_t len = (size_t)n;
    while (len > 0 && s[len - 1] == ' ') {
        len--;
    }
    return len;
}

static inline uint64_t fnv1a_bytes(const char *s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static inline void read_pool_state(const SpiceContext *ctx, int *init, integer ctr[2]) {
    if (ctx->s_pool_0_ && !ctx->s_pool_0_->first) {
        *init = 1;
        ctr[0] = ctx->s_pool_0_->subctr[0];
        ctr[1] = ctx->s_pool_0_->subctr[1];
    } else {
        *init = 0;
        ctr[0] = 0;
        ctr[1] = 0;
    }
}

static inline void read_bod_state(const SpiceContext *ctx, int *init, integer ctr[2]) {
    if (ctx->s_zzbodtrn_0_ && !ctx->s_zzbodtrn_0_->first && !ctx->s_zzbodtrn_0_->nodata) {
        *init = 1;
        ctr[0] = ctx->s_zzbodtrn_0_->subctr[0];
        ctr[1] = ctx->s_zzbodtrn_0_->subctr[1];
    } else {
        *init = 0;
        ctr[0] = 0;
        ctr[1] = 0;
    }
}

static inline void bump_gen(NameSlot *slots, uint32_t *gen, uint32_t *used) {
    (*gen)++;
    if (*gen == 0) {
        memset(slots, 0, NAME_CACHE_SLOTS * sizeof(NameSlot));
        *gen = 1;
    }
    *used = 0;
}

static inline int table_lookup(const NameSlot *slots, uint32_t gen,
                               const char *key, size_t len, uint64_t h,
                               integer *out_code) {
    uint32_t idx = (uint32_t)(h & NAME_CACHE_MASK);
    for (uint32_t probe = 0; probe < NAME_CACHE_SLOTS; probe++) {
        const NameSlot *sl = &slots[(idx + probe) & NAME_CACHE_MASK];
        if (sl->gen != gen) {
            return 0;
        }
        if (sl->hash == h && sl->len == (uint16_t)len &&
            memcmp(sl->key, key, len) == 0) {
            *out_code = sl->code;
            return 1;
        }
    }
    return 0;
}

static inline void table_insert(NameSlot *slots, uint32_t *gen, uint32_t *used,
                                const char *key, size_t len, uint64_t h,
                                integer code) {
    if (*used >= NAME_CACHE_MAX_LOAD) {
        bump_gen(slots, gen, used);
    }
    uint32_t g = *gen;
    uint32_t idx = (uint32_t)(h & NAME_CACHE_MASK);
    for (uint32_t probe = 0; probe < NAME_CACHE_SLOTS; probe++) {
        NameSlot *sl = &slots[(idx + probe) & NAME_CACHE_MASK];
        if (sl->gen != g) {
            sl->hash = h;
            sl->gen = g;
            sl->len = (uint16_t)len;
            sl->code = code;
            memcpy(sl->key, key, len);
            (*used)++;
            return;
        }
        if (sl->hash == h && sl->len == (uint16_t)len &&
            memcmp(sl->key, key, len) == 0) {
            sl->code = code;
            return;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Frame-name cache: sctx_zznamfrm_ & sctx_namfrm_                           */
/* ------------------------------------------------------------------------- */

static int frame_cache_lookup(SpiceContext *ctx, const char *frname, ftnlen frname_len,
                              integer *frcode, int *out_pool_init, integer out_pool_ctr[2]) {
    size_t len = trim_right_len(frname, frname_len);
    if (len == 0 || len > NAME_KEY_MAX) return 0;

    SpiceNameCache *c = ctx->name_cache;
    if (!c) return 0;

    int p_init;
    integer p_ctr[2];
    read_pool_state(ctx, &p_init, p_ctr);
    if (p_init != c->frm_pool_init ||
        p_ctr[0] != c->frm_pool_ctr[0] || p_ctr[1] != c->frm_pool_ctr[1]) {
        return 0;
    }

    uint64_t h = fnv1a_bytes(frname, len);
    if (table_lookup(c->frm, c->frm_gen, frname, len, h, frcode)) {
        if (out_pool_init) *out_pool_init = p_init;
        if (out_pool_ctr) {
            out_pool_ctr[0] = p_ctr[0];
            out_pool_ctr[1] = p_ctr[1];
        }
        return 1;
    }
    return 0;
}

static void frame_cache_store(SpiceContext *ctx, const char *frname, ftnlen frname_len,
                              integer frcode) {
    if (frcode == 0 || sctx_failed_(ctx)) return;
    size_t len = trim_right_len(frname, frname_len);
    if (len == 0 || len > NAME_KEY_MAX) return;

    SpiceNameCache *c = ensure_name_cache(ctx);
    int p_init;
    integer p_ctr[2];
    read_pool_state(ctx, &p_init, p_ctr);
    if (p_init != c->frm_pool_init ||
        p_ctr[0] != c->frm_pool_ctr[0] || p_ctr[1] != c->frm_pool_ctr[1]) {
        bump_gen(c->frm, &c->frm_gen, &c->frm_used);
        c->frm_pool_init = p_init;
        c->frm_pool_ctr[0] = p_ctr[0];
        c->frm_pool_ctr[1] = p_ctr[1];
    }

    uint64_t h = fnv1a_bytes(frname, len);
    table_insert(c->frm, &c->frm_gen, &c->frm_used, frname, len, h, frcode);
}

static SCTX_NOINLINE int zznamfrm_miss(SpiceContext *ctx, integer *usrctr,
                                       char *savnam, integer *savcde,
                                       char *frname, integer *frcode,
                                       ftnlen savnam_len, ftnlen frname_len) {
    int p_init = 0;
    integer p_ctr[2] = {0, 0};
    if (frame_cache_lookup(ctx, frname, frname_len, frcode, &p_init, p_ctr)) {
        /* Keep all caller output arguments consistent with upstream ZZNAMFRM. */
        if (p_init && usrctr) {
            usrctr[0] = p_ctr[0];
            usrctr[1] = p_ctr[1];
        }
        if (savnam && savnam_len > 0) {
            s_copy(savnam, frname, savnam_len, frname_len);
        }
        if (savcde) *savcde = *frcode;
        return 0;
    }

    int rc = sctx_zznamfrm_uncached_(ctx, usrctr, savnam, savcde,
                                     frname, frcode, savnam_len, frname_len);
    if (*frcode != 0) {
        frame_cache_store(ctx, frname, frname_len, *frcode);
    }
    return rc;
}

int sctx_zznamfrm_(SpiceContext *ctx, integer *usrctr, char *savnam, integer *savcde,
                   char *frname, integer *frcode, ftnlen savnam_len, ftnlen frname_len) {
    if (sctx_return_(ctx)) return 0;

    /* Fast path: check caller's own 1-slot cache (zero hashing, zero s_copy). */
    const struct spice_state_pool_0_ *p = ctx->s_pool_0_;
    if (p && !p->first && usrctr && savcde && *savcde != 0 &&
        usrctr[0] == p->subctr[0] && usrctr[1] == p->subctr[1] &&
        savnam && frname && ftn_str_eq(savnam, savnam_len, frname, frname_len)) {
        *frcode = *savcde;
        return 0;
    }

    return zznamfrm_miss(ctx, usrctr, savnam, savcde, frname, frcode, savnam_len, frname_len);
}

int sctx_namfrm_(SpiceContext *ctx, char *frname, integer *frcode, ftnlen frname_len) {
    if (sctx_return_(ctx)) return 0;

    if (frame_cache_lookup(ctx, frname, frname_len, frcode, NULL, NULL)) {
        return 0;
    }

    int rc = sctx_namfrm_uncached_(ctx, frname, frcode, frname_len);
    if (*frcode != 0) {
        frame_cache_store(ctx, frname, frname_len, *frcode);
    }
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Frame-info cache: sctx_frinfo_                                            */
/* ------------------------------------------------------------------------- */

static inline uint32_t hash_frcode(integer code) {
    uint32_t x = (uint32_t)code;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    return x;
}

static SCTX_NOINLINE int frinfo_miss(SpiceContext *ctx, integer *frcode,
                                     integer *cent, integer *frclss,
                                     integer *clssid, logical *found) {
    int rc = sctx_frinfo_uncached_(ctx, frcode, cent, frclss, clssid, found);
    if (*found && !sctx_failed_(ctx)) {
        integer code = *frcode;
        SpiceNameCache *c = ensure_name_cache(ctx);
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        read_pool_state(ctx, &p_init, p_ctr);
        if (p_init != c->fri_pool_init ||
            p_ctr[0] != c->fri_pool_ctr[0] || p_ctr[1] != c->fri_pool_ctr[1] ||
            c->fri_used >= FRINFO_CACHE_MAX_LOAD) {
            c->fri_gen++;
            if (c->fri_gen == 0) {
                memset(c->fri, 0, sizeof(c->fri));
                c->fri_gen = 1;
            }
            c->fri_used = 0;
            c->fri_pool_init = p_init;
            c->fri_pool_ctr[0] = p_ctr[0];
            c->fri_pool_ctr[1] = p_ctr[1];
        }
        uint32_t g = c->fri_gen;
        uint32_t idx = hash_frcode(code) & FRINFO_CACHE_MASK;
        for (uint32_t probe = 0; probe < FRINFO_CACHE_SLOTS; probe++) {
            FrinfoSlot *sl = &c->fri[(idx + probe) & FRINFO_CACHE_MASK];
            if (sl->gen != g) {
                sl->gen = g;
                sl->frcode = code;
                sl->cent = *cent;
                sl->frclss = *frclss;
                sl->clssid = *clssid;
                c->fri_used++;
                break;
            }
            if (sl->frcode == code) {
                sl->cent = *cent;
                sl->frclss = *frclss;
                sl->clssid = *clssid;
                break;
            }
        }
    }
    return rc;
}

int sctx_frinfo_(SpiceContext *ctx, integer *frcode, integer *cent, integer *frclss,
                 integer *clssid, logical *found) {
    if (sctx_return_(ctx)) return 0;

    integer code = *frcode;
    if (code == 1) {
        *cent = 0;
        *frclss = 1;
        *clssid = 1;
        *found = TRUE_;
        return 0;
    }

    SpiceNameCache *c = ctx->name_cache;
    int p_init = 0;
    integer p_ctr[2] = {0, 0};
    read_pool_state(ctx, &p_init, p_ctr);

    if (c && p_init == c->fri_pool_init &&
        p_ctr[0] == c->fri_pool_ctr[0] && p_ctr[1] == c->fri_pool_ctr[1]) {
        uint32_t g = c->fri_gen;
        uint32_t idx = hash_frcode(code) & FRINFO_CACHE_MASK;
        for (uint32_t probe = 0; probe < FRINFO_CACHE_SLOTS; probe++) {
            const FrinfoSlot *sl = &c->fri[(idx + probe) & FRINFO_CACHE_MASK];
            if (sl->gen != g) break;
            if (sl->frcode == code) {
                *cent = sl->cent;
                *frclss = sl->frclss;
                *clssid = sl->clssid;
                *found = TRUE_;
                return 0;
            }
        }
    }

    return frinfo_miss(ctx, frcode, cent, frclss, clssid, found);
}

/* ------------------------------------------------------------------------- */
/* Body-name cache: sctx_zzbods2c_ & sctx_bods2c_                            */
/* ------------------------------------------------------------------------- */

static int body_cache_lookup(SpiceContext *ctx, const char *name, ftnlen name_len,
                             integer *code, int *out_bod_init, integer out_bod_ctr[2]) {
    size_t len = trim_right_len(name, name_len);
    if (len == 0 || len > NAME_KEY_MAX) return 0;

    SpiceNameCache *c = ctx->name_cache;
    if (!c) return 0;

    int p_init, b_init;
    integer p_ctr[2], b_ctr[2];
    read_pool_state(ctx, &p_init, p_ctr);
    read_bod_state(ctx, &b_init, b_ctr);

    /* Require ZZBODTRN to be initialized and neither POOL nor ZZBODTRN modified. */
    if (!b_init) return 0;
    if (p_init != c->bod_pool_init ||
        p_ctr[0] != c->bod_pool_ctr[0] || p_ctr[1] != c->bod_pool_ctr[1] ||
        b_init != c->bod_sub_init ||
        b_ctr[0] != c->bod_sub_ctr[0] || b_ctr[1] != c->bod_sub_ctr[1]) {
        return 0;
    }

    uint64_t h = fnv1a_bytes(name, len);
    if (table_lookup(c->bod, c->bod_gen, name, len, h, code)) {
        if (out_bod_init) *out_bod_init = b_init;
        if (out_bod_ctr) {
            out_bod_ctr[0] = b_ctr[0];
            out_bod_ctr[1] = b_ctr[1];
        }
        return 1;
    }
    return 0;
}

static void body_cache_store(SpiceContext *ctx, const char *name, ftnlen name_len,
                             integer code, logical found) {
    if (!found || sctx_failed_(ctx)) return;
    size_t len = trim_right_len(name, name_len);
    if (len == 0 || len > NAME_KEY_MAX) return;

    int p_init, b_init;
    integer p_ctr[2], b_ctr[2];
    read_pool_state(ctx, &p_init, p_ctr);
    read_bod_state(ctx, &b_init, b_ctr);
    if (!b_init) return;

    SpiceNameCache *c = ensure_name_cache(ctx);
    if (p_init != c->bod_pool_init ||
        p_ctr[0] != c->bod_pool_ctr[0] || p_ctr[1] != c->bod_pool_ctr[1] ||
        b_init != c->bod_sub_init ||
        b_ctr[0] != c->bod_sub_ctr[0] || b_ctr[1] != c->bod_sub_ctr[1]) {
        bump_gen(c->bod, &c->bod_gen, &c->bod_used);
        c->bod_pool_init = p_init;
        c->bod_pool_ctr[0] = p_ctr[0];
        c->bod_pool_ctr[1] = p_ctr[1];
        c->bod_sub_init = b_init;
        c->bod_sub_ctr[0] = b_ctr[0];
        c->bod_sub_ctr[1] = b_ctr[1];
    }

    uint64_t h = fnv1a_bytes(name, len);
    table_insert(c->bod, &c->bod_gen, &c->bod_used, name, len, h, code);
}

static SCTX_NOINLINE int zzbods2c_miss(SpiceContext *ctx, integer *usrctr,
                                       char *savnam, integer *savcde, logical *savfnd,
                                       char *name__, integer *code, logical *found,
                                       ftnlen savnam_len, ftnlen name_len) {
    int b_init = 0;
    integer b_ctr[2] = {0, 0};
    if (body_cache_lookup(ctx, name__, name_len, code, &b_init, b_ctr)) {
        *found = TRUE_;
        if (b_init && usrctr) {
            usrctr[0] = b_ctr[0];
            usrctr[1] = b_ctr[1];
        }
        if (savnam && savnam_len > 0) {
            s_copy(savnam, name__, savnam_len, name_len);
        }
        if (savcde) *savcde = *code;
        if (savfnd) *savfnd = TRUE_;
        return 0;
    }

    int rc = sctx_zzbods2c_uncached_(ctx, usrctr, savnam, savcde, savfnd,
                                     name__, code, found, savnam_len, name_len);
    if (*found) {
        body_cache_store(ctx, name__, name_len, *code, *found);
    }
    return rc;
}

int sctx_zzbods2c_(SpiceContext *ctx, integer *usrctr, char *savnam, integer *savcde,
                   logical *savfnd, char *name__, integer *code, logical *found,
                   ftnlen savnam_len, ftnlen name_len) {
    if (sctx_return_(ctx)) return 0;

    /* Fast path: check caller's own 1-slot cache (guarded against both POOL and ZZBODTRN changes). */
    const struct spice_state_pool_0_ *p = ctx->s_pool_0_;
    const struct spice_state_zzbodtrn_0_ *b = ctx->s_zzbodtrn_0_;
    if (p && !p->first && b && !b->first && !b->nodata &&
        b->pulctr[0] == p->subctr[0] && b->pulctr[1] == p->subctr[1] &&
        usrctr && usrctr[0] == b->subctr[0] && usrctr[1] == b->subctr[1] &&
        savfnd && *savfnd && savcde &&
        savnam && name__ && ftn_str_eq(savnam, savnam_len, name__, name_len)) {
        *code = *savcde;
        *found = TRUE_;
        return 0;
    }

    return zzbods2c_miss(ctx, usrctr, savnam, savcde, savfnd,
                         name__, code, found, savnam_len, name_len);
}

int sctx_bods2c_(SpiceContext *ctx, char *name__, integer *code, logical *found,
                 ftnlen name_len) {
    if (sctx_return_(ctx)) return 0;

    if (body_cache_lookup(ctx, name__, name_len, code, NULL, NULL)) {
        *found = TRUE_;
        return 0;
    }

    int rc = sctx_bods2c_uncached_(ctx, name__, code, found, name_len);
    if (*found) {
        body_cache_store(ctx, name__, name_len, *code, *found);
    }
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Fast pure aberration-correction parser: sctx_zzprscor_                    */
/* ------------------------------------------------------------------------- */

int sctx_zzprscor_(SpiceContext *ctx, char *abcorr, logical *attblk, ftnlen abcorr_len) {
    if (sctx_return_(ctx)) return 0;

    /* Strip all ASCII spaces and uppercase (exact match to LJUCRS(0, ABCORR, TMPCOR)). */
    char buf[6];
    int n = 0;
    for (ftnlen i = 0; i < abcorr_len; i++) {
        unsigned char ch = (unsigned char)abcorr[i];
        if (ch == ' ') continue;
        if (n >= 5) {
            return sctx_zzprscor_uncached_(ctx, abcorr, attblk, abcorr_len);
        }
        if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
        buf[n++] = (char)ch;
    }
    buf[n] = '\0';

    /* Indices from zzabcorr.inc (0-based):
     *   0: GEO, 1: LT, 2: STL, 3: CNV, 4: XMT, 5: REL */
    logical geo = FALSE_, lt = FALSE_, stl = FALSE_, cnv = FALSE_, xmt = FALSE_, rel = FALSE_;
    int ok = 0;

    if (n == 4 && memcmp(buf, "NONE", 4) == 0) {
        geo = TRUE_;
        ok = 1;
    } else if (n >= 1) {
        const char *p = buf;
        int rem = n;
        if (p[0] == 'X') {
            xmt = TRUE_;
            p++;
            rem--;
        }
        if (rem == 1 && p[0] == 'S') {
            stl = TRUE_;
            ok = 1;
        } else if (rem == 2 || (rem == 4 && p[2] == '+' && p[3] == 'S')) {
            if (rem == 4) stl = TRUE_;
            if (p[0] == 'L' && p[1] == 'T') {
                lt = TRUE_;
                ok = 1;
            } else if (p[0] == 'C' && p[1] == 'N') {
                lt = TRUE_;
                cnv = TRUE_;
                ok = 1;
            } else if (p[0] == 'R' && p[1] == 'L') {
                lt = TRUE_;
                rel = TRUE_;
                ok = 1;
            }
        }
    }

    if (!ok) {
        return sctx_zzprscor_uncached_(ctx, abcorr, attblk, abcorr_len);
    }

    attblk[0] = geo;
    attblk[1] = lt;
    attblk[2] = stl;
    attblk[3] = cnv;
    attblk[4] = xmt;
    attblk[5] = rel;
    return 0;
}
