/*
 * Multi-slot O(1) per-context caches for SPICELIB name/frame/metadata lookups:
 *   - Frame names:    sctx_zznamfrm_ / sctx_namfrm_ (validated vs POOL subctr)
 *   - Frame info:     sctx_frinfo_                  (validated vs POOL subctr)
 *   - TK frames:      sctx_tkfram_                  (validated vs POOL subctr)
 *   - Body names:     sctx_zzbods2c_ / sctx_bods2c_ (validated vs POOL + ZZBODTRN subctr)
 *   - Abcorr strings: sctx_zzprscor_                (pure 15-entry fast parser)
 *   - CK metadata:    sctx_ckmeta_ / sctx_zzsclk_   (validated vs POOL subctr)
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
#define NAME_KEY_MAX     40u  /* Frame names <= 32, body names <= 36; keeps NameSlot 64 B */

#define FRINFO_CACHE_SLOTS 64u
#define FRINFO_CACHE_MASK  (FRINFO_CACHE_SLOTS - 1u)
#define FRINFO_CACHE_MAX_LOAD 40u

#define TKFRAM_CACHE_SLOTS 64u
#define TKFRAM_CACHE_MASK  (TKFRAM_CACHE_SLOTS - 1u)
#define TKFRAM_CACHE_MAX_LOAD 40u

#define CKMETA_CACHE_SLOTS 32u
#define CKMETA_CACHE_MASK  (CKMETA_CACHE_SLOTS - 1u)
#define CKMETA_CACHE_MAX_LOAD 20u

#define ZZSCLK_CACHE_SLOTS 32u
#define ZZSCLK_CACHE_MASK  (ZZSCLK_CACHE_SLOTS - 1u)
#define ZZSCLK_CACHE_MAX_LOAD 20u

typedef struct {
    uint32_t gen;
    integer  ckid;
    uint8_t  has_sclk;
    uint8_t  has_spk;
    integer  sclk_id;
    integer  spk_id;
} CkmetaSlot;

typedef struct {
    uint32_t gen;
    integer  sclkid;
    logical  ok;
} ZzsclkSlot;

typedef struct {
    uint32_t gen;
    integer  frcode;
    integer  cent;
    integer  frclss;
    integer  clssid;
} FrinfoSlot;

typedef struct {
    uint32_t   gen;
    integer    frcode;
    integer    frame;
    doublereal rot[9];
} TkframSlot;

typedef struct {
    uint64_t hash;
    uint32_t gen;
    uint16_t len;
    integer  code;
    char     key[NAME_KEY_MAX];
} NameSlot;

typedef struct {
    int      pool_init;
    integer  pool_ctr[2];
    uint32_t gen;
    uint32_t used;
} PoolTableMeta;

struct SpiceNameCache {
    PoolTableMeta frm_meta;
    NameSlot      frm[NAME_CACHE_SLOTS];

    PoolTableMeta fri_meta;
    FrinfoSlot    fri[FRINFO_CACHE_SLOTS];

    PoolTableMeta tk_meta;
    TkframSlot    tk[TKFRAM_CACHE_SLOTS];

    PoolTableMeta ckm_meta;
    CkmetaSlot    ckm[CKMETA_CACHE_SLOTS];

    PoolTableMeta zsc_meta;
    ZzsclkSlot    zsc[ZZSCLK_CACHE_SLOTS];

    /* Body-name table (invalidated on POOL or ZZBODTRN subctr change) */
    PoolTableMeta bod_meta;
    int           bod_sub_init;
    integer       bod_sub_ctr[2];
    NameSlot      bod[NAME_CACHE_SLOTS];
};

static inline SpiceNameCache *ensure_name_cache(SpiceContext *ctx) {
    if (!ctx->name_cache) {
        ctx->name_cache = (SpiceNameCache *)calloc(1, sizeof(SpiceNameCache));
        if (!ctx->name_cache) return NULL;
        ctx->name_cache->frm_meta.gen = 1;
        ctx->name_cache->fri_meta.gen = 1;
        ctx->name_cache->tk_meta.gen = 1;
        ctx->name_cache->ckm_meta.gen = 1;
        ctx->name_cache->zsc_meta.gen = 1;
        ctx->name_cache->bod_meta.gen = 1;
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

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define SCTX_LITTLE_ENDIAN 1
/* Load n (1..7) bytes blank-padded to 8. Assembled in a register: writing a small
 * buffer and reloading it as one word would stall on store forwarding. */
static inline uint64_t load_padded8(const char *s, ftnlen n) {
    uint64_t v;
    if (n >= 4) {
        uint32_t lo, hi;
        memcpy(&lo, s, 4);
        memcpy(&hi, s + n - 4, 4);
        v = (uint64_t)lo | ((uint64_t)hi << (8 * (n - 4)));
    } else if (n >= 2) {
        uint16_t lo, hi;
        memcpy(&lo, s, 2);
        memcpy(&hi, s + n - 2, 2);
        v = (uint64_t)lo | ((uint64_t)hi << (8 * (n - 2)));
    } else {
        v = (unsigned char)s[0];
    }
    return v | (0x2020202020202020ULL << (8 * n));
}
#endif

/* Fortran equality: the shorter string compares as if blank-padded. */
static inline int ftn_str_eq(const char *a, ftnlen la, const char *b, ftnlen lb) {
    if (la < 0) la = 0;
    if (lb < 0) lb = 0;
    if (la < lb) {
        const char *s = a; a = b; b = s;
        ftnlen l = la; la = lb; lb = l;
    }
    ftnlen n = lb;
    ftnlen i = 0;
    while (i + 8 <= n) {
        uint64_t wa, wb;
        memcpy(&wa, a + i, 8);
        memcpy(&wb, b + i, 8);
        if (wa != wb) return 0;
        i += 8;
    }
#ifdef SCTX_LITTLE_ENDIAN
    if (i < n && i + 8 <= la) {
        uint64_t wa;
        memcpy(&wa, a + i, 8);
        return wa == load_padded8(b + i, n - i) && all_spaces(a + i + 8, la - i - 8);
    }
#endif
    while (i < n) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return all_spaces(a + n, la - n);
}

static inline uint64_t fnv1a_bytes(const char *s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static inline int pool_table_matches(const PoolTableMeta *m, int p_init, const integer p_ctr[2]) {
    return p_init == m->pool_init &&
           p_ctr[0] == m->pool_ctr[0] && p_ctr[1] == m->pool_ctr[1];
}

static inline void pool_table_bump(PoolTableMeta *m, void *slots, size_t bytes) {
    m->gen++;
    if (m->gen == 0) {
        memset(slots, 0, bytes);
        m->gen = 1;
    }
    m->used = 0;
}

static inline void pool_table_sync(PoolTableMeta *m, void *slots, size_t bytes,
                                   uint32_t max_load, int p_init, const integer p_ctr[2]) {
    if (!pool_table_matches(m, p_init, p_ctr) || m->used >= max_load) {
        pool_table_bump(m, slots, bytes);
        m->pool_init = p_init;
        m->pool_ctr[0] = p_ctr[0];
        m->pool_ctr[1] = p_ctr[1];
    }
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

static inline void table_insert(NameSlot *slots, PoolTableMeta *m,
                                const char *key, size_t len, uint64_t h,
                                integer code) {
    if (m->used >= NAME_CACHE_MAX_LOAD) {
        pool_table_bump(m, slots, NAME_CACHE_SLOTS * sizeof(NameSlot));
    }
    uint32_t g = m->gen;
    uint32_t idx = (uint32_t)(h & NAME_CACHE_MASK);
    for (uint32_t probe = 0; probe < NAME_CACHE_SLOTS; probe++) {
        NameSlot *sl = &slots[(idx + probe) & NAME_CACHE_MASK];
        if (sl->gen != g) {
            sl->hash = h;
            sl->gen = g;
            sl->len = (uint16_t)len;
            sl->code = code;
            memcpy(sl->key, key, len);
            m->used++;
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
    size_t len = sctx_ftn_trimmed_len(frname, frname_len);
    if (len == 0 || len > NAME_KEY_MAX) return 0;

    SpiceNameCache *c = ctx->name_cache;
    if (!c) return 0;

    int p_init;
    integer p_ctr[2];
    sctx_read_pool_state(ctx, &p_init, p_ctr);
    if (!pool_table_matches(&c->frm_meta, p_init, p_ctr)) {
        return 0;
    }

    uint64_t h = fnv1a_bytes(frname, len);
    if (table_lookup(c->frm, c->frm_meta.gen, frname, len, h, frcode)) {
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
    size_t len = sctx_ftn_trimmed_len(frname, frname_len);
    if (len == 0 || len > NAME_KEY_MAX) return;

    SpiceNameCache *c = ensure_name_cache(ctx);
    if (!c) return;
    int p_init;
    integer p_ctr[2];
    sctx_read_pool_state(ctx, &p_init, p_ctr);
    pool_table_sync(&c->frm_meta, c->frm, sizeof(c->frm), NAME_CACHE_MAX_LOAD, p_init, p_ctr);

    uint64_t h = fnv1a_bytes(frname, len);
    table_insert(c->frm, &c->frm_meta, frname, len, h, frcode);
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

static inline uint32_t hash_i32(integer code) {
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
        SpiceNameCache *c = ensure_name_cache(ctx);
        if (!c) return rc;
        integer code = *frcode;
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        sctx_read_pool_state(ctx, &p_init, p_ctr);
        pool_table_sync(&c->fri_meta, c->fri, sizeof(c->fri),
                        FRINFO_CACHE_MAX_LOAD, p_init, p_ctr);
        uint32_t g = c->fri_meta.gen;
        uint32_t idx = hash_i32(code) & FRINFO_CACHE_MASK;
        for (uint32_t probe = 0; probe < FRINFO_CACHE_SLOTS; probe++) {
            FrinfoSlot *sl = &c->fri[(idx + probe) & FRINFO_CACHE_MASK];
            if (sl->gen != g) {
                sl->gen = g;
                sl->frcode = code;
                sl->cent = *cent;
                sl->frclss = *frclss;
                sl->clssid = *clssid;
                c->fri_meta.used++;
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
    if (c) {
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        sctx_read_pool_state(ctx, &p_init, p_ctr);
        if (pool_table_matches(&c->fri_meta, p_init, p_ctr)) {
            uint32_t g = c->fri_meta.gen;
            uint32_t idx = hash_i32(code) & FRINFO_CACHE_MASK;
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
    }

    return frinfo_miss(ctx, frcode, cent, frclss, clssid, found);
}

/* ------------------------------------------------------------------------- */
/* TK frame cache: sctx_tkfram_                                              */
/* ------------------------------------------------------------------------- */

static SCTX_NOINLINE int tkfram_miss(SpiceContext *ctx, integer *frcode,
                                     doublereal *rot, integer *frame,
                                     logical *found) {
    int rc = sctx_tkfram_uncached_(ctx, frcode, rot, frame, found);
    if (*found && !sctx_failed_(ctx)) {
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        sctx_read_pool_state(ctx, &p_init, p_ctr);
        if (p_init) {
            SpiceNameCache *c = ensure_name_cache(ctx);
            if (!c) return rc;
            integer code = *frcode;
            pool_table_sync(&c->tk_meta, c->tk, sizeof(c->tk),
                            TKFRAM_CACHE_MAX_LOAD, p_init, p_ctr);
            uint32_t g = c->tk_meta.gen;
            uint32_t idx = hash_i32(code) & TKFRAM_CACHE_MASK;
            for (uint32_t probe = 0; probe < TKFRAM_CACHE_SLOTS; probe++) {
                TkframSlot *sl = &c->tk[(idx + probe) & TKFRAM_CACHE_MASK];
                if (sl->gen != g) {
                    sl->gen = g;
                    sl->frcode = code;
                    sl->frame = *frame;
                    memcpy(sl->rot, rot, 9 * sizeof(doublereal));
                    c->tk_meta.used++;
                    break;
                }
                if (sl->frcode == code) {
                    sl->frame = *frame;
                    memcpy(sl->rot, rot, 9 * sizeof(doublereal));
                    break;
                }
            }
        }
    }
    return rc;
}

int sctx_tkfram_(SpiceContext *ctx, integer *frcode, doublereal *rot,
                 integer *frame, logical *found) {
    if (sctx_return_(ctx)) return 0;

    SpiceNameCache *c = ctx->name_cache;
    if (c) {
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        sctx_read_pool_state(ctx, &p_init, p_ctr);
        if (p_init && pool_table_matches(&c->tk_meta, p_init, p_ctr)) {
            integer code = *frcode;
            uint32_t g = c->tk_meta.gen;
            uint32_t idx = hash_i32(code) & TKFRAM_CACHE_MASK;
            for (uint32_t probe = 0; probe < TKFRAM_CACHE_SLOTS; probe++) {
                const TkframSlot *sl = &c->tk[(idx + probe) & TKFRAM_CACHE_MASK];
                if (sl->gen != g) break;
                if (sl->frcode == code) {
                    memcpy(rot, sl->rot, 9 * sizeof(doublereal));
                    *frame = sl->frame;
                    *found = TRUE_;
                    return 0;
                }
            }
        }
    }

    return tkfram_miss(ctx, frcode, rot, frame, found);
}

/* ------------------------------------------------------------------------- */
/* Body-name cache: sctx_zzbods2c_ & sctx_bods2c_                            */
/* ------------------------------------------------------------------------- */

static int body_cache_lookup(SpiceContext *ctx, const char *name, ftnlen name_len,
                             integer *code, int *out_bod_init, integer out_bod_ctr[2]) {
    size_t len = sctx_ftn_trimmed_len(name, name_len);
    if (len == 0 || len > NAME_KEY_MAX) return 0;

    SpiceNameCache *c = ctx->name_cache;
    if (!c) return 0;

    int p_init, b_init;
    integer p_ctr[2], b_ctr[2];
    sctx_read_pool_state(ctx, &p_init, p_ctr);
    sctx_read_bod_state(ctx, &b_init, b_ctr);

    /* Require ZZBODTRN to be initialized and neither POOL nor ZZBODTRN modified. */
    if (!b_init) return 0;
    if (!pool_table_matches(&c->bod_meta, p_init, p_ctr) ||
        b_init != c->bod_sub_init ||
        b_ctr[0] != c->bod_sub_ctr[0] || b_ctr[1] != c->bod_sub_ctr[1]) {
        return 0;
    }

    uint64_t h = fnv1a_bytes(name, len);
    if (table_lookup(c->bod, c->bod_meta.gen, name, len, h, code)) {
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
    size_t len = sctx_ftn_trimmed_len(name, name_len);
    if (len == 0 || len > NAME_KEY_MAX) return;

    int p_init, b_init;
    integer p_ctr[2], b_ctr[2];
    sctx_read_pool_state(ctx, &p_init, p_ctr);
    sctx_read_bod_state(ctx, &b_init, b_ctr);
    if (!b_init) return;

    SpiceNameCache *c = ensure_name_cache(ctx);
    if (!c) return;
    if (!pool_table_matches(&c->bod_meta, p_init, p_ctr) ||
        b_init != c->bod_sub_init ||
        b_ctr[0] != c->bod_sub_ctr[0] || b_ctr[1] != c->bod_sub_ctr[1]) {
        pool_table_bump(&c->bod_meta, c->bod, sizeof(c->bod));
        c->bod_meta.pool_init = p_init;
        c->bod_meta.pool_ctr[0] = p_ctr[0];
        c->bod_meta.pool_ctr[1] = p_ctr[1];
        c->bod_sub_init = b_init;
        c->bod_sub_ctr[0] = b_ctr[0];
        c->bod_sub_ctr[1] = b_ctr[1];
    }

    uint64_t h = fnv1a_bytes(name, len);
    table_insert(c->bod, &c->bod_meta, name, len, h, code);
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

/* ------------------------------------------------------------------------- */
/* CK metadata & SCLK existence caches: sctx_ckmeta_ & sctx_zzsclk_          */
/* ------------------------------------------------------------------------- */

static inline int parse_ckmeta_kind(const char *meta, ftnlen len) {
    if (len <= 0) return -1;
    const char *p = meta;
    size_t tlen = (size_t)len;
    if (p[0] == ' ' || p[tlen - 1] == ' ') {
        while (tlen > 0 && *p == ' ') { p++; tlen--; }
        tlen = sctx_ftn_trimmed_len(p, (ftnlen)tlen);
    }
    if (tlen == 4 &&
        ((unsigned char)p[0] | 0x20u) == 's' && ((unsigned char)p[1] | 0x20u) == 'c' &&
        ((unsigned char)p[2] | 0x20u) == 'l' && ((unsigned char)p[3] | 0x20u) == 'k') {
        return 0;
    }
    if (tlen == 3 &&
        ((unsigned char)p[0] | 0x20u) == 's' && ((unsigned char)p[1] | 0x20u) == 'p' &&
        ((unsigned char)p[2] | 0x20u) == 'k') {
        return 1;
    }
    return -1;
}

static SCTX_NOINLINE int ckmeta_miss(SpiceContext *ctx, integer *ckid, char *meta,
                                     integer *idcode, ftnlen meta_len, int kind) {
    int rc = sctx_ckmeta_uncached_(ctx, ckid, meta, idcode, meta_len);
    if (!sctx_failed_(ctx) && kind >= 0) {
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        sctx_read_pool_state(ctx, &p_init, p_ctr);
        if (p_init) {
            SpiceNameCache *c = ensure_name_cache(ctx);
            if (!c) return rc;
            integer code = *ckid;
            pool_table_sync(&c->ckm_meta, c->ckm, sizeof(c->ckm),
                            CKMETA_CACHE_MAX_LOAD, p_init, p_ctr);
            uint32_t g = c->ckm_meta.gen;
            uint32_t idx = hash_i32(code) & CKMETA_CACHE_MASK;
            for (uint32_t probe = 0; probe < CKMETA_CACHE_SLOTS; probe++) {
                CkmetaSlot *sl = &c->ckm[(idx + probe) & CKMETA_CACHE_MASK];
                if (sl->gen != g) {
                    sl->gen = g;
                    sl->ckid = code;
                    sl->has_sclk = 0;
                    sl->has_spk = 0;
                    c->ckm_meta.used++;
                }
                if (sl->ckid == code) {
                    if (kind == 0) { sl->has_sclk = 1; sl->sclk_id = *idcode; }
                    else           { sl->has_spk  = 1; sl->spk_id  = *idcode; }
                    break;
                }
            }
        }
    }
    return rc;
}

int sctx_ckmeta_(SpiceContext *ctx, integer *ckid, char *meta,
                 integer *idcode, ftnlen meta_len) {
    if (sctx_return_(ctx)) return 0;
    int kind = parse_ckmeta_kind(meta, meta_len);
    SpiceNameCache *c = ctx->name_cache;
    if (c && kind >= 0 && !sctx_failed_(ctx)) {
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        sctx_read_pool_state(ctx, &p_init, p_ctr);
        if (p_init && pool_table_matches(&c->ckm_meta, p_init, p_ctr)) {
            integer code = *ckid;
            uint32_t g = c->ckm_meta.gen;
            uint32_t idx = hash_i32(code) & CKMETA_CACHE_MASK;
            for (uint32_t probe = 0; probe < CKMETA_CACHE_SLOTS; probe++) {
                const CkmetaSlot *sl = &c->ckm[(idx + probe) & CKMETA_CACHE_MASK];
                if (sl->gen != g) break;
                if (sl->ckid == code) {
                    if (kind == 0 && sl->has_sclk) { *idcode = sl->sclk_id; return 0; }
                    if (kind == 1 && sl->has_spk)  { *idcode = sl->spk_id;  return 0; }
                    break;
                }
            }
        }
    }
    return ckmeta_miss(ctx, ckid, meta, idcode, meta_len, kind);
}

static SCTX_NOINLINE logical zzsclk_miss(SpiceContext *ctx, integer *ckid, integer *sclkid) {
    logical ok = sctx_zzsclk_uncached_(ctx, ckid, sclkid);
    if (!sctx_failed_(ctx) && *sclkid != INT32_MIN) {
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        sctx_read_pool_state(ctx, &p_init, p_ctr);
        if (p_init) {
            SpiceNameCache *c = ensure_name_cache(ctx);
            if (!c) return ok;
            integer code = *sclkid;
            pool_table_sync(&c->zsc_meta, c->zsc, sizeof(c->zsc),
                            ZZSCLK_CACHE_MAX_LOAD, p_init, p_ctr);
            uint32_t g = c->zsc_meta.gen;
            uint32_t idx = hash_i32(code) & ZZSCLK_CACHE_MASK;
            for (uint32_t probe = 0; probe < ZZSCLK_CACHE_SLOTS; probe++) {
                ZzsclkSlot *sl = &c->zsc[(idx + probe) & ZZSCLK_CACHE_MASK];
                if (sl->gen != g) {
                    sl->gen = g;
                    sl->sclkid = code;
                    sl->ok = ok;
                    c->zsc_meta.used++;
                    break;
                }
                if (sl->sclkid == code) {
                    sl->ok = ok;
                    break;
                }
            }
        }
    }
    return ok;
}

logical sctx_zzsclk_(SpiceContext *ctx, integer *ckid, integer *sclkid) {
    if (sctx_return_(ctx)) return FALSE_;
    SpiceNameCache *c = ctx->name_cache;
    if (c && *sclkid != INT32_MIN && !sctx_failed_(ctx)) {
        int p_init = 0;
        integer p_ctr[2] = {0, 0};
        sctx_read_pool_state(ctx, &p_init, p_ctr);
        if (p_init && pool_table_matches(&c->zsc_meta, p_init, p_ctr)) {
            integer code = *sclkid;
            uint32_t g = c->zsc_meta.gen;
            uint32_t idx = hash_i32(code) & ZZSCLK_CACHE_MASK;
            for (uint32_t probe = 0; probe < ZZSCLK_CACHE_SLOTS; probe++) {
                const ZzsclkSlot *sl = &c->zsc[(idx + probe) & ZZSCLK_CACHE_MASK];
                if (sl->gen != g) break;
                if (sl->sclkid == code) return sl->ok;
            }
        }
    }
    return zzsclk_miss(ctx, ckid, sclkid);
}
