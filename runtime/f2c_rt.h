#ifndef SPICE_CTX_F2C_RT_H
#define SPICE_CTX_F2C_RT_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct SpiceContext SpiceContext;
typedef struct SpiceMmapEntry SpiceMmapEntry;

/* 64-bit SPICE-compatible f2c primitive types (32-bit Fortran INTEGER/LOGICAL).
 * On Windows (LLP64), SpiceZdf.h defines SpiceInt as `long` (32-bit); match it
 * so `integer *` and `SpiceInt *` are identical pointer types on MSVC & MinGW. */
#if defined(_WIN32)
typedef long          integer;
typedef unsigned long uinteger;
typedef long          logical;
typedef long          flag;
typedef long          ftnlen;
typedef long          ftnint;
#else
typedef int32_t       integer;
typedef uint32_t      uinteger;
typedef int32_t       logical;
typedef int32_t       flag;
typedef int32_t       ftnlen;
typedef int32_t       ftnint;
#endif

typedef char *address;
typedef int16_t shortint;
typedef float real;
typedef double doublereal;
typedef struct { real r, i; } complex;
typedef struct { doublereal r, i; } doublecomplex;
typedef int16_t shortlogical;
typedef char logical1;
typedef char integer1;

#define TRUE_  (1)
#define FALSE_ (0)

#ifndef VOID
#define VOID void
#endif

#ifndef abs
#define abs(x) ((x) >= 0 ? (x) : -(x))
#endif
#ifndef dabs
#define dabs(x) (doublereal)fabs(x)
#endif
#ifndef min
#define min(a, b) ((a) <= (b) ? (a) : (b))
#endif
#ifndef max
#define max(a, b) ((a) >= (b) ? (a) : (b))
#endif
#ifndef dmin
#define dmin(a, b) (doublereal)min(a, b)
#endif
#ifndef dmax
#define dmax(a, b) (doublereal)max(a, b)
#endif

/* Unprototyped Fortran EXTERNAL function-pointer typedefs (gnu11/gnu17). */
typedef int (*U_fp)();
typedef int (*S_fp)();
typedef logical (*L_fp)();
typedef doublereal (*D_fp)();
typedef integer (*I_fp)();
typedef real (*R_fp)();
typedef VOID (*C_fp)();
typedef VOID (*Z_fp)();
typedef VOID (*H_fp)();
typedef int (*E_fp)();

/* f2c I/O parameter structs */
typedef struct {
    flag cierr;
    ftnint ciunit;
    flag ciend;
    char *cifmt;
    ftnint cirec;
} cilist;

typedef struct {
    flag icierr;
    char *iciunit;
    flag iciend;
    char *icifmt;
    ftnint icirlen;
    ftnint icirnum;
} icilist;

typedef struct {
    flag oerr;
    ftnint ounit;
    char *ofnm;
    ftnlen ofnmlen;
    char *osta;
    char *oacc;
    char *ofm;
    ftnint orl;
    char *oblnk;
} olist;

typedef struct {
    flag cerr;
    ftnint cunit;
    char *csta;
} cllist;

typedef struct {
    flag inerr;
    ftnint inunit;
    char *infile;
    ftnlen infilen;
    ftnint *inex;
    ftnint *inopen;
    ftnint *innum;
    ftnint *innamed;
    char *inname;
    ftnlen innamlen;
    char *inacc;
    ftnlen inacclen;
    char *inseq;
    ftnlen inseqlen;
    char *indir;
    ftnlen indirlen;
    char *infmt;
    ftnlen infmtlen;
    char *inform;
    ftnint informlen;
    char *inunf;
    ftnlen inunflen;
    ftnint *inrecl;
    ftnint *innrec;
    char *inblank;
    ftnlen inblanklen;
} inlist;

typedef struct {
    flag aerr;
    ftnint aunit;
} alist;

/* Per-context logical DAF/DAS handle record (tracks pinned read-only mmaps
 * across UTSIZE=23 unit eviction and flags writable/new/scratch handles for
 * spice_ctx_clone). Created in zzddhopn_ and removed in zzddhcls_. */
typedef struct F2cHandlePin {
    int handle;
    char *path;
    SpiceMmapEntry *entry;
    int is_writable;
    int is_native_ro_daf;
    int has_orig_fid;
    uint64_t orig_dev;
    uint64_t orig_ino;
    struct F2cHandlePin *next;
} F2cHandlePin;

#define F2C_MAX_UNITS 256
#define F2C_DAF_CACHE_SLOTS 16u
#define F2C_DAF_CACHE_MASK  (F2C_DAF_CACHE_SLOTS - 1u)

typedef struct {
    int in_use;
    int is_direct;
    int is_formatted;
    int is_scratch;
    int is_writable;
    int has_fid;
    uint64_t orig_dev;
    uint64_t orig_ino;
    int32_t recl;
    char *filename;
    /* Backing store: either mmap_entry (read-only direct I/O) or fp is active. */
    SpiceMmapEntry *mmap_entry;
    FILE *fp;
} F2cUnit;

typedef struct {
    /* Hottest lookup fields at the front for L1 locality (SPKR02/03 & DAFGDA fast paths). */
    F2cHandlePin *daf_cache[F2C_DAF_CACHE_SLOTS];
    F2cHandlePin *handle_pins;
    F2cUnit units[F2C_MAX_UNITS];
    /* Active I/O statement cursor (replaces libf2c globals f__curunit, f__elist, etc.). */
    int cur_unit_idx;
    int32_t cur_rec;
    size_t cur_rec_off;
    int cur_writing;
    int cur_status;
    int cur_item;
    const char *cur_fmt;
    char line_buf[4096];
    size_t line_len;
    size_t line_pos;
} F2cRuntime;

/* Shared Fortran-string trimming helpers. */
static inline size_t sctx_ftn_trimmed_len(const char *s, ftnlen len) {
    if (!s || len <= 0) return 0;
    size_t n = (size_t)len;
    while (n > 0 && s[n - 1] == ' ') n--;
    return n;
}

static inline size_t sctx_rtrim_ftn_to_c(const char *src, ftnlen len, char *dst, size_t cap) {
    if (!dst || cap == 0) return 0;
    if (!src || len <= 0) { dst[0] = '\0'; return 0; }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\0')) len--;
    size_t n = (size_t)len;
    if (n >= cap) n = cap - 1;
    if (n > 0) memcpy(dst, src, n);
    dst[n] = '\0';
    return n;
}

static inline size_t sctx_trim_ftn_to_c(const char *src, ftnlen len, char *dst, size_t cap) {
    if (!dst || cap == 0) return 0;
    if (!src || len <= 0) { dst[0] = '\0'; return 0; }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\0')) len--;
    while (len > 0 && *src == ' ') { src++; len--; }
    size_t n = (size_t)len;
    if (n >= cap) n = cap - 1;
    if (n > 0) memcpy(dst, src, n);
    dst[n] = '\0';
    return n;
}

void f2c_rt_init(F2cRuntime *rt);
int  f2c_rt_clone(F2cRuntime *dst, const F2cRuntime *src);
void f2c_rt_destroy(F2cRuntime *rt);
int  f2c_rt_pin_handle(F2cRuntime *rt, int handle, const char *path, int is_writable);
void f2c_rt_unpin_handle(F2cRuntime *rt, int handle);
const SpiceMmapEntry *f2c_rt_lookup_ro_daf(F2cRuntime *rt, int handle);

/* Namespace all internal libf2c runtime symbols so co-linking libspicectx with
 * external libf2c / CLAPACK / other Fortran code never causes symbol collisions. */
#define s_copy          sctx_f2c_s_copy
#define s_cmp           sctx_f2c_s_cmp
#define s_cat           sctx_f2c_s_cat
#define i_len           sctx_f2c_i_len
#define i_indx          sctx_f2c_i_indx
#define i_dnnt          sctx_f2c_i_dnnt
#define d_nint          sctx_f2c_d_nint
#define d_sign          sctx_f2c_d_sign
#define d_mod           sctx_f2c_d_mod
#define d_int           sctx_f2c_d_int
#define d_lg10          sctx_f2c_d_lg10
#define pow_dd          sctx_f2c_pow_dd
#define pow_di          sctx_f2c_pow_di
#define l_lt            sctx_f2c_l_lt
#define l_le            sctx_f2c_l_le
#define l_gt            sctx_f2c_l_gt
#define l_ge            sctx_f2c_l_ge
#define f_open          sctx_f2c_f_open
#define f_clos          sctx_f2c_f_clos
#define f_inqu          sctx_f2c_f_inqu
#define f_rew           sctx_f2c_f_rew
#define s_rdue          sctx_f2c_s_rdue
#define e_rdue          sctx_f2c_e_rdue
#define s_wdue          sctx_f2c_s_wdue
#define e_wdue          sctx_f2c_e_wdue
#define do_uio          sctx_f2c_do_uio
#define s_rsfe          sctx_f2c_s_rsfe
#define e_rsfe          sctx_f2c_e_rsfe
#define s_wsfe          sctx_f2c_s_wsfe
#define e_wsfe          sctx_f2c_e_wsfe
#define do_fio          sctx_f2c_do_fio
#define s_rsle          sctx_f2c_s_rsle
#define e_rsle          sctx_f2c_e_rsle
#define s_wsle          sctx_f2c_s_wsle
#define e_wsle          sctx_f2c_e_wsle
#define do_lio          sctx_f2c_do_lio
#define date_and_time__ sctx_f2c_date_and_time__
#define exit_           sctx_f2c_exit_

/* Pure stateless f2c builtins */
int        sctx_f2c_s_copy_rt(char *a, char *b, ftnlen la, ftnlen lb);
integer    sctx_f2c_s_cmp_rt(const char *a0, const char *b0, ftnlen la, ftnlen lb);
int        s_cat(char *lp, char **rpp, integer *rnp, integer *np, ftnlen ll);
integer    i_len(char *s, ftnlen n);
integer    i_indx(char *a, char *b, ftnlen la, ftnlen lb);
integer    i_dnnt(doublereal *x);
double     d_nint(doublereal *x);
double     d_sign(doublereal *a, doublereal *b);
double     d_mod(doublereal *x, doublereal *y);
double     d_int(doublereal *x);
double     d_lg10(doublereal *x);
double     pow_dd(doublereal *ap, doublereal *bp);
double     pow_di(doublereal *ap, integer *bp);
logical    l_lt(char *a, char *b, ftnlen la, ftnlen lb);
logical    l_le(char *a, char *b, ftnlen la, ftnlen lb);
logical    l_gt(char *a, char *b, ftnlen la, ftnlen lb);
logical    l_ge(char *a, char *b, ftnlen la, ftnlen lb);

/* Most translated call sites pass literal lengths: lower those copies in place. */
static inline int s_copy(char *a, char *b, ftnlen la, ftnlen lb) {
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_constant_p(la) && __builtin_constant_p(lb) && la > 0 && lb > 0) {
        size_t n = (size_t)(la < lb ? la : lb);
        memmove(a, b, n);
        if ((size_t)la > n) memset(a + n, ' ', (size_t)la - n);
        return 0;
    }
#endif
    return sctx_f2c_s_copy_rt(a, b, la, lb);
}

/* Most comparisons are decided by the first character. */
static inline integer s_cmp(char *a0, char *b0, ftnlen la, ftnlen lb) {
    if (la > 0 && lb > 0 && *a0 != *b0) {
        return (integer)(unsigned char)*a0 - (integer)(unsigned char)*b0;
    }
    return sctx_f2c_s_cmp_rt(a0, b0, la, lb);
}

/* Per-context stateful f2c I/O builtins */
integer f_open(SpiceContext *ctx, olist *a);
integer f_clos(SpiceContext *ctx, cllist *a);
integer f_inqu(SpiceContext *ctx, inlist *a);
integer f_rew(SpiceContext *ctx, alist *a);

integer s_rdue(SpiceContext *ctx, cilist *a);
integer e_rdue(SpiceContext *ctx);
integer s_wdue(SpiceContext *ctx, cilist *a);
integer e_wdue(SpiceContext *ctx);
integer do_uio(SpiceContext *ctx, integer *number, char *ptr, ftnlen len);

integer s_rsfe(SpiceContext *ctx, cilist *a);
integer e_rsfe(SpiceContext *ctx);
integer s_wsfe(SpiceContext *ctx, cilist *a);
integer e_wsfe(SpiceContext *ctx);
integer do_fio(SpiceContext *ctx, integer *number, char *ptr, ftnlen len);

integer s_rsle(SpiceContext *ctx, cilist *a);
integer e_rsle(SpiceContext *ctx);
integer s_wsle(SpiceContext *ctx, cilist *a);
integer e_wsle(SpiceContext *ctx);
integer do_lio(SpiceContext *ctx, integer *type, integer *number, char *ptr, ftnlen len);

/* OS intrinsics referenced by SPICELIB */
int date_and_time__(SpiceContext *ctx, char *date, char *time, char *zone,
                    integer *values, ftnlen date_len, ftnlen time_len, ftnlen zone_len);
int exit_(SpiceContext *ctx, integer *status);

#endif /* SPICE_CTX_F2C_RT_H */
