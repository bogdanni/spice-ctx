#include "spice_ctx.h"
#include "spice_ctx_internal.h"
#include "spice_spicelib_decls.h"
#include "time_cache.h"

#include <math.h>
#include <string.h>

/* Safe symmetric epoch bound for SPICELIB calendar formatting (~ +/-3.17 Myr from J2000),
 * keeping TTRANS 32-bit day numbers well within INT32_MIN..INT32_MAX. */
#define SPICE_ET2UTC_MAX_ABS_ET 1.0e14

static void signal_batch_error(SpiceContext *ctx, const char *caller,
                               const char *short_msg, const char *long_msg) {
    sctx_chkin_(ctx, (char *)caller, (ftnlen)strlen(caller));
    sctx_setmsg_(ctx, (char *)long_msg, (ftnlen)strlen(long_msg));
    sctx_sigerr_(ctx, (char *)short_msg, (ftnlen)strlen(short_msg));
    sctx_chkout_(ctx, (char *)caller, (ftnlen)strlen(caller));
}

static int check_finite_epoch(SpiceContext *ctx, const char *caller, double epoch) {
    if (!isfinite(epoch)) {
        signal_batch_error(ctx, caller, "SPICE(INVALIDVALUE)", "Epoch must be finite.");
        return -1;
    }
    return 0;
}

static int check_et2utc_epoch(SpiceContext *ctx, const char *caller, double et) {
    if (!isfinite(et)) {
        signal_batch_error(ctx, caller, "SPICE(INVALIDVALUE)", "Epoch passed to et2utc must be finite.");
        return -1;
    }
    if (fabs(et) > SPICE_ET2UTC_MAX_ABS_ET) {
        signal_batch_error(ctx, caller, "SPICE(VALUEOUTOFRANGE)",
                           "Epoch passed to et2utc is outside the supported calendar range [-1e14, 1e14] s.");
        return -1;
    }
    return 0;
}

static size_t ftn_trimmed_len(const char *fbuf, size_t cap) {
    size_t n = cap;
    while (n > 0 && fbuf[n - 1] == ' ') n--;
    return n;
}

static int copy_ftn_exact(SpiceContext *ctx, const char *caller,
                          const char *fbuf, size_t fcap, char *dst, int lenout) {
    size_t tlen = ftn_trimmed_len(fbuf, fcap);
    if (tlen >= (size_t)lenout) {
        signal_batch_error(ctx, caller, "SPICE(STRINGTOOSHORT)",
                           "Output string buffer is too small for the formatted result.");
        return -1;
    }
    if (tlen > 0) memcpy(dst, fbuf, tlen);
    dst[tlen] = '\0';
    return 0;
}

static inline void transpose_f2c_3x3(const doublereal fmat[9], double cmat[3][3]) {
    cmat[0][0] = fmat[0]; cmat[0][1] = fmat[3]; cmat[0][2] = fmat[6];
    cmat[1][0] = fmat[1]; cmat[1][1] = fmat[4]; cmat[1][2] = fmat[7];
    cmat[2][0] = fmat[2]; cmat[2][1] = fmat[5]; cmat[2][2] = fmat[8];
}

static inline void transpose_c2f_3x3(const double cmat[3][3], doublereal fmat[9]) {
    fmat[0] = cmat[0][0]; fmat[3] = cmat[0][1]; fmat[6] = cmat[0][2];
    fmat[1] = cmat[1][0]; fmat[4] = cmat[1][1]; fmat[7] = cmat[1][2];
    fmat[2] = cmat[2][0]; fmat[5] = cmat[2][1]; fmat[8] = cmat[2][2];
}

int spice_unitim_batch(SpiceContext *ctx, int n, const double *epochs,
                       const char *insys, const char *outsys, double *out) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!epochs || !insys || !outsys || !out) {
        signal_batch_error(ctx, "spice_unitim_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_unitim_batch.");
        return -1;
    }
    if (!*insys || !*outsys) {
        signal_batch_error(ctx, "spice_unitim_batch", "SPICE(EMPTYSTRING)",
                           "Empty time system string passed to spice_unitim_batch.");
        return -1;
    }
    int fast_rc = spice_time_cache_unitim_batch(ctx, insys, outsys, epochs, n, out);
    if (fast_rc != 0) {
        return fast_rc > 0 ? 0 : -1;
    }
    ftnlen in_len = (ftnlen)strlen(insys);
    ftnlen out_len = (ftnlen)strlen(outsys);
    for (int i = 0; i < n; i++) {
        if (check_finite_epoch(ctx, "spice_unitim_batch", epochs[i]) != 0) return -1;
        doublereal ep = epochs[i];
        doublereal val = sctx_unitim_(ctx, &ep, (char *)insys, (char *)outsys, in_len, out_len);
        if (sctx_failed_(ctx)) return -1;
        if (!isfinite(val)) {
            signal_batch_error(ctx, "spice_unitim_batch", "SPICE(NUMERICOVERFLOW)",
                               "Converted epoch overflowed to a non-finite value.");
            return -1;
        }
        out[i] = val;
    }
    return 0;
}

int spice_spkezp_batch(SpiceContext *ctx, int targ, int n, const double *ets,
                       const char *ref, const char *abcorr, int obs,
                       double ptarg[][3], double *lt) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!ets || !ref || !abcorr || !ptarg) {
        signal_batch_error(ctx, "spice_spkezp_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_spkezp_batch.");
        return -1;
    }
    if (!*ref || !*abcorr) {
        signal_batch_error(ctx, "spice_spkezp_batch", "SPICE(EMPTYSTRING)",
                           "Empty string passed to spice_spkezp_batch.");
        return -1;
    }
    integer t = (integer)targ;
    integer o = (integer)obs;
    ftnlen ref_len = (ftnlen)strlen(ref);
    ftnlen abc_len = (ftnlen)strlen(abcorr);
    doublereal lt_tmp = 0.0;
    for (int i = 0; i < n; i++) {
        if (check_finite_epoch(ctx, "spice_spkezp_batch", ets[i]) != 0) return -1;
        doublereal et = ets[i];
        doublereal *lt_ptr = lt ? &lt[i] : &lt_tmp;
        sctx_spkezp_(ctx, &t, &et, (char *)ref, (char *)abcorr, &o,
                     ptarg[i], lt_ptr, ref_len, abc_len);
        if (sctx_failed_(ctx)) return -1;
    }
    return 0;
}

int spice_spkez_batch(SpiceContext *ctx, int targ, int n, const double *ets,
                      const char *ref, const char *abcorr, int obs,
                      double starg[][6], double *lt) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!ets || !ref || !abcorr || !starg) {
        signal_batch_error(ctx, "spice_spkez_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_spkez_batch.");
        return -1;
    }
    if (!*ref || !*abcorr) {
        signal_batch_error(ctx, "spice_spkez_batch", "SPICE(EMPTYSTRING)",
                           "Empty string passed to spice_spkez_batch.");
        return -1;
    }
    integer t = (integer)targ;
    integer o = (integer)obs;
    ftnlen ref_len = (ftnlen)strlen(ref);
    ftnlen abc_len = (ftnlen)strlen(abcorr);
    doublereal lt_tmp = 0.0;
    for (int i = 0; i < n; i++) {
        if (check_finite_epoch(ctx, "spice_spkez_batch", ets[i]) != 0) return -1;
        doublereal et = ets[i];
        doublereal *lt_ptr = lt ? &lt[i] : &lt_tmp;
        sctx_spkez_(ctx, &t, &et, (char *)ref, (char *)abcorr, &o,
                    starg[i], lt_ptr, ref_len, abc_len);
        if (sctx_failed_(ctx)) return -1;
    }
    return 0;
}

int spice_pxform_batch(SpiceContext *ctx, const char *from, const char *to,
                       int n, const double *ets, double rotate[][3][3]) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!from || !to || !ets || !rotate) {
        signal_batch_error(ctx, "spice_pxform_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_pxform_batch.");
        return -1;
    }
    if (!*from || !*to) {
        signal_batch_error(ctx, "spice_pxform_batch", "SPICE(EMPTYSTRING)",
                           "Empty frame name passed to spice_pxform_batch.");
        return -1;
    }
    ftnlen from_len = (ftnlen)strlen(from);
    ftnlen to_len = (ftnlen)strlen(to);
    integer fcode = 0, tcode = 0;
    sctx_namfrm_(ctx, (char *)from, &fcode, from_len);
    if (sctx_failed_(ctx)) return -1;
    if (fcode != 0) {
        sctx_namfrm_(ctx, (char *)to, &tcode, to_len);
        if (sctx_failed_(ctx)) return -1;
    }
    if (fcode == 0 || tcode == 0) {
        doublereal et = 0.0, m[9];
        sctx_pxform_(ctx, (char *)from, (char *)to, &et, m, from_len, to_len);
        return -1;
    }

    int trace = !ctx->trace_off;
    if (trace) sctx_chkin_(ctx, "PXFORM", 6);
    doublereal fmat[9];
    for (int i = 0; i < n; i++) {
        if (check_finite_epoch(ctx, "spice_pxform_batch", ets[i]) != 0) {
            if (trace) sctx_chkout_(ctx, "PXFORM", 6);
            return -1;
        }
        doublereal et = ets[i];
        sctx_refchg_(ctx, &fcode, &tcode, &et, fmat);
        if (sctx_failed_(ctx)) {
            if (trace) sctx_chkout_(ctx, "PXFORM", 6);
            return -1;
        }
        transpose_f2c_3x3(fmat, rotate[i]);
    }
    if (trace) sctx_chkout_(ctx, "PXFORM", 6);
    return 0;
}

int spice_et2utc_batch(SpiceContext *ctx, int n, const double *ets,
                       const char *format, int prec, int lenout, char *utcstr) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!ets || !format || !utcstr) {
        signal_batch_error(ctx, "spice_et2utc_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_et2utc_batch.");
        return -1;
    }
    if (!*format) {
        signal_batch_error(ctx, "spice_et2utc_batch", "SPICE(EMPTYSTRING)",
                           "Empty format string passed to spice_et2utc_batch.");
        return -1;
    }
    if (lenout <= 1) {
        signal_batch_error(ctx, "spice_et2utc_batch", "SPICE(STRINGTOOSHORT)",
                           "Output string length too small for UTC string.");
        return -1;
    }

    ftnlen fmt_len = (ftnlen)strlen(format);
    int myprec = prec < 0 ? 0 : (prec > 14 ? 14 : prec);
    int fast_isoc = spice_time_cache_is_format_isoc(format, fmt_len) &&
                    myprec <= 6 &&
                    lenout >= (myprec == 0 ? 20 : 21 + myprec);

    char fbuf[80];
    integer p = (integer)myprec;
    for (int i = 0; i < n; i++) {
        if (check_et2utc_epoch(ctx, "spice_et2utc_batch", ets[i]) != 0) return -1;
        char *dst = utcstr + (size_t)i * (size_t)lenout;
        if (fast_isoc) {
            if (spice_time_cache_et2utc_isoc(ctx, ets[i], myprec, dst, NULL)) {
                continue;
            }
            if (sctx_failed_(ctx)) return -1;
        }
        memset(fbuf, ' ', sizeof(fbuf));
        doublereal et = ets[i];
        sctx_et2utc_(ctx, &et, (char *)format, &p, fbuf, fmt_len, (ftnlen)sizeof(fbuf));
        if (sctx_failed_(ctx)) return -1;
        if (copy_ftn_exact(ctx, "spice_et2utc_batch", fbuf, sizeof(fbuf), dst, lenout) != 0) {
            return -1;
        }
    }
    return 0;
}

int spice_sce2s_batch(SpiceContext *ctx, int sc, int n, const double *ets,
                      int lenout, char *sclkch) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!ets || !sclkch) {
        signal_batch_error(ctx, "spice_sce2s_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_sce2s_batch.");
        return -1;
    }
    if (lenout <= 1) {
        signal_batch_error(ctx, "spice_sce2s_batch", "SPICE(STRINGTOOSHORT)",
                           "Output string length too small for SCLK string.");
        return -1;
    }
    if (sc == INT32_MIN) {
        signal_batch_error(ctx, "spice_sce2s_batch", "SPICE(VALUEOUTOFRANGE)",
                           "Spacecraft clock ID INT32_MIN is out of range.");
        return -1;
    }
    char fbuf[128];
    integer fsc = (integer)sc;
    for (int i = 0; i < n; i++) {
        if (check_finite_epoch(ctx, "spice_sce2s_batch", ets[i]) != 0) return -1;
        char *dst = sclkch + (size_t)i * (size_t)lenout;
        memset(fbuf, ' ', sizeof(fbuf));
        doublereal et = ets[i];
        sctx_sce2s_(ctx, &fsc, &et, fbuf, (ftnlen)sizeof(fbuf));
        if (sctx_failed_(ctx)) return -1;
        if (copy_ftn_exact(ctx, "spice_sce2s_batch", fbuf, sizeof(fbuf), dst, lenout) != 0) {
            return -1;
        }
    }
    return 0;
}

int spice_recgeo_batch(SpiceContext *ctx, int n, const double rectan[][3],
                       double re, double f, double out[][3]) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!rectan || !out) {
        signal_batch_error(ctx, "spice_recgeo_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_recgeo_batch.");
        return -1;
    }
    doublereal fre = re, ff = f;
    for (int i = 0; i < n; i++) {
        doublereal lon = 0.0, lat = 0.0, alt = 0.0;
        sctx_recgeo_(ctx, (doublereal *)rectan[i], &fre, &ff, &lon, &lat, &alt);
        if (sctx_failed_(ctx)) return -1;
        out[i][0] = lon;
        out[i][1] = lat;
        out[i][2] = alt;
    }
    return 0;
}

int spice_m2eul_batch(SpiceContext *ctx, int n, const double r[][3][3],
                      int axis3, int axis2, int axis1, double out[][3]) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!r || !out) {
        signal_batch_error(ctx, "spice_m2eul_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_m2eul_batch.");
        return -1;
    }
    integer ax3 = (integer)axis3, ax2 = (integer)axis2, ax1 = (integer)axis1;
    doublereal fmat[9];
    for (int i = 0; i < n; i++) {
        transpose_c2f_3x3(r[i], fmat);
        doublereal a3 = 0.0, a2 = 0.0, a1 = 0.0;
        sctx_m2eul_(ctx, fmat, &ax3, &ax2, &ax1, &a3, &a2, &a1);
        if (sctx_failed_(ctx)) return -1;
        out[i][0] = a3;
        out[i][1] = a2;
        out[i][2] = a1;
    }
    return 0;
}

int spice_m2q_batch(SpiceContext *ctx, int n, const double r[][3][3], double out[][4]) {
    if (!ctx) return -1;
    if (sctx_failed_(ctx)) return -1;
    if (n <= 0) return 0;
    if (!r || !out) {
        signal_batch_error(ctx, "spice_m2q_batch", "SPICE(NULLPOINTER)",
                           "Null pointer passed to spice_m2q_batch.");
        return -1;
    }
    doublereal fmat[9];
    for (int i = 0; i < n; i++) {
        transpose_c2f_3x3(r[i], fmat);
        sctx_m2q_(ctx, fmat, out[i]);
        if (sctx_failed_(ctx)) return -1;
    }
    return 0;
}
