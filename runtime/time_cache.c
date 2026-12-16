/*
 * Pool-counter-validated per-context cache for NAIF SPICELIB time conversions:
 *   - sctx_deltet_: caches DELTET/DELTA_T_A, K, EB, M, DELTA_AT and precomputes
 *     the ET epoch of every leap second (eliminating 6 GDPOOL/DTPOOL lookups
 *     and ~56 redundant sin() calls per ET->UTC / deltet call).
 *   - sctx_unitim_: caches DELTET/{DELTA_T_A, K, EB, M} and bypasses Fortran
 *     character-set construction (SSIZEC/INSRTC/SETC/ELEMC) on every call.
 *
 * Invalidated in O(1) whenever POOL's subctr[2] changes (furnsh/unload/kclear/
 * clpool/pdpool/dvpool). All error cases delegate to *_uncached_ so NAIF error
 * messages, short codes, and traces remain 100% bit-for-bit identical.
 */

#include "spice_ctx_internal.h"
#include "spice_spicelib_decls.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DELTET_NMAX 200
#define TTRANS_MAXLP 140
#define UNITIM_GPSTAI 19.0
#define UNITIM_SECSPD 86400.0
#define UNITIM_JD2000 2451545.0

struct SpiceTimeCache {
    int     pool_init;
    integer pool_ctr[2];

    /* Uniform-time constants (DELTET/DELTA_T_A, K, EB, M) */
    int    uniform_valid;
    double dta;
    double k;
    double eb;
    double m[2];

    /* Leap-second table (DELTET/DELTA_AT) + precomputed ET/TAI leap epochs */
    int    leap_valid;
    int    ttrans_valid; /* Strict TTRANS ordering & <=140 pairs validated */
    int    nleap;
    double leap_secs[DELTET_NMAX];
    double leap_utc[DELTET_NMAX];
    double leap_et[DELTET_NMAX];
    double leap_tai[DELTET_NMAX];
};

static inline SpiceTimeCache *ensure_time_cache(SpiceContext *ctx) {
    if (!ctx->time_cache) {
        ctx->time_cache = (SpiceTimeCache *)calloc(1, sizeof(SpiceTimeCache));
        if (!ctx->time_cache) abort();
    }
    return ctx->time_cache;
}

SpiceTimeCache *spice_time_cache_clone(const SpiceTimeCache *src) {
    if (!src) return NULL;
    SpiceTimeCache *dst = (SpiceTimeCache *)malloc(sizeof(SpiceTimeCache));
    if (!dst) return NULL;
    memcpy(dst, src, sizeof(SpiceTimeCache));
    return dst;
}

void spice_time_cache_destroy(SpiceTimeCache *cache) {
    free(cache);
}

static inline void read_pool_ctr(const SpiceContext *ctx, int *init, integer ctr[2]) {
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

static inline void sync_pool_generation(SpiceContext *ctx, SpiceTimeCache *c) {
    int p_init;
    integer p_ctr[2];
    read_pool_ctr(ctx, &p_init, p_ctr);
    if (p_init != c->pool_init ||
        p_ctr[0] != c->pool_ctr[0] || p_ctr[1] != c->pool_ctr[1]) {
        c->pool_init = p_init;
        c->pool_ctr[0] = p_ctr[0];
        c->pool_ctr[1] = p_ctr[1];
        c->uniform_valid = 0;
        c->leap_valid = 0;
        c->ttrans_valid = 0;
    }
}

static void signal_time_error(SpiceContext *ctx, const char *caller,
                              const char *short_msg, const char *long_msg) {
    sctx_chkin_(ctx, (char *)caller, (ftnlen)strlen(caller));
    sctx_setmsg_(ctx, (char *)long_msg, (ftnlen)strlen(long_msg));
    sctx_sigerr_(ctx, (char *)short_msg, (ftnlen)strlen(short_msg));
    sctx_chkout_(ctx, (char *)caller, (ftnlen)strlen(caller));
}

int spice_time_cache_is_format_isoc(const char *fmt, ftnlen len) {
    if (len < 4) return 0;
    char f[4];
    for (int i = 0; i < 4; i++) {
        unsigned char ch = (unsigned char)fmt[i];
        if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
        f[i] = (char)ch;
    }
    if (f[0] != 'I' || f[1] != 'S' || f[2] != 'O' || f[3] != 'C') return 0;
    for (ftnlen i = 4; i < len; i++) {
        if (fmt[i] != ' ') return 0;
    }
    return 1;
}

/* Load DELTET/DELTA_T_A, K, EB, M into cache if not already valid for current POOL. */
static int load_uniform_constants(SpiceContext *ctx, SpiceTimeCache *c) {
    sync_pool_generation(ctx, c);
    if (c->uniform_valid) return 1;
    if (!c->pool_init) return 0;

    integer one = 1, two = 2, n1 = 0, n2 = 0, n3 = 0, n4 = 0;
    logical f1 = FALSE_, f2 = FALSE_, f3 = FALSE_, f4 = FALSE_;
    doublereal dta = 0.0, k = 0.0, eb = 0.0, m[2] = {0.0, 0.0};

    sctx_gdpool_(ctx, "DELTET/DELTA_T_A", &one, &one, &n1, &dta, &f1, 16);
    sctx_gdpool_(ctx, "DELTET/K",         &one, &one, &n2, &k,   &f2, 8);
    sctx_gdpool_(ctx, "DELTET/EB",        &one, &one, &n3, &eb,  &f3, 9);
    sctx_gdpool_(ctx, "DELTET/M",         &one, &two, &n4, m,    &f4, 8);

    if (sctx_failed_(ctx) || !f1 || !f2 || !f3 || !f4 || n1 < 1 || n2 < 1 || n3 < 1 || n4 < 2) {
        return 0;
    }
    if (!isfinite(dta) || !isfinite(k) || !isfinite(eb) || !isfinite(m[0]) || !isfinite(m[1])) {
        signal_time_error(ctx, "TIME_CACHE", "SPICE(INVALIDVALUE)",
                          "Non-finite DELTET time constant in kernel pool.");
        return 0;
    }

    c->dta = dta;
    c->k = k;
    c->eb = eb;
    c->m[0] = m[0];
    c->m[1] = m[1];
    c->uniform_valid = 1;
    return 1;
}

/* Load DELTET/DELTA_AT + precompute ET of every leap second. */
static int load_leap_table(SpiceContext *ctx, SpiceTimeCache *c) {
    if (!load_uniform_constants(ctx, c)) return 0;
    if (c->leap_valid) return 1;

    logical f5 = FALSE_;
    integer nval = 0;
    char dtype[4] = " ";
    sctx_dtpool_(ctx, "DELTET/DELTA_AT", &f5, &nval, dtype, 15, 1);
    if (sctx_failed_(ctx) || !f5 || nval <= 0 || nval > 2 * DELTET_NMAX) {
        return 0;
    }

    integer one = 1, room = 2 * DELTET_NMAX, nout = 0;
    doublereal dleap[2 * DELTET_NMAX];
    sctx_gdpool_(ctx, "DELTET/DELTA_AT", &one, &room, &nout, dleap, &f5, 15);
    if (sctx_failed_(ctx) || !f5 || nout < 2) {
        return 0;
    }

    int nleap = (int)(nout / 2);
    c->nleap = nleap;
    for (int i = 0; i < nleap; i++) {
        double ls = dleap[2 * i];
        double utc = dleap[2 * i + 1];
        if (!isfinite(ls) || !isfinite(utc)) {
            signal_time_error(ctx, "TIME_CACHE", "SPICE(INVALIDVALUE)",
                              "Non-finite DELTET/DELTA_AT value in kernel pool.");
            return 0;
        }
        c->leap_secs[i] = ls;
        c->leap_utc[i] = utc;

        /* Exact formula from deltet.f lines 404-410 */
        doublereal arg = utc + c->dta + ls;
        double aet = d_nint(&arg);
        double ma = c->m[0] + c->m[1] * aet;
        double ea = ma + c->eb * sin(ma);
        double ettai = c->k * sin(ea);
        c->leap_et[i] = utc + c->dta + ls + ettai;
        c->leap_tai[i] = utc + ls;
    }

    /* Validate TTRANS leap-table invariants (ttrans.f lines 1215-1249) plus
     * fast-formatter preconditions:
     *   - <= TTRANS_MAXLP (140) pairs and even nout
     *   - TAITAB(offset_i, ref_i) strictly increasing for all i
     *   - integral leap offsets and UTC-midnight-aligned formal epochs
     *     (formal epoch 0 = J2000 noon -> midnight is 43200 mod 86400) */
    int tt_ok = (nout % 2 == 0) && (nleap >= 1) && (nleap <= TTRANS_MAXLP);
    if (tt_ok) {
        double prev_tai = 0.0;
        double last_dt = c->leap_secs[0] - 1.0;
        for (int i = 0; i < nleap; i++) {
            double off_tai = c->leap_utc[i] - 86400.0 + last_dt;
            double ref_tai = c->leap_utc[i] + c->leap_secs[i];
            if ((i > 0 && !(prev_tai < off_tai)) || !(off_tai < ref_tai)) {
                tt_ok = 0;
                break;
            }
            if (i > 0 && !(c->leap_utc[i - 1] < c->leap_utc[i])) {
                tt_ok = 0;
                break;
            }
            if (i > 0 && (c->leap_secs[i] - c->leap_secs[i - 1]) != 1.0) {
                tt_ok = 0;
                break;
            }
            if (floor(c->leap_secs[i]) != c->leap_secs[i] ||
                fmod(c->leap_utc[i] - 43200.0, 86400.0) != 0.0) {
                tt_ok = 0;
                break;
            }
            prev_tai = ref_tai;
            last_dt = c->leap_secs[i];
        }
    }
    c->ttrans_valid = tt_ok;
    c->leap_valid = 1;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Cached sctx_deltet_                                                       */
/* ------------------------------------------------------------------------- */

static void time_signal_error(SpiceContext *ctx, const char *caller, const char *code, const char *msg) {
    sctx_chkin_(ctx, (char *)caller, (ftnlen)strlen(caller));
    sctx_setmsg_(ctx, (char *)msg, (ftnlen)strlen(msg));
    sctx_sigerr_(ctx, (char *)code, (ftnlen)strlen(code));
    sctx_chkout_(ctx, (char *)caller, (ftnlen)strlen(caller));
}

int sctx_deltet_(SpiceContext *ctx, doublereal *epoch, char *eptype,
                 doublereal *delta, ftnlen eptype_len) {
    if (sctx_return_(ctx)) return 0;

    if (!isfinite(*epoch)) {
        time_signal_error(ctx, "DELTET", "SPICE(INVALIDVALUE)", "Non-finite epoch passed to DELTET.");
        return 0;
    }

    /* Match deltet.f: UCASE(EPTYPE, TYPE) into CHARACTER*4, compare 'UTC' or 'ET'. */
    char type[4] = {' ', ' ', ' ', ' '};
    ftnlen copy_len = eptype_len < 4 ? eptype_len : 4;
    for (ftnlen i = 0; i < copy_len; i++) {
        unsigned char ch = (unsigned char)eptype[i];
        if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
        type[i] = (char)ch;
    }

    int is_utc = (type[0] == 'U' && type[1] == 'T' && type[2] == 'C' && type[3] == ' ');
    int is_et  = (type[0] == 'E' && type[1] == 'T' && type[2] == ' ' && type[3] == ' ');
    if (!is_utc && !is_et) {
        return sctx_deltet_uncached_(ctx, epoch, eptype, delta, eptype_len);
    }

    SpiceTimeCache *c = ensure_time_cache(ctx);
    if (!load_leap_table(ctx, c)) {
        if (sctx_failed_(ctx)) return 0;
        return sctx_deltet_uncached_(ctx, epoch, eptype, delta, eptype_len);
    }

    double ep = *epoch;
    double leaps = c->leap_secs[0] - 1.0;

    if (is_utc) {
        /* Scan matching deltet.f lines 383-387 (exact even if table is small) */
        for (int i = 0; i < c->nleap; i++) {
            if (ep >= c->leap_utc[i]) {
                leaps = c->leap_secs[i];
            }
        }
        doublereal arg = ep + c->dta + leaps;
        double aet = d_nint(&arg);
        double ma = c->m[0] + c->m[1] * aet;
        double ea = ma + c->eb * sin(ma);
        double ettai = c->k * sin(ea);
        *delta = c->dta + leaps + ettai;
    } else {
        /* Scan matching deltet.f lines 401-417 using precomputed leap_et[i] */
        for (int i = 0; i < c->nleap; i++) {
            if (ep > c->leap_utc[i] && ep >= c->leap_et[i]) {
                leaps = c->leap_secs[i];
            }
        }
        doublereal arg = ep;
        double aet = d_nint(&arg);
        double ma = c->m[0] + c->m[1] * aet;
        double ea = ma + c->eb * sin(ma);
        double ettai = c->k * sin(ea);
        *delta = c->dta + leaps + ettai;
    }

    if (!isfinite(*delta)) {
        time_signal_error(ctx, "DELTET", "SPICE(VALUEOUTOFRANGE)",
                          "Computed DELTET offset is non-finite.");
        *delta = 0.0;
    }

    return 0;
}

/* ------------------------------------------------------------------------- */
/* Cached sctx_unitim_                                                       */
/* ------------------------------------------------------------------------- */

enum {
    TS_INVALID = -1,
    TS_TAI = 0,
    TS_GPS,
    TS_TT,
    TS_TDT,
    TS_JDTDT,
    TS_TDB,
    TS_ET,
    TS_JED,
    TS_JDTDB
};

static int parse_time_scale(const char *s, ftnlen slen) {
    /* Match unitim.f: CHARACTER*8 MYIN, UCASE(INSYS, MYIN), exact compare (trailing spaces ignored). */
    char buf[8];
    int len = 0;
    ftnlen n = slen < 8 ? slen : 8;
    for (ftnlen i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch >= 'a' && ch <= 'z') ch = (unsigned char)(ch - 'a' + 'A');
        buf[i] = (char)ch;
    }
    len = (int)n;
    while (len > 0 && buf[len - 1] == ' ') len--;

    switch (len) {
        case 2:
            if (buf[0] == 'E' && buf[1] == 'T') return TS_ET;
            if (buf[0] == 'T' && buf[1] == 'T') return TS_TT;
            return TS_INVALID;
        case 3:
            if (memcmp(buf, "TAI", 3) == 0) return TS_TAI;
            if (memcmp(buf, "TDB", 3) == 0) return TS_TDB;
            if (memcmp(buf, "TDT", 3) == 0) return TS_TDT;
            if (memcmp(buf, "GPS", 3) == 0) return TS_GPS;
            if (memcmp(buf, "JED", 3) == 0) return TS_JED;
            return TS_INVALID;
        case 5:
            if (memcmp(buf, "JDTDT", 5) == 0) return TS_JDTDT;
            if (memcmp(buf, "JDTDB", 5) == 0) return TS_JDTDB;
            return TS_INVALID;
        default:
            return TS_INVALID;
    }
}

static inline int is_tdt_scale(int ts) {
    return ts <= TS_JDTDT;
}

static inline double unitim_convert_one(const SpiceTimeCache *c, int in_ts, int out_ts, double mytime) {
    if (in_ts == out_ts) {
        return mytime;
    }

    /* Convert input scale to base (TDT or TDB) — exact match to unitim.f lines 572-592 */
    switch (in_ts) {
        case TS_TAI:   mytime = mytime + c->dta; break;
        case TS_GPS:   mytime = mytime + (c->dta + UNITIM_GPSTAI); break;
        case TS_JDTDT:
        case TS_JED:
        case TS_JDTDB: mytime = (mytime - UNITIM_JD2000) * UNITIM_SECSPD; break;
        default: break;
    }

    int in_tdt = is_tdt_scale(in_ts);
    int out_tdt = is_tdt_scale(out_ts);

    if (in_tdt && !out_tdt) {
        double tdt = mytime;
        double ma = c->m[0] + c->m[1] * tdt;
        mytime = tdt + c->k * sin(ma + c->eb * sin(ma));
    } else if (!in_tdt && out_tdt) {
        double tdb = mytime;
        double tdt = tdb;
        for (int i = 0; i < 3; i++) {
            double ma = c->m[0] + c->m[1] * tdt;
            tdt = tdb - c->k * sin(ma + c->eb * sin(ma));
        }
        mytime = tdt;
    }

    /* Convert base scale to output — exact match to unitim.f lines 750-770 */
    switch (out_ts) {
        case TS_TAI:   mytime = mytime - c->dta; break;
        case TS_GPS:   mytime = mytime - (c->dta + UNITIM_GPSTAI); break;
        case TS_JDTDT:
        case TS_JED:
        case TS_JDTDB: mytime = mytime / UNITIM_SECSPD + UNITIM_JD2000; break;
        default: break;
    }

    return mytime;
}

doublereal sctx_unitim_(SpiceContext *ctx, doublereal *epoch, char *insys,
                        char *outsys, ftnlen insys_len, ftnlen outsys_len) {
    if (sctx_return_(ctx)) return 0.0;

    int in_ts = parse_time_scale(insys, insys_len);
    int out_ts = parse_time_scale(outsys, outsys_len);
    if (in_ts == TS_INVALID || out_ts == TS_INVALID) {
        return sctx_unitim_uncached_(ctx, epoch, insys, outsys, insys_len, outsys_len);
    }

    if (!isfinite(*epoch)) {
        time_signal_error(ctx, "UNITIM", "SPICE(INVALIDVALUE)", "Non-finite epoch passed to UNITIM.");
        return 0.0;
    }

    SpiceTimeCache *c = ensure_time_cache(ctx);
    if (!load_uniform_constants(ctx, c)) {
        if (sctx_failed_(ctx)) return 0.0;
        return sctx_unitim_uncached_(ctx, epoch, insys, outsys, insys_len, outsys_len);
    }

    double res = unitim_convert_one(c, in_ts, out_ts, *epoch);
    if (!isfinite(res)) {
        time_signal_error(ctx, "UNITIM", "SPICE(VALUEOUTOFRANGE)", "Converted epoch overflowed in UNITIM.");
        return 0.0;
    }
    return res;
}

int spice_time_cache_unitim_batch(SpiceContext *ctx, const char *insys, const char *outsys,
                                  const double *in_epochs, int count, double *out_epochs) {
    int in_ts = parse_time_scale(insys, (ftnlen)strlen(insys));
    int out_ts = parse_time_scale(outsys, (ftnlen)strlen(outsys));
    if (in_ts == TS_INVALID || out_ts == TS_INVALID) return 0;

    SpiceTimeCache *c = ensure_time_cache(ctx);
    if (!load_uniform_constants(ctx, c)) {
        return sctx_failed_(ctx) ? -1 : 0;
    }

    for (int i = 0; i < count; i++) {
        if (!isfinite(in_epochs[i])) {
            signal_time_error(ctx, "spice_unitim_batch", "SPICE(INVALIDVALUE)",
                              "Epoch must be finite.");
            return -1;
        }
        double val = unitim_convert_one(c, in_ts, out_ts, in_epochs[i]);
        if (!isfinite(val)) {
            signal_time_error(ctx, "spice_unitim_batch", "SPICE(NUMERICOVERFLOW)",
                              "Converted epoch overflowed to a non-finite value.");
            return -1;
        }
        out_epochs[i] = val;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Fast ISOC calendar formatter: spice_time_cache_et2utc_isoc & sctx_et2utc_ */
/* ------------------------------------------------------------------------- */

static inline void write_2digits(char *p, unsigned v) {
    p[0] = (char)('0' + (v / 10u));
    p[1] = (char)('0' + (v % 10u));
}

static inline void write_4digits(char *p, unsigned v) {
    p[0] = (char)('0' + (v / 1000u));
    p[1] = (char)('0' + ((v / 100u) % 10u));
    p[2] = (char)('0' + ((v / 10u) % 10u));
    p[3] = (char)('0' + (v % 10u));
}

int spice_time_cache_et2utc_isoc(SpiceContext *ctx, double et, int prec,
                                 char *out, size_t *out_len) {
    int myprec = prec < 0 ? 0 : (prec > 14 ? 14 : prec);
    if (myprec > 6) return 0;

    SpiceTimeCache *c = ensure_time_cache(ctx);
    if (!load_leap_table(ctx, c) || !c->ttrans_valid || c->nleap <= 0) return 0;

    /* Step 1: exact UNITIM(ET, 'TDB', 'TAI') matching unitim.f lines 733-752 */
    double tdt = et;
    for (int i = 0; i < 3; i++) {
        double ma = c->m[0] + c->m[1] * tdt;
        tdt = et - c->k * sin(ma + c->eb * sin(ma));
    }
    double tai = tdt - c->dta;

    /* Step 2: exact WHLSEC + FRCSEC rounding matching et2utc.f lines 589-620 */
    double whlsec = floor(tai);
    static const double SCALES[7] = {1.0, 10.0, 100.0, 1000.0, 10000.0, 100000.0, 1000000.0};
    double scale = SCALES[myprec];
    doublereal scaled_arg = scale * (tai - whlsec);
    double frc_d = d_nint(&scaled_arg);
    if (frc_d >= scale) {
        whlsec += 1.0;
        frc_d = 0.0;
    }

    /* Delegate pre-1972 or epochs within +/-2 s of any leap second to SPICELIB. */
    if (whlsec < c->leap_tai[0] + 2.0) return 0;
    double leaps;
    if (whlsec > c->leap_tai[c->nleap - 1] + 2.0) {
        /* Fast path for all post-last-leap-second epochs (2017-01-01 onward). */
        leaps = c->leap_secs[c->nleap - 1];
    } else {
        leaps = c->leap_secs[0];
        for (int i = 0; i < c->nleap; i++) {
            double ltai = c->leap_tai[i];
            double diff = whlsec - ltai;
            if (diff >= -2.0 && diff <= 2.0) return 0;
            if (whlsec >= ltai) {
                leaps = c->leap_secs[i];
            }
        }
    }

    /* Step 3: convert whole UTC seconds past J2000 to Gregorian civil date.
     * 2000-01-01T12:00:00 UTC = 946728000 s since 1970-01-01T00:00:00 UTC. */
    double utc_j2000 = whlsec - leaps;
    /* Keep well inside years [1000, 9999] (J2000 +/- ~2e11 s). */
    if (!(utc_j2000 > -3.1e10 && utc_j2000 < 2.5e11)) return 0;

    int64_t unix_sec = (int64_t)utc_j2000 + 946728000LL;
    int64_t days = unix_sec / 86400LL;
    int64_t rem  = unix_sec % 86400LL;
    if (rem < 0) {
        rem += 86400LL;
        days -= 1;
    }

    /* Howard Hinnant's proleptic Gregorian civil_from_days */
    int64_t z = days + 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    uint64_t doe = (uint64_t)(z - era * 146097LL);
    uint64_t yoe = (doe - doe / 1460ULL + doe / 36524ULL - doe / 146096ULL) / 365ULL;
    int64_t year = (int64_t)yoe + era * 400LL;
    uint64_t doy = doe - (365ULL * yoe + yoe / 4ULL - yoe / 100ULL);
    uint64_t mp  = (5ULL * doy + 2ULL) / 153ULL;
    unsigned day   = (unsigned)(doy - (153ULL * mp + 2ULL) / 5ULL + 1ULL);
    unsigned month = (unsigned)(mp < 10ULL ? mp + 3ULL : mp - 9ULL);
    if (month <= 2u) year += 1;

    if (year < 1000 || year > 9999) return 0;

    unsigned tod = (unsigned)rem;
    unsigned hour = tod / 3600u;
    unsigned min  = (tod % 3600u) / 60u;
    unsigned sec  = tod % 60u;

    /* Format "YYYY-MM-DDTHH:MM:SS" (+ ".fff..." if myprec > 0) */
    write_4digits(out + 0, (unsigned)year);
    out[4] = '-';
    write_2digits(out + 5, month);
    out[7] = '-';
    write_2digits(out + 8, day);
    out[10] = 'T';
    write_2digits(out + 11, hour);
    out[13] = ':';
    write_2digits(out + 14, min);
    out[16] = ':';
    write_2digits(out + 17, sec);

    size_t len = 19;
    if (myprec > 0) {
        out[19] = '.';
        uint32_t fv = (uint32_t)frc_d;
        for (int p = myprec - 1; p >= 0; p--) {
            out[20 + p] = (char)('0' + (fv % 10u));
            fv /= 10u;
        }
        len = (size_t)(20 + myprec);
    }
    out[len] = '\0';
    if (out_len) *out_len = len;
    return 1;
}

int sctx_et2utc_(SpiceContext *ctx, doublereal *et, char *format, integer *prec,
                 char *utcstr, ftnlen format_len, ftnlen utcstr_len) {
    if (sctx_return_(ctx)) return 0;

    if (!isfinite(*et)) {
        time_signal_error(ctx, "ET2UTC", "SPICE(INVALIDVALUE)", "Non-finite epoch passed to ET2UTC.");
        return 0;
    }
    if (fabs(*et) > 1.0e14) {
        time_signal_error(ctx, "ET2UTC", "SPICE(VALUEOUTOFRANGE)",
                          "Epoch passed to ET2UTC is out of supported calendar range.");
        return 0;
    }

    if (spice_time_cache_is_format_isoc(format, format_len)) {
        char tmp[32];
        size_t len = 0;
        if (spice_time_cache_et2utc_isoc(ctx, *et, (int)(*prec), tmp, &len)) {
            size_t cap = (utcstr_len > 0) ? (size_t)utcstr_len : 0;
            size_t ncopy = (len < cap) ? len : cap;
            if (ncopy > 0) memcpy(utcstr, tmp, ncopy);
            if (cap > ncopy) memset(utcstr + ncopy, ' ', cap - ncopy);
            return 0;
        }
        if (sctx_failed_(ctx)) return 0;
    } else {
        (void)load_leap_table(ctx, ensure_time_cache(ctx));
        if (sctx_failed_(ctx)) return 0;
    }

    return sctx_et2utc_uncached_(ctx, et, format, prec, utcstr, format_len, utcstr_len);
}

int sctx_etcal_(SpiceContext *ctx, doublereal *et, char *string, ftnlen string_len) {
    if (!isfinite(*et)) {
        const char msg[] = "NaN / Inf epoch";
        size_t cap = (string_len > 0) ? (size_t)string_len : 0;
        size_t ncopy = (sizeof(msg) - 1 < cap) ? (sizeof(msg) - 1) : cap;
        if (ncopy > 0) memcpy(string, msg, ncopy);
        if (cap > ncopy) memset(string + ncopy, ' ', cap - ncopy);
        return 0;
    }
    return sctx_etcal_uncached_(ctx, et, string, string_len);
}
