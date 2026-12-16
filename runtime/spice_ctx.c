#include "spice_ctx_internal.h"
#include "mmap_cache.h"
#include "spice_spicelib_decls.h"
#include "spice_ctx.h"

#include <ctype.h>
#include <float.h>
#include <math.h>

static void ctx_destroy(SpiceContext *ctx);

static void signal_ctx_error(SpiceContext *ctx, const char *caller,
                             const char *short_msg, const char *long_msg) {
    sctx_chkin_(ctx, (char *)caller, (ftnlen)strlen(caller));
    sctx_setmsg_(ctx, (char *)long_msg, (ftnlen)strlen(long_msg));
    sctx_sigerr_(ctx, (char *)short_msg, (ftnlen)strlen(short_msg));
    sctx_chkout_(ctx, (char *)caller, (ftnlen)strlen(caller));
}

/* Copy a lazily allocated SPICELIB state struct while skipping all-zero 4 KB pages
 * so untouched tail pages (e.g. 22 MB POOL arrays) remain demand-zero in the OS. */
static void *clone_slot_sparse(const void *src, size_t size) {
    unsigned char *dst = (unsigned char *)calloc(1, size);
    if (!dst) return NULL;

    const unsigned char *s = (const unsigned char *)src;
    const size_t page = 4096;
    for (size_t off = 0; off < size; off += page) {
        size_t chunk = (size - off < page) ? (size - off) : page;
        size_t i = 0;
        int nonzero = 0;
        for (; i + sizeof(uint64_t) <= chunk; i += sizeof(uint64_t)) {
            uint64_t w;
            memcpy(&w, s + off + i, sizeof(w));
            if (w != 0) { nonzero = 1; break; }
        }
        if (!nonzero) {
            for (; i < chunk; i++) {
                if (s[off + i] != 0) { nonzero = 1; break; }
            }
        }
        if (nonzero) {
            memcpy(dst + off, s + off, chunk);
        }
    }
    return dst;
}

/* ------------------------------------------------------------------------- */
/* Intercepted & replaced SPICELIB routines                                  */
/* ------------------------------------------------------------------------- */

int sctx_trcoff_(SpiceContext *ctx) {
    ctx->trace_off = 1;
    return sctx_trcoff_uncached_(ctx);
}

doublereal sctx_dpmax_(SpiceContext *ctx) {
    (void)ctx;
    return (doublereal)DBL_MAX;
}

doublereal sctx_dpmin_(SpiceContext *ctx) {
    (void)ctx;
    return -(doublereal)DBL_MAX;
}

int sctx_moved_(SpiceContext *ctx, doublereal *arrfrm, integer *ndim, doublereal *arrto) {
    (void)ctx;
    if (ndim && *ndim > 0) {
        memmove(arrto, arrfrm, (size_t)(*ndim) * sizeof(doublereal));
    }
    return 0;
}

int sctx_movei_(SpiceContext *ctx, integer *arrfrm, integer *ndim, integer *arrto) {
    (void)ctx;
    if (ndim && *ndim > 0) {
        memmove(arrto, arrfrm, (size_t)(*ndim) * sizeof(integer));
    }
    return 0;
}

int sctx_dafus_(SpiceContext *ctx, doublereal *sum, integer *nd, integer *ni,
                doublereal *dc, integer *ic) {
    (void)ctx;
    integer n = *nd;
    if (n < 0) n = 0;
    if (n > 125) n = 125;
    if (n > 0) {
        memmove(dc, sum, (size_t)n * sizeof(doublereal));
    }
    integer max_m = 250 - (n << 1);
    integer m = *ni;
    if (m < 0) m = 0;
    if (m > max_m) m = max_m;
    if (m > 0) {
        memmove(ic, (const char *)(sum + n), (size_t)m * sizeof(integer));
    }
    return 0;
}

/* Direct O(1) inline-state error status and response action routines
 * (replaces seterr.c, putact.c, return.c; zero pointer chases or heap slots). */
logical sctx_return_(SpiceContext *ctx) {
    return ctx->err_return;
}

logical sctx_failed_(SpiceContext *ctx) {
    return ctx->err_failed;
}

logical sctx_seterr_(SpiceContext *ctx, logical *status) {
    ctx->err_failed = *status;
    ctx->err_return = (ctx->err_failed && ctx->err_action == 3) ? TRUE_ : FALSE_;
    return TRUE_;
}

int sctx_putact_(SpiceContext *ctx, integer *action) {
    ctx->err_action = *action;
    ctx->err_return = (ctx->err_failed && ctx->err_action == 3) ? TRUE_ : FALSE_;
    return 0;
}

int sctx_getact_(SpiceContext *ctx, integer *action) {
    *action = ctx->err_action;
    return 0;
}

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
        const SpiceMmapEntry *mm = f2c_rt_lookup_ro_daf(&ctx->f2c, (int)(*handle));
        if (mm && mm->data) {
            /* Restrict fast path to complete 1024-byte DAF physical records so
             * truncated trailing records fall back to ZZDAFGDR/DAFGDA zero-fill. */
            size_t usable_size = mm->size & ~(size_t)1023u;
            size_t b0 = (size_t)(uint32_t)(b - 1);
            size_t count = (size_t)(uint32_t)e - (size_t)(uint32_t)b + 1u;
            if (b0 <= SIZE_MAX / sizeof(doublereal) &&
                count <= SIZE_MAX / sizeof(doublereal)) {
                size_t start_off = b0 * sizeof(doublereal);
                size_t nbytes = count * sizeof(doublereal);
                if (start_off <= usable_size && nbytes <= usable_size - start_off) {
                    memcpy(data, mm->data + start_off, nbytes);
                    return 0;
                }
            }
        }
    }
    return dafgda_slow(ctx, handle, baddr, eaddr, data);
}

/* Direct read-only DAF mmap fast path for SPK Type 2 / Type 3 Chebyshev records.
 * Reads the 4-double segment metadata and target record in one handle lookup,
 * producing bit-for-bit identical record[] bytes to SPKR02/SPKR03.
 * Returns:  1 on fast-path hit,
 *           0 on ordinary miss (fall back to uncached SPICELIB reader),
 *          -1 when segment metadata or record index is unrepresentable in int32. */
static inline int spkr_cheb_fast(SpiceContext *ctx, integer handle,
                                 const doublereal *descr, doublereal et,
                                 doublereal *record) {
    const SpiceMmapEntry *mm = f2c_rt_lookup_ro_daf(&ctx->f2c, (int)handle);
    if (!mm || !mm->data) return 0;
    size_t usable_size = mm->size & ~(size_t)1023u;
    integer begin, end;
    memcpy(&begin, (const char *)(descr + 2) + 4 * sizeof(integer), sizeof(integer));
    memcpy(&end,   (const char *)(descr + 2) + 5 * sizeof(integer), sizeof(integer));
    if (begin < 1 || end < 4 || end - 3 < begin) return 0;
    uint64_t tail_off64 = (uint64_t)(uint32_t)(end - 4) * sizeof(doublereal);
    if (tail_off64 > (uint64_t)usable_size ||
        4u * sizeof(doublereal) > (uint64_t)usable_size - tail_off64) {
        return 0;
    }

    doublereal tail[4];
    memcpy(tail, mm->data + (size_t)tail_off64, sizeof(tail));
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
    memcpy(record + 1, mm->data + (size_t)rec_off64, (size_t)rec_bytes64);
    return 1;
}

static SCTX_NOINLINE int spkr_invalid_epoch(SpiceContext *ctx, const char *caller) {
    signal_ctx_error(ctx, caller, "SPICE(INVALIDVALUE)",
                     "Epoch passed to SPK reader must be finite.");
    return 0;
}

static SCTX_NOINLINE int spkr_range_error(SpiceContext *ctx, const char *caller) {
    signal_ctx_error(ctx, caller, "SPICE(VALUEOUTOFRANGE)",
                     "SPK segment metadata or record index is out of valid range.");
    return 0;
}

static SCTX_NOINLINE int spkr02_slow(SpiceContext *ctx, integer *handle,
                                     doublereal *descr, doublereal *et, doublereal *record) {
    return sctx_spkr02_uncached_(ctx, handle, descr, et, record);
}

int sctx_spkr02_(SpiceContext *ctx, integer *handle, doublereal *descr,
                 doublereal *et, doublereal *record) {
    if (sctx_return_(ctx)) return 0;
    if (!isfinite(*et)) return spkr_invalid_epoch(ctx, "SPKR02");
    int st = spkr_cheb_fast(ctx, *handle, descr, *et, record);
    if (st > 0) return 0;
    if (st < 0) return spkr_range_error(ctx, "SPKR02");
    return spkr02_slow(ctx, handle, descr, et, record);
}

static SCTX_NOINLINE int spkr03_slow(SpiceContext *ctx, integer *handle,
                                     doublereal *descr, doublereal *et, doublereal *record) {
    return sctx_spkr03_uncached_(ctx, handle, descr, et, record);
}

int sctx_spkr03_(SpiceContext *ctx, integer *handle, doublereal *descr,
                 doublereal *et, doublereal *record) {
    if (sctx_return_(ctx)) return 0;
    if (!isfinite(*et)) return spkr_invalid_epoch(ctx, "SPKR03");
    int st = spkr_cheb_fast(ctx, *handle, descr, *et, record);
    if (st > 0) return 0;
    if (st < 0) return spkr_range_error(ctx, "SPKR03");
    return spkr03_slow(ctx, handle, descr, et, record);
}

int sctx_zzctrchk_(SpiceContext *ctx, integer *newctr, integer *oldctr, logical *update) {
    if (sctx_return_(ctx)) return 0;
    if (newctr[0] != oldctr[0] || newctr[1] != oldctr[1]) {
        oldctr[0] = newctr[0];
        oldctr[1] = newctr[1];
        *update = TRUE_;
    } else {
        *update = FALSE_;
    }
    return 0;
}

static SCTX_NOINLINE int zzpctrck_slow(SpiceContext *ctx, integer *usrctr, logical *update) {
    return sctx_zzpctrck_uncached_(ctx, usrctr, update);
}

int sctx_zzpctrck_(SpiceContext *ctx, integer *usrctr, logical *update) {
    if (sctx_return_(ctx)) return 0;
    if (ctx->s_pool_0_ && !ctx->s_pool_0_->first) {
        const integer *sub = ctx->s_pool_0_->subctr;
        if (sub[0] != usrctr[0] || sub[1] != usrctr[1]) {
            usrctr[0] = sub[0];
            usrctr[1] = sub[1];
            *update = TRUE_;
        } else {
            *update = FALSE_;
        }
        return 0;
    }
    return zzpctrck_slow(ctx, usrctr, update);
}

/* Overflow-safe replacement for SPICELIB ZZHASHI (handles INT32_MIN without signed-abs UB). */
integer sctx_zzhashi_(SpiceContext *ctx, integer *n, integer *m) {
    if (*m <= 0) {
        sctx_chkin_(ctx, "ZZHASHI", 7);
        sctx_setmsg_(ctx, "The input hash function divisor was not a positive number. It was #.", 68);
        sctx_errint_(ctx, "#", m, 1);
        sctx_sigerr_(ctx, "SPICE(INVALIDDIVISOR)", 21);
        sctx_chkout_(ctx, "ZZHASHI", 7);
        return 0;
    }
    uint32_t mag = (*n >= 0) ? (uint32_t)(*n) : (0u - (uint32_t)(*n));
    return (integer)(mag % (uint32_t)(*m) + 1u);
}

/* Allow LF, CRLF, and CR text kernels on all platforms when CHECK=.TRUE. */
int sctx_zzascii_(SpiceContext *ctx, char *file, char *line, logical *check,
                  char *termin, ftnlen file_len, ftnlen line_len, ftnlen termin_len) {
    if (sctx_return_(ctx)) return 0;
    if (check && *check) {
        if (termin && termin_len > 0) {
            memset(termin, ' ', (size_t)termin_len);
            if (termin_len >= 2) {
                termin[0] = 'L';
                termin[1] = 'F';
            }
        }
        return 0;
    }
    return sctx_zzascii_uncached_(ctx, file, line, check, termin, file_len, line_len, termin_len);
}

static void rtrim_ftn_to_c(const char *src, ftnlen len, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src || len <= 0) { dst[0] = '\0'; return; }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\0')) len--;
    size_t n = (size_t)len;
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void trim_ftn_to_c(const char *src, ftnlen len, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src || len <= 0) { dst[0] = '\0'; return; }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\0')) len--;
    while (len > 0 && *src == ' ') { src++; len--; }
    size_t n = (size_t)len;
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

int sctx_zzddhopn_(SpiceContext *ctx, char *fname, char *method, char *arch,
                   integer *handle, ftnlen fname_len, ftnlen method_len, ftnlen arch_len) {
    int rc = sctx_zzddhopn_uncached_(ctx, fname, method, arch, handle,
                                     fname_len, method_len, arch_len);
    if (!sctx_failed_(ctx) && handle && *handle != 0) {
        char cpath[4096], cmethod[32];
        rtrim_ftn_to_c(fname, fname_len, cpath, sizeof(cpath));
        trim_ftn_to_c(method, method_len, cmethod, sizeof(cmethod));
        for (char *p = cmethod; *p; p++) *p = (char)toupper((unsigned char)*p);
        int is_writable = (strcmp(cmethod, "READ") != 0);
        if (f2c_rt_pin_handle(&ctx->f2c, (int)*handle, cpath, is_writable) != 0) {
            logical kill_flag = FALSE_;
            integer h = *handle;
            (void)sctx_zzddhcls_uncached_(ctx, &h, arch, &kill_flag, arch_len);
            *handle = 0;
            signal_ctx_error(ctx, "ZZDDHOPN", "SPICE(MALLOCFAILED)",
                             "Failed to allocate handle pin for opened binary file.");
        }
    }
    return rc;
}

int sctx_zzddhcls_(SpiceContext *ctx, integer *handle, char *arch, logical *kill, ftnlen arch_len) {
    int h = handle ? (int)*handle : 0;
    int rc = sctx_zzddhcls_uncached_(ctx, handle, arch, kill, arch_len);
    if (!sctx_failed_(ctx) && h != 0) {
        f2c_rt_unpin_handle(&ctx->f2c, h);
    }
    return rc;
}

int sctx_outmsg_(SpiceContext *ctx, char *list, ftnlen list_len) {
    ctx->in_errdev_io++;
    int rc = sctx_outmsg_uncached_(ctx, list, list_len);
    ctx->in_errdev_io--;
    return rc;
}

int sctx_gfsstp_(SpiceContext *ctx, doublereal *step) {
    if (ctx->gf_search_depth > 0 && ctx->gf_cb_depth > ctx->gf_search_cb_base) {
        signal_ctx_error(ctx, "GFSSTP", "SPICE(RECURSIVECALL)",
                         "Nested GF searches on the same context are not supported.");
        return 0;
    }
    return sctx_gfsstp_uncached_(ctx, step);
}

int sctx_gfudb_(SpiceContext *ctx, U_fp udfuns, U_fp udfunb, doublereal *step,
                doublereal *cnfine, doublereal *result) {
    if (ctx->gf_search_depth > 0) {
        signal_ctx_error(ctx, "GFUDB", "SPICE(RECURSIVECALL)",
                         "Nested GF searches on the same context are not supported.");
        return 0;
    }
    ctx->gf_search_cb_base = ctx->gf_cb_depth;
    ctx->gf_search_depth++;
    int rc = sctx_gfudb_uncached_(ctx, udfuns, udfunb, step, cnfine, result);
    ctx->gf_search_depth--;
    return rc;
}

int sctx_gfuds_(SpiceContext *ctx, U_fp udfuns, U_fp udqdec, char *relate, doublereal *refval,
                doublereal *adjust, doublereal *step, doublereal *cnfine,
                integer *mw, integer *nw, doublereal *work, doublereal *result,
                ftnlen relate_len) {
    if (ctx->gf_search_depth > 0) {
        signal_ctx_error(ctx, "GFUDS", "SPICE(RECURSIVECALL)",
                         "Nested GF searches on the same context are not supported.");
        return 0;
    }
    ctx->gf_search_cb_base = ctx->gf_cb_depth;
    ctx->gf_search_depth++;
    int rc = sctx_gfuds_uncached_(ctx, udfuns, udqdec, relate, refval, adjust, step,
                                  cnfine, mw, nw, work, result, relate_len);
    ctx->gf_search_depth--;
    return rc;
}

int sctx_gfevnt_(SpiceContext *ctx, U_fp udstep, U_fp udrefn, char *gquant, integer *qnpars,
                 char *qpnams, char *qcpars, doublereal *qdpars, integer *qipars,
                 logical *qlpars, char *op, doublereal *refval, doublereal *tol,
                 doublereal *adjust, doublereal *cnfine, logical *rpt,
                 U_fp udrepi, U_fp udrepu, U_fp udrepf, integer *mw, integer *nw,
                 doublereal *work, logical *bail, L_fp udbail, doublereal *result,
                 ftnlen gquant_len, ftnlen qpnams_len, ftnlen qcpars_len, ftnlen op_len) {
    if (ctx->gf_search_depth > 0) {
        signal_ctx_error(ctx, "GFEVNT", "SPICE(RECURSIVECALL)",
                         "Nested GF searches on the same context are not supported.");
        return 0;
    }
    ctx->gf_search_cb_base = ctx->gf_cb_depth;
    ctx->gf_search_depth++;
    int rc = sctx_gfevnt_uncached_(ctx, udstep, udrefn, gquant, qnpars, qpnams, qcpars,
                                   qdpars, qipars, qlpars, op, refval, tol, adjust,
                                   cnfine, rpt, udrepi, udrepu, udrepf, mw, nw, work,
                                   bail, udbail, result,
                                   gquant_len, qpnams_len, qcpars_len, op_len);
    ctx->gf_search_depth--;
    return rc;
}

int sctx_gffove_(SpiceContext *ctx, char *inst, char *tshape, doublereal *raydir, char *target,
                 char *tframe, char *abcorr, char *obsrvr, doublereal *tol,
                 U_fp udstep, U_fp udrefn, logical *rpt, S_fp udrepi, U_fp udrepu,
                 S_fp udrepf, logical *bail, L_fp udbail, doublereal *cnfine,
                 doublereal *result, ftnlen inst_len, ftnlen tshape_len,
                 ftnlen target_len, ftnlen tframe_len, ftnlen abcorr_len, ftnlen obsrvr_len) {
    if (ctx->gf_search_depth > 0) {
        signal_ctx_error(ctx, "GFFOVE", "SPICE(RECURSIVECALL)",
                         "Nested GF searches on the same context are not supported.");
        return 0;
    }
    ctx->gf_search_cb_base = ctx->gf_cb_depth;
    ctx->gf_search_depth++;
    int rc = sctx_gffove_uncached_(ctx, inst, tshape, raydir, target, tframe, abcorr,
                                   obsrvr, tol, udstep, udrefn, rpt, udrepi, udrepu,
                                   udrepf, bail, udbail, cnfine, result,
                                   inst_len, tshape_len, target_len, tframe_len,
                                   abcorr_len, obsrvr_len);
    ctx->gf_search_depth--;
    return rc;
}

int sctx_gfocce_(SpiceContext *ctx, char *occtyp, char *front, char *fshape, char *fframe,
                 char *back, char *bshape, char *bframe, char *abcorr,
                 char *obsrvr, doublereal *tol, U_fp udstep, U_fp udrefn,
                 logical *rpt, S_fp udrepi, U_fp udrepu, S_fp udrepf,
                 logical *bail, L_fp udbail, doublereal *cnfine, doublereal *result,
                 ftnlen occtyp_len, ftnlen front_len, ftnlen fshape_len,
                 ftnlen fframe_len, ftnlen back_len, ftnlen bshape_len,
                 ftnlen bframe_len, ftnlen abcorr_len, ftnlen obsrvr_len) {
    if (ctx->gf_search_depth > 0) {
        signal_ctx_error(ctx, "GFOCCE", "SPICE(RECURSIVECALL)",
                         "Nested GF searches on the same context are not supported.");
        return 0;
    }
    ctx->gf_search_cb_base = ctx->gf_cb_depth;
    ctx->gf_search_depth++;
    int rc = sctx_gfocce_uncached_(ctx, occtyp, front, fshape, fframe, back, bshape,
                                   bframe, abcorr, obsrvr, tol, udstep, udrefn, rpt,
                                   udrepi, udrepu, udrepf, bail, udbail, cnfine, result,
                                   occtyp_len, front_len, fshape_len, fframe_len,
                                   back_len, bshape_len, bframe_len, abcorr_len, obsrvr_len);
    ctx->gf_search_depth--;
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Explicit SpiceContext lifecycle: new / clone / free                       */
/* ------------------------------------------------------------------------- */

static void free_cml(SpiceContext *ctx) {
    if (ctx->cml_argv) {
        for (int i = 0; i < ctx->cml_argc; i++) {
            free(ctx->cml_argv[i]);
        }
        free(ctx->cml_argv);
    }
    ctx->cml_argv = NULL;
    ctx->cml_argc = 0;
    ctx->cml_set = 0;
}

static int clone_cml(SpiceContext *dst, const SpiceContext *src) {
    if (!src->cml_set) return 0;
    dst->cml_set = 1;
    dst->cml_argc = src->cml_argc;
    if (src->cml_argc <= 0 || !src->cml_argv) {
        dst->cml_argv = NULL;
        return 0;
    }
    dst->cml_argv = (char **)calloc((size_t)src->cml_argc, sizeof(char *));
    if (!dst->cml_argv) return -1;
    for (int i = 0; i < src->cml_argc; i++) {
        size_t len = src->cml_argv[i] ? strlen(src->cml_argv[i]) : 0;
        dst->cml_argv[i] = (char *)malloc(len + 1);
        if (!dst->cml_argv[i]) {
            free_cml(dst);
            return -1;
        }
        if (len > 0) memcpy(dst->cml_argv[i], src->cml_argv[i], len);
        dst->cml_argv[i][len] = '\0';
    }
    return 0;
}

static SpiceContext *ctx_create(void) {
    SpiceContext *ctx = (SpiceContext *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->err_failed = FALSE_;
    ctx->err_action = 5; /* SPICELIB PUTACT default: DEFAULT */
    ctx->err_return = FALSE_;
    f2c_rt_init(&ctx->f2c);
    ctx->gf_sigint_ack = sctx_gf_sigint_gen();
    SPICE_CTX_PREWARM_ERROR_SLOTS(ctx, create_fail);
    return ctx;

create_fail:
    ctx_destroy(ctx);
    return NULL;
}

static SpiceContext *ctx_clone(const SpiceContext *base) {
    if (!base) return NULL;
    SpiceContext *dst = (SpiceContext *)calloc(1, sizeof(*dst));
    if (!dst) return NULL;

    if (f2c_rt_clone(&dst->f2c, &base->f2c) != 0) {
        free(dst);
        return NULL;
    }

    dst->err_failed = base->err_failed;
    dst->err_action = base->err_action;
    dst->err_return = base->err_return;
    dst->trace_off = base->trace_off;
    dst->zzerrorinit_done = base->zzerrorinit_done;
    dst->gf_sigint_ack = sctx_gf_sigint_gen();

    if (clone_cml(dst, base) != 0) goto clone_fail;

    if (base->dyn_cache) {
        dst->dyn_cache = spice_dynframe_cache_clone(base->dyn_cache);
        if (!dst->dyn_cache) goto clone_fail;
    }

    if (base->name_cache) {
        dst->name_cache = spice_name_cache_clone(base->name_cache);
        if (!dst->name_cache) goto clone_fail;
    }

    if (base->time_cache) {
        dst->time_cache = spice_time_cache_clone(base->time_cache);
        if (!dst->time_cache) goto clone_fail;
    }

    SPICE_CTX_CLONE_SLOTS(dst, base, clone_slot_sparse, clone_fail);
    return dst;

clone_fail:
    ctx_destroy(dst);
    return NULL;
}

static void ctx_destroy(SpiceContext *ctx) {
    if (!ctx) return;
    free_cml(ctx);
    f2c_rt_destroy(&ctx->f2c);
    spice_dynframe_cache_destroy(ctx->dyn_cache);
    ctx->dyn_cache = NULL;
    spice_name_cache_destroy(ctx->name_cache);
    ctx->name_cache = NULL;
    spice_time_cache_destroy(ctx->time_cache);
    ctx->time_cache = NULL;
    SPICE_CTX_FREE_SLOTS(ctx);
    free(ctx);
}

SpiceContext *spice_ctx_new(void) {
    SpiceContext *ctx = ctx_create();
    if (!ctx) return NULL;
    char set_op[] = "SET";
    char ret_act[] = "RETURN";
    char null_dev[] = "NULL";
    sctx_erract_(ctx, set_op, ret_act, 3, 6);
    sctx_errdev_(ctx, set_op, null_dev, 3, 4);
    ctx->zzerrorinit_done = 1;
    if (sctx_failed_(ctx)) {
        ctx_destroy(ctx);
        return NULL;
    }
    return ctx;
}

SpiceContext *spice_ctx_clone(const SpiceContext *src) {
    if (!src) return NULL;
    if (src->gf_search_depth > 0 || src->gf_cb_depth > 0) return NULL;
    if (src->err_failed) return NULL;
    return ctx_clone(src);
}

void spice_ctx_free(SpiceContext *ctx) {
    ctx_destroy(ctx);
}
