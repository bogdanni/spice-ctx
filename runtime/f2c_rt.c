#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "spice_ctx_internal.h"
#include "file_path.h"
#include "mmap_cache.h"

#include <ctype.h>
#include <errno.h>
#include <time.h>

#ifdef _WIN32
#define lock_stream(fp)   _lock_file(fp)
#define unlock_stream(fp) _unlock_file(fp)
#define read_char(fp)     _fgetc_nolock(fp)
static inline int     fseek64(FILE *fp, int64_t off, int whence) { return _fseeki64(fp, off, whence); }
static inline int64_t ftell64(FILE *fp)                          { return _ftelli64(fp); }
static inline char   *dup_cstr(const char *s)                    { return _strdup(s); }
static FILE *wide_fopen(const char *path, const wchar_t *mode) {
    wchar_t wide[SCTX_PATH_CAP];
    return sctx_wide_path(path, wide) ? _wfopen(wide, mode) : NULL;
}
#define path_fopen(path, mode) wide_fopen(path, L##mode)
#else
#define path_fopen fopen
#define lock_stream(fp)   flockfile(fp)
#define unlock_stream(fp) funlockfile(fp)
#define read_char(fp)     getc_unlocked(fp)
static inline int     fseek64(FILE *fp, int64_t off, int whence) { return fseeko(fp, (off_t)off, whence); }
static inline int64_t ftell64(FILE *fp)                          { return (int64_t)ftello(fp); }
static inline char   *dup_cstr(const char *s)                    { return strdup(s); }
#endif

/* -------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------- */

static void put_ftn_str(char *dst, ftnlen len, const char *src) {
    if (!dst || len <= 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n > (size_t)len) n = (size_t)len;
    if (n > 0) memcpy(dst, src, n);
    if (n < (size_t)len) memset(dst + n, ' ', (size_t)len - n);
}

static int ci_starts_with(const char *s, char c) {
    if (!s || !*s) return 0;
    return tolower((unsigned char)s[0]) == tolower((unsigned char)c);
}

static int get_fp_file_id(FILE *fp, uint64_t *dev_out, uint64_t *ino_out) {
    if (!fp) return 0;
#ifdef _WIN32
    HANDLE fh = (HANDLE)_get_osfhandle(_fileno(fp));
    BY_HANDLE_FILE_INFORMATION info;
    if (fh == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(fh, &info)) return 0;
    uint64_t ino = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    /* Some Windows filesystems report zero file index; fail closed rather than collapsing to volume ID. */
    if (ino == 0) return 0;
    *dev_out = (uint64_t)info.dwVolumeSerialNumber;
    *ino_out = ino;
    return 1;
#else
    struct stat st;
    if (fstat(fileno(fp), &st) != 0) return 0;
    *dev_out = (uint64_t)st.st_dev;
    *ino_out = (uint64_t)st.st_ino;
    return 1;
#endif
}

static F2cHandlePin *find_writable_handle_pin(F2cRuntime *rt, const char *path) {
    for (F2cHandlePin *p = rt->handle_pins; p != NULL; p = p->next) {
        if (p->is_writable && p->path && strcmp(p->path, path) == 0) {
            return p;
        }
    }
    return NULL;
}

static SpiceMmapEntry *find_pinned_mmap(F2cRuntime *rt, const char *path) {
    for (F2cHandlePin *p = rt->handle_pins; p != NULL; p = p->next) {
        if (!p->is_writable && p->entry && p->path && strcmp(p->path, path) == 0) {
            return p->entry;
        }
    }
    return NULL;
}

static inline void daf_cache_invalidate(F2cRuntime *rt, const F2cHandlePin *p) {
    uint32_t slot = ((uint32_t)p->handle) & F2C_DAF_CACHE_MASK;
    if (rt->daf_cache[slot] == p) rt->daf_cache[slot] = NULL;
}

static int is_native_ieee_daf(const SpiceMmapEntry *entry) {
    if (!entry || !entry->data || entry->size < 1024) return 0;
    if (memcmp(entry->data, "DAF/", 4) != 0) return 0;
    const uint16_t one = 1;
    const char *tag = (*(const uint8_t *)&one == 1) ? "LTL-IEEE" : "BIG-IEEE";
    return memcmp(entry->data + 88, tag, 8) == 0;
}

int f2c_rt_pin_handle(F2cRuntime *rt, int handle, const char *path, int is_writable) {
    if (!rt || handle == 0) return 0;
    SpiceMmapEntry *found_mmap = NULL;
    int has_fid = 0;
    uint64_t fid_dev = 0, fid_ino = 0;
    if (path && *path) {
        for (int i = 0; i < F2C_MAX_UNITS; i++) {
            F2cUnit *u = &rt->units[i];
            if (u->in_use && u->filename && strcmp(u->filename, path) == 0) {
                if (u->mmap_entry) {
                    found_mmap = u->mmap_entry;
#ifdef _WIN32
                    if (u->mmap_entry->fid.ino != 0) {
                        fid_dev = u->mmap_entry->fid.dev;
                        fid_ino = u->mmap_entry->fid.ino;
                        has_fid = 1;
                    }
#else
                    fid_dev = u->mmap_entry->fid.dev;
                    fid_ino = u->mmap_entry->fid.ino;
                    has_fid = 1;
#endif
                    break;
                } else if (u->fp) {
                    has_fid = get_fp_file_id(u->fp, &fid_dev, &fid_ino);
                    break;
                }
            }
        }
    }
    for (F2cHandlePin *p = rt->handle_pins; p != NULL; p = p->next) {
        if (p->handle == handle) {
            if (is_writable) {
                p->is_writable = 1;
                if (!p->has_orig_fid && has_fid) {
                    p->has_orig_fid = 1;
                    p->orig_dev = fid_dev;
                    p->orig_ino = fid_ino;
                }
                if (p->entry) {
                    spice_mmap_release(p->entry);
                    p->entry = NULL;
                }
                p->is_native_ro_daf = 0;
                daf_cache_invalidate(rt, p);
            } else if (!p->entry && found_mmap) {
                p->entry = spice_mmap_retain(found_mmap);
                p->is_native_ro_daf = is_native_ieee_daf(p->entry);
            }
            return 0;
        }
    }
    F2cHandlePin *node = (F2cHandlePin *)calloc(1, sizeof(*node));
    if (!node) return -1;
    if (path && *path) {
        node->path = dup_cstr(path);
        if (!node->path) {
            free(node);
            return -1;
        }
    }
    node->handle = handle;
    node->is_writable = is_writable ? 1 : 0;
    node->entry = (!is_writable && found_mmap) ? spice_mmap_retain(found_mmap) : NULL;
    node->is_native_ro_daf = (!is_writable && node->entry) ? is_native_ieee_daf(node->entry) : 0;
    if (is_writable && has_fid) {
        node->has_orig_fid = 1;
        node->orig_dev = fid_dev;
        node->orig_ino = fid_ino;
    }
    node->next = rt->handle_pins;
    rt->handle_pins = node;
    return 0;
}

void f2c_rt_unpin_handle(F2cRuntime *rt, int handle) {
    if (!rt || handle == 0) return;
    F2cHandlePin **pp = &rt->handle_pins;
    while (*pp) {
        if ((*pp)->handle == handle) {
            F2cHandlePin *dead = *pp;
            *pp = dead->next;
            daf_cache_invalidate(rt, dead);
            if (dead->entry) spice_mmap_release(dead->entry);
            free(dead->path);
            free(dead);
            return;
        }
        pp = &(*pp)->next;
    }
}

const SpiceMmapEntry *f2c_rt_lookup_ro_daf(F2cRuntime *rt, int handle) {
    if (!rt || handle == 0) return NULL;
    uint32_t slot = ((uint32_t)handle) & F2C_DAF_CACHE_MASK;
    F2cHandlePin *cached = rt->daf_cache[slot];
    if (cached && cached->handle == handle) {
        return cached->is_native_ro_daf ? cached->entry : NULL;
    }
    for (F2cHandlePin *p = rt->handle_pins; p != NULL; p = p->next) {
        if (p->handle == handle) {
            if (p->is_native_ro_daf && p->entry) {
                rt->daf_cache[slot] = p;
                return p->entry;
            }
            return NULL;
        }
    }
    return NULL;
}

static void f2c_rt_clear_handle_pins(F2cRuntime *rt) {
    memset(rt->daf_cache, 0, sizeof(rt->daf_cache));
    F2cHandlePin *p = rt->handle_pins;
    while (p) {
        F2cHandlePin *next = p->next;
        if (p->entry) spice_mmap_release(p->entry);
        free(p->path);
        free(p);
        p = next;
    }
    rt->handle_pins = NULL;
}

static int close_unit(F2cUnit *u) {
    int rc = 0;
    if (!u->in_use) return 0;
    if (u->mmap_entry) {
        spice_mmap_release(u->mmap_entry);
        u->mmap_entry = NULL;
    }
    if (u->fp && u->fp != stdin && u->fp != stdout && u->fp != stderr) {
        if (u->is_writable && fflush(u->fp) != 0) {
            rc = errno ? errno : 112;
        }
        if (fclose(u->fp) != 0 && rc == 0) {
            rc = errno ? errno : 112;
        }
    }
    u->fp = NULL;
    u->is_writable = 0;
    u->is_scratch = 0;
    u->has_fid = 0;
    u->orig_dev = 0;
    u->orig_ino = 0;
    free(u->filename);
    u->filename = NULL;
    u->in_use = 0;
    return rc;
}

void f2c_rt_init(F2cRuntime *rt) {
    memset(rt, 0, sizeof(*rt));
    rt->cur_unit_idx = -1;
    /* Standard Fortran units: 5=stdin, 6=stdout, 0=stderr */
    rt->units[0].in_use = 1;
    rt->units[0].is_formatted = 1;
    rt->units[0].fp = stderr;

    rt->units[5].in_use = 1;
    rt->units[5].is_formatted = 1;
    rt->units[5].fp = stdin;

    rt->units[6].in_use = 1;
    rt->units[6].is_formatted = 1;
    rt->units[6].fp = stdout;
}

int f2c_rt_clone(F2cRuntime *dst, const F2cRuntime *src) {
    f2c_rt_init(dst);

    /* Reject cloning contexts with open writable/scratch units OR any logically
     * writable/new/scratch DAF/DAS handle (even before its first physical write
     * or while evicted from the 23-slot Fortran unit table). */
    for (const F2cHandlePin *sp = src->handle_pins; sp != NULL; sp = sp->next) {
        if (sp->is_writable) {
            goto fail;
        }
    }
    for (int i = 0; i < F2C_MAX_UNITS; i++) {
        if (i == 0 || i == 5 || i == 6) continue;
        const F2cUnit *su = &src->units[i];
        if (!su->in_use) continue;
        if (su->is_writable || su->is_scratch) {
            goto fail;
        }
    }

    /* Clone logical read-only handle pins so unit eviction after cloning keeps original mappings. */
    F2cHandlePin **ptail = &dst->handle_pins;
    for (const F2cHandlePin *sp = src->handle_pins; sp != NULL; sp = sp->next) {
        F2cHandlePin *dp = (F2cHandlePin *)calloc(1, sizeof(*dp));
        if (!dp) goto fail;
        dp->handle = sp->handle;
        if (sp->path) {
            dp->path = dup_cstr(sp->path);
            if (!dp->path) { free(dp); goto fail; }
        }
        dp->entry = sp->entry ? spice_mmap_retain(sp->entry) : NULL;
        dp->is_writable = 0;
        dp->is_native_ro_daf = sp->is_native_ro_daf;
        *ptail = dp;
        ptail = &dp->next;
    }

    /* Clone open read-only Fortran units. */
    for (int i = 0; i < F2C_MAX_UNITS; i++) {
        if (i == 0 || i == 5 || i == 6) continue;
        const F2cUnit *su = &src->units[i];
        if (!su->in_use) continue;

        F2cUnit *du = &dst->units[i];
        du->in_use = 1;
        du->is_direct = su->is_direct;
        du->is_formatted = su->is_formatted;
        du->is_scratch = 0;
        du->is_writable = 0;
        du->has_fid = su->has_fid;
        du->orig_dev = su->orig_dev;
        du->orig_ino = su->orig_ino;
        du->recl = su->recl;
        if (su->filename) {
            du->filename = dup_cstr(su->filename);
            if (!du->filename) goto fail;
        }
        if (su->mmap_entry) {
            du->mmap_entry = spice_mmap_retain(su->mmap_entry);
        } else if (su->fp) {
            if (!su->filename || !su->has_fid) goto fail;
#ifndef _WIN32
            int fd = open(su->filename, O_RDONLY | O_NONBLOCK);
            if (fd < 0) goto fail;
            struct stat st;
            if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
                (uint64_t)st.st_dev != su->orig_dev ||
                (uint64_t)st.st_ino != su->orig_ino) {
                close(fd);
                goto fail;
            }
            int fl = fcntl(fd, F_GETFL, 0);
            if (fl >= 0 && (fl & O_NONBLOCK)) {
                (void)fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
            }
            du->fp = fdopen(fd, "rb");
            if (!du->fp) {
                close(fd);
                goto fail;
            }
#else
            du->fp = path_fopen(su->filename, "rb");
            if (!du->fp) goto fail;
            uint64_t dev = 0, ino = 0;
            if (!get_fp_file_id(du->fp, &dev, &ino) ||
                dev != su->orig_dev || ino != su->orig_ino) {
                goto fail;
            }
#endif
            int64_t pos = ftell64(su->fp);
            if (pos < 0 || fseek64(du->fp, pos, SEEK_SET) != 0) {
                goto fail;
            }
        }
    }
    return 0;

fail:
    f2c_rt_destroy(dst);
    return -1;
}

void f2c_rt_destroy(F2cRuntime *rt) {
    for (int i = 0; i < F2C_MAX_UNITS; i++) {
        (void)close_unit(&rt->units[i]);
    }
    f2c_rt_clear_handle_pins(rt);
}

/* -------------------------------------------------------------------------
 * Pure stateless f2c builtins (exact stock libf2c math semantics)
 * ------------------------------------------------------------------------- */

int sctx_f2c_s_copy_rt(char *a, char *b, ftnlen la, ftnlen lb) {
    if (la <= 0) return 0;
    ftnlen copy_len = la < lb ? la : lb;
    if (copy_len < 0) copy_len = 0;
    if (copy_len > 0) {
        memmove(a, b, (size_t)copy_len);
    }
    if (la > copy_len) {
        memset(a + copy_len, ' ', (size_t)(la - copy_len));
    }
    return 0;
}

integer sctx_f2c_s_cmp_rt(const char *a0, const char *b0, ftnlen la, ftnlen lb) {
    const unsigned char *a = (const unsigned char *)a0;
    const unsigned char *b = (const unsigned char *)b0;
    if (la < 0) la = 0;
    if (lb < 0) lb = 0;
    ftnlen n = la < lb ? la : lb;
    for (ftnlen i = 0; i < n; i++) {
        if (a[i] != b[i]) return (integer)a[i] - (integer)b[i];
    }
    for (ftnlen i = n; i < la; i++) {
        if (a[i] != ' ') return (integer)a[i] - (integer)' ';
    }
    for (ftnlen i = n; i < lb; i++) {
        if (b[i] != ' ') return (integer)' ' - (integer)b[i];
    }
    return 0;
}

int s_cat(char *lp, char **rpp, integer *rnp, integer *np, ftnlen ll) {
    if (ll <= 0) return 0;
    integer n = *np;
    int overlaps = 0;
    if ((size_t)ll > 4096) {
        const uintptr_t l_lo = (uintptr_t)lp;
        const uintptr_t l_hi = l_lo + (size_t)ll;
        for (integer i = 0; i < n; i++) {
            if (rnp[i] > 0) {
                uintptr_t r_lo = (uintptr_t)rpp[i];
                uintptr_t r_hi = r_lo + (size_t)rnp[i];
                if (r_lo < l_hi && l_lo < r_hi) { overlaps = 1; break; }
            }
        }
    }

    char stack_buf[4096];
    char *dst = lp;
    char *heap_tmp = NULL;
    if ((size_t)ll <= sizeof(stack_buf)) {
        dst = stack_buf;
    } else if (overlaps) {
        heap_tmp = (char *)malloc((size_t)ll);
        if (!heap_tmp) return -1;
        dst = heap_tmp;
    }

    ftnlen pos = 0;
    for (integer i = 0; i < n && pos < ll; i++) {
        ftnlen rlen = rnp[i];
        ftnlen take = rlen < (ll - pos) ? rlen : (ll - pos);
        if (take > 0) {
            memcpy(dst + pos, rpp[i], (size_t)take);
            pos += take;
        }
    }
    if (pos < ll) {
        memset(dst + pos, ' ', (size_t)(ll - pos));
    }
    if (dst != lp) {
        memcpy(lp, dst, (size_t)ll);
        free(heap_tmp);
    }
    return 0;
}

integer i_len(char *s, ftnlen n) {
    (void)s;
    return n;
}

integer i_indx(char *a, char *b, ftnlen la, ftnlen lb) {
    if (lb <= 0) return 1;
    if (lb > la) return 0;
    for (ftnlen i = 0; i <= la - lb; i++) {
        if (memcmp(a + i, b, (size_t)lb) == 0) {
            return i + 1;
        }
    }
    return 0;
}

double d_nint(doublereal *x) {
    return (*x >= 0.0) ? floor(*x + 0.5) : -floor(0.5 - *x);
}

integer i_dnnt(doublereal *x) {
    return (integer)d_nint(x);
}

double d_sign(doublereal *a, doublereal *b) {
    double x = (*a >= 0.0) ? *a : -*a;
    return (*b >= 0.0) ? x : -x;
}

/* Exact stock CSPICE libf2c d_mod (division, truncation, subtraction). */
double d_mod(doublereal *x, doublereal *y) {
    double quotient;
    if ((quotient = *x / *y) >= 0.0) {
        quotient = floor(quotient);
    } else {
        quotient = -floor(-quotient);
    }
    return *x - (*y) * quotient;
}

double d_int(doublereal *x) {
    return (*x > 0.0) ? floor(*x) : -floor(-*x);
}

/* Exact stock CSPICE libf2c d_lg10. */
double d_lg10(doublereal *x) {
    static const double log10e = 0.43429448190325182765;
    return log10e * log(*x);
}

double pow_dd(doublereal *ap, doublereal *bp) {
    return pow(*ap, *bp);
}

double pow_di(doublereal *ap, integer *bp) {
    double powv = 1.0;
    double x = *ap;
    integer n = *bp;
    if (n != 0) {
        uint32_t u;
        if (n < 0) {
            u = 0u - (uint32_t)n;
            x = 1.0 / x;
        } else {
            u = (uint32_t)n;
        }
        for (;;) {
            if (u & 1u) powv *= x;
            if ((u >>= 1) == 0) break;
            x *= x;
        }
    }
    return powv;
}

logical l_lt(char *a, char *b, ftnlen la, ftnlen lb) { return s_cmp(a, b, la, lb) < 0; }
logical l_le(char *a, char *b, ftnlen la, ftnlen lb) { return s_cmp(a, b, la, lb) <= 0; }
logical l_gt(char *a, char *b, ftnlen la, ftnlen lb) { return s_cmp(a, b, la, lb) > 0; }
logical l_ge(char *a, char *b, ftnlen la, ftnlen lb) { return s_cmp(a, b, la, lb) >= 0; }

/* -------------------------------------------------------------------------
 * Per-context stateful Fortran I/O (with pinned shared mmap)
 * ------------------------------------------------------------------------- */

static FILE *fopen_exclusive_new(const char *path, int is_formatted) {
#ifdef _WIN32
    int flags = _O_CREAT | _O_EXCL | _O_RDWR | (is_formatted ? _O_TEXT : _O_BINARY);
    wchar_t wide[SCTX_PATH_CAP];
    if (!sctx_wide_path(path, wide)) return NULL;
    int fd = _wopen(wide, flags, _S_IREAD | _S_IWRITE);
    if (fd < 0) return NULL;
    FILE *fp = _fdopen(fd, is_formatted ? "w+" : "w+b");
    if (!fp) _close(fd);
    return fp;
#else
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0666);
    if (fd < 0) return NULL;
    FILE *fp = fdopen(fd, is_formatted ? "w+" : "w+b");
    if (!fp) close(fd);
    return fp;
#endif
}

static FILE *fopen_append_create(const char *path, int is_formatted) {
#ifdef _WIN32
    return wide_fopen(path, is_formatted ? L"a" : L"ab");
#else
    int fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0666);
    if (fd < 0) return NULL;
    FILE *fp = fdopen(fd, is_formatted ? "a" : "ab");
    if (!fp) close(fd);
    return fp;
#endif
}

integer f_open(SpiceContext *ctx, olist *a) {
    F2cRuntime *rt = &ctx->f2c;
    if (a->ounit < 0 || a->ounit >= F2C_MAX_UNITS) return 101;

    F2cUnit *u = &rt->units[a->ounit];
    (void)close_unit(u);

    char path[SCTX_PATH_CAP];
    path[0] = '\0';
    if (a->ofnm && a->ofnmlen > 0) {
        sctx_rtrim_ftn_to_c(a->ofnm, a->ofnmlen, path, sizeof(path));
    }

    int is_direct = a->oacc && ci_starts_with(a->oacc, 'd');
    int is_formatted = is_direct ? (a->ofm && ci_starts_with(a->ofm, 'f'))
                                 : (!a->ofm || ci_starts_with(a->ofm, 'f'));
    int is_scratch = a->osta && ci_starts_with(a->osta, 's');
    int is_old = a->osta && ci_starts_with(a->osta, 'o');
    int is_new = a->osta && ci_starts_with(a->osta, 'n');

    u->is_direct = is_direct;
    u->is_formatted = is_formatted;
    u->is_scratch = is_scratch;
    u->is_writable = 0;
    u->recl = a->orl > 0 ? (int32_t)a->orl : 1024;

    if (is_scratch) {
        errno = 0;
        u->fp = tmpfile();
        if (!u->fp) return errno ? errno : 102;
        u->is_writable = 1;
        u->in_use = 1;
        return 0;
    }

    if (path[0] == '\0') {
        snprintf(path, sizeof(path), "fort.%d", (int)a->ounit);
    }

    if (is_direct && is_old) {
        /* If an evicted writable handle is reconnecting, verify the pathname still
         * refers to the original file identity so an atomic hot-replace cannot
         * silently redirect writes to a different file. */
        F2cHandlePin *wpin = find_writable_handle_pin(rt, path);
        if (wpin) {
            if (!wpin->has_orig_fid) return 105;
            errno = 0;
            int opened_writable = 1;
            FILE *wfp = path_fopen(path, "r+b");
            if (!wfp && (errno == EACCES || errno == EPERM || errno == EROFS)) {
                /* Match stock CSPICE: a read-only file opened via dafopw_c can still
                 * reconnect for reads after UTSIZE=23 unit eviction. */
                errno = 0;
                wfp = path_fopen(path, "rb");
                opened_writable = 0;
            }
            if (!wfp) return errno ? errno : 103;
            uint64_t dev = 0, ino = 0;
            if (!get_fp_file_id(wfp, &dev, &ino) ||
                dev != wpin->orig_dev || ino != wpin->orig_ino) {
                fclose(wfp);
                return 105;
            }
            char *fn = dup_cstr(path);
            if (!fn) {
                fclose(wfp);
                return ENOMEM;
            }
            u->fp = wfp;
            u->is_writable = opened_writable;
            u->filename = fn;
            u->in_use = 1;
            return 0;
        }
        /* Reuse an active logical DAF/DAS handle's pinned mmap if this file is
         * already open in this context (survives UTSIZE=23 unit eviction across
         * atomic hot-reload). Temporary probes (getfat, zzascii, etc.) are NOT
         * pinned here — only zzddhopn_ pins, and zzddhcls_ unpins. */
        errno = 0;
        SpiceMmapEntry *pinned = find_pinned_mmap(rt, path);
        SpiceMmapEntry *me = pinned ? spice_mmap_retain(pinned) : spice_mmap_acquire(path);
        if (!me) {
#ifdef _WIN32
            DWORD err = GetLastError();
            return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? ENOENT : 103;
#else
            return errno ? errno : 103;
#endif
        }
        char *fn = dup_cstr(path);
        if (!fn) {
            spice_mmap_release(me);
            return ENOMEM;
        }
        u->mmap_entry = me;
        u->filename = fn;
        u->in_use = 1;
        return 0;
    }

    errno = 0;
    if (is_new) {
        if (ctx->in_errdev_io > 0) {
            u->fp = fopen_append_create(path, is_formatted);
            if (!u->fp) return errno ? errno : 104;
            u->is_writable = 1;
        } else {
            u->fp = fopen_exclusive_new(path, is_formatted);
            if (!u->fp) return (errno == EEXIST) ? 128 : (errno ? errno : 104);
            u->is_writable = 1;
        }
    } else if (is_old) {
        u->fp = path_fopen(path, "rb");
        if (!u->fp) return errno ? errno : 104;
        u->has_fid = get_fp_file_id(u->fp, &u->orig_dev, &u->orig_ino);
    } else {
        /* STATUS='UNKNOWN' / omitted: open existing without truncating (matching libf2c),
         * falling back to creating a new file. */
        u->fp = is_formatted ? path_fopen(path, "r+") : path_fopen(path, "r+b");
        if (!u->fp) {
            errno = 0;
            u->fp = is_formatted ? path_fopen(path, "w+") : path_fopen(path, "w+b");
        }
        if (!u->fp) return errno ? errno : 104;
        u->is_writable = 1;
    }

    u->filename = dup_cstr(path);
    if (!u->filename) {
        fclose(u->fp);
        u->fp = NULL;
        u->is_writable = 0;
        return ENOMEM;
    }
    u->in_use = 1;
    return 0;
}

integer f_clos(SpiceContext *ctx, cllist *a) {
    F2cRuntime *rt = &ctx->f2c;
    if (a->cunit < 0 || a->cunit >= F2C_MAX_UNITS) return 0;
    F2cUnit *u = &rt->units[a->cunit];
    int do_delete = a->csta && ci_starts_with(a->csta, 'd');
    int rc = 0;

    if (do_delete && u->in_use && u->filename && !u->is_scratch) {
#ifdef _WIN32
        /* CRT fopen/_open handles lack DELETE access for SetFileInformationByHandle.
         * Record the file identity, close the unit (releasing both FILE* and mmap view),
         * verify the path still refers to the same file, then DeleteFileW. */
        uint64_t orig_dev = 0, orig_ino = 0;
        int has_id = 0;
        if (u->fp) {
            has_id = get_fp_file_id(u->fp, &orig_dev, &orig_ino);
        } else if (u->mmap_entry && u->mmap_entry->fid.ino != 0) {
            orig_dev = u->mmap_entry->fid.dev;
            orig_ino = u->mmap_entry->fid.ino;
            has_id = 1;
        }
        wchar_t del_path[SCTX_PATH_CAP];
        int have_path = sctx_wide_path(u->filename, del_path);
        int close_rc = close_unit(u);
        if (!have_path) return close_rc != 0 ? close_rc : 114;

        int can_delete = !has_id;
        if (has_id) {
            HANDLE fh = CreateFileW(del_path, 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (fh != INVALID_HANDLE_VALUE) {
                BY_HANDLE_FILE_INFORMATION info;
                if (GetFileInformationByHandle(fh, &info)) {
                    uint64_t cur_dev = (uint64_t)info.dwVolumeSerialNumber;
                    uint64_t cur_ino = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
                    if (cur_dev == orig_dev && cur_ino == orig_ino) {
                        can_delete = 1;
                    }
                }
                CloseHandle(fh);
            }
        }
        if (can_delete && !DeleteFileW(del_path)) {
            DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                rc = 114;
            }
        }
        return close_rc != 0 ? close_rc : rc;
#else
        /* Verify path still refers to the same inode while the descriptor is still open
         * so an atomic hot-replace cannot be deleted by error cleanup. Use stat() so a
         * symlink path matches the target inode opened via open()/fstat(). */
        uint64_t orig_dev = 0, orig_ino = 0;
        int has_id = 0;
        if (u->fp) {
            has_id = get_fp_file_id(u->fp, &orig_dev, &orig_ino);
        } else if (u->mmap_entry) {
            orig_dev = u->mmap_entry->fid.dev;
            orig_ino = u->mmap_entry->fid.ino;
            has_id = 1;
        }
        if (has_id) {
            struct stat st;
            if (stat(u->filename, &st) == 0 &&
                (uint64_t)st.st_dev == orig_dev &&
                (uint64_t)st.st_ino == orig_ino) {
                if (unlink(u->filename) != 0) {
                    rc = errno ? errno : 114;
                }
            }
        }
#endif
    }

    int close_rc = close_unit(u);
    return close_rc != 0 ? close_rc : rc;
}

integer f_inqu(SpiceContext *ctx, inlist *a) {
    F2cRuntime *rt = &ctx->f2c;
    F2cUnit *u = NULL;
    int unit_num = -1;
    char path[SCTX_PATH_CAP];
    path[0] = '\0';

    if (a->infile && a->infilen > 0) {
        sctx_rtrim_ftn_to_c(a->infile, a->infilen, path, sizeof(path));
#ifndef _WIN32
        struct stat path_st;
        int have_path_st = (stat(path, &path_st) == 0);
#endif
        for (int i = 0; i < F2C_MAX_UNITS; i++) {
            if (!rt->units[i].in_use || !rt->units[i].filename) continue;
            int matched = (strcmp(rt->units[i].filename, path) == 0);
#ifndef _WIN32
            if (!matched && have_path_st) {
                struct stat unit_st;
                if (stat(rt->units[i].filename, &unit_st) == 0 &&
                    unit_st.st_dev == path_st.st_dev &&
                    unit_st.st_ino == path_st.st_ino) {
                    matched = 1;
                }
            }
#endif
            if (matched) {
                u = &rt->units[i];
                unit_num = i;
                break;
            }
        }
        if (a->inex) {
            /* Match stock CSPICE inquire.c: access() avoids 32-bit stat size overflow (>2 GB on Windows). */
#ifdef _WIN32
            wchar_t wide[SCTX_PATH_CAP];
            *a->inex = (sctx_wide_path(path, wide) && _waccess(wide, 0) == 0) ? TRUE_ : FALSE_;
#else
            *a->inex = (access(path, F_OK) == 0) ? TRUE_ : FALSE_;
#endif
        }
    } else {
        if (a->inunit >= 0 && a->inunit < F2C_MAX_UNITS) {
            if (rt->units[a->inunit].in_use) {
                u = &rt->units[a->inunit];
                unit_num = (int)a->inunit;
            }
            if (a->inex) *a->inex = TRUE_;
        } else {
            if (a->inex) *a->inex = FALSE_;
        }
    }

    if (a->inopen) *a->inopen = (u != NULL) ? TRUE_ : FALSE_;
    if (a->innum) *a->innum = (u != NULL) ? unit_num : -1;
    if (a->innamed) *a->innamed = (u && u->filename) ? TRUE_ : FALSE_;
    if (a->inname) put_ftn_str(a->inname, a->innamlen, (u && u->filename) ? u->filename : "");
    if (a->inacc) put_ftn_str(a->inacc, a->inacclen, u ? (u->is_direct ? "DIRECT" : "SEQUENTIAL") : "UNDEFINED");
    if (a->inseq) put_ftn_str(a->inseq, a->inseqlen, u ? (u->is_direct ? "NO" : "YES") : "UNKNOWN");
    if (a->indir) put_ftn_str(a->indir, a->indirlen, u ? (u->is_direct ? "YES" : "NO") : "UNKNOWN");
    if (a->inform) put_ftn_str(a->inform, a->informlen, u ? (u->is_formatted ? "FORMATTED" : "UNFORMATTED") : "UNDEFINED");
    if (a->infmt) put_ftn_str(a->infmt, a->infmtlen, u ? (u->is_formatted ? "YES" : "NO") : "UNKNOWN");
    if (a->inunf) put_ftn_str(a->inunf, a->inunflen, u ? (u->is_formatted ? "NO" : "YES") : "UNKNOWN");
    if (a->inrecl) *a->inrecl = u ? u->recl : 0;
    if (a->innrec) *a->innrec = 0;
    if (a->inblank) put_ftn_str(a->inblank, a->inblanklen, "NULL");
    return 0;
}

integer f_rew(SpiceContext *ctx, alist *a) {
    F2cRuntime *rt = &ctx->f2c;
    if (a->aunit < 0 || a->aunit >= F2C_MAX_UNITS) return 101;
    F2cUnit *u = &rt->units[a->aunit];
    if (!u->in_use) return 0;
    if (u->fp) {
        rewind(u->fp);
    }
    return 0;
}

/* --- Direct unformatted I/O (DAF / DAS binary kernels) --- */

static int upgrade_mmap_unit_for_write(F2cRuntime *rt, F2cUnit *u) {
    if (u->fp) return 0;
    if (!u->filename) return 105;
    FILE *fp = path_fopen(u->filename, "r+b");
    if (!fp) return errno ? errno : 105;

    /* Verify the reopened file matches the originally mapped file identity so
     * an atomic hot-reload replacement cannot redirect writes to the new file. */
    if (u->mmap_entry) {
        uint64_t dev = 0, ino = 0;
        if (!get_fp_file_id(fp, &dev, &ino) ||
            dev != u->mmap_entry->fid.dev ||
            ino != u->mmap_entry->fid.ino) {
            fclose(fp);
            return 105;
        }
        spice_mmap_release(u->mmap_entry);
        u->mmap_entry = NULL;
        for (F2cHandlePin *p = rt->handle_pins; p != NULL; p = p->next) {
            if (p->path && strcmp(p->path, u->filename) == 0) {
                p->is_writable = 1;
                p->has_orig_fid = 1;
                p->orig_dev = dev;
                p->orig_ino = ino;
                if (p->entry) {
                    spice_mmap_release(p->entry);
                    p->entry = NULL;
                }
                p->is_native_ro_daf = 0;
                daf_cache_invalidate(rt, p);
            }
        }
    }
    u->fp = fp;
    u->is_writable = 1;
    return 0;
}

integer s_rdue(SpiceContext *ctx, cilist *a) {
    F2cRuntime *rt = &ctx->f2c;
    rt->cur_unit_idx = (int)a->ciunit;
    rt->cur_rec = (int32_t)a->cirec;
    rt->cur_rec_off = 0;
    rt->cur_writing = 0;
    rt->cur_status = 0;
    if (a->ciunit < 0 || a->ciunit >= F2C_MAX_UNITS || !rt->units[a->ciunit].in_use) {
        rt->cur_status = 101;
        return 101;
    }
    if (a->cirec <= 0) {
        rt->cur_status = 106;
        return 106;
    }
    return 0;
}

integer s_wdue(SpiceContext *ctx, cilist *a) {
    F2cRuntime *rt = &ctx->f2c;
    rt->cur_unit_idx = (int)a->ciunit;
    rt->cur_rec = (int32_t)a->cirec;
    rt->cur_rec_off = 0;
    rt->cur_writing = 1;
    rt->cur_status = 0;
    if (a->ciunit < 0 || a->ciunit >= F2C_MAX_UNITS || !rt->units[a->ciunit].in_use) {
        rt->cur_status = 101;
        return 101;
    }
    if (a->cirec <= 0) {
        rt->cur_status = 106;
        return 106;
    }
    F2cUnit *u = &rt->units[a->ciunit];
    if (u->mmap_entry) {
        int rc = upgrade_mmap_unit_for_write(rt, u);
        if (rc != 0) {
            rt->cur_status = rc;
            return rc;
        }
    }
    if (u->fp) {
        int64_t off = (int64_t)(a->cirec - 1) * (int64_t)u->recl;
        if (fseek64(u->fp, off, SEEK_SET) != 0) {
            rt->cur_status = errno ? errno : 107;
            return rt->cur_status;
        }
    }
    return 0;
}

integer do_uio(SpiceContext *ctx, integer *number, char *ptr, ftnlen len) {
    F2cRuntime *rt = &ctx->f2c;
    if (rt->cur_status != 0) return rt->cur_status;
    if (rt->cur_unit_idx < 0 || rt->cur_unit_idx >= F2C_MAX_UNITS) return 101;
    F2cUnit *u = &rt->units[rt->cur_unit_idx];
    if (*number < 0 || len < 0) { rt->cur_status = 110; return 110; }
    size_t nbytes = (size_t)(*number) * (size_t)len;
    if (u->recl > 1 && rt->cur_rec_off + nbytes > (size_t)u->recl) {
        rt->cur_status = 110;
        return 110;
    }
    int64_t off = (int64_t)(rt->cur_rec - 1) * (int64_t)u->recl + (int64_t)rt->cur_rec_off;

    if (!rt->cur_writing) {
        if (u->mmap_entry) {
            const unsigned char *base = u->mmap_entry->data;
            size_t total = u->mmap_entry->size;
            /* Lock-free direct read from shared mmap.
             * Match stock CSPICE do_ud: reject short/truncated records with EOF (-1). */
            if (off < 0 || (size_t)off > total || nbytes > total - (size_t)off) {
                rt->cur_status = -1;
                return -1;
            }
            if (nbytes > 0) memcpy(ptr, base + (size_t)off, nbytes);
            rt->cur_rec_off += nbytes;
            return 0;
        }
        if (!u->fp) { rt->cur_status = 108; return 108; }
        if (fseek64(u->fp, off, SEEK_SET) != 0) {
            rt->cur_status = errno ? errno : 108;
            return rt->cur_status;
        }
        size_t got = fread(ptr, 1, nbytes, u->fp);
        if (got != nbytes) {
            rt->cur_status = ferror(u->fp) ? (errno ? errno : 108) : -1;
            return rt->cur_status;
        }
        rt->cur_rec_off += nbytes;
        return 0;
    } else {
        if (!u->fp) { rt->cur_status = 109; return 109; }
        if (fwrite(ptr, 1, nbytes, u->fp) != nbytes) {
            rt->cur_status = errno ? errno : 109;
            return rt->cur_status;
        }
        rt->cur_rec_off += nbytes;
        return 0;
    }
}

integer e_rdue(SpiceContext *ctx) { return ctx->f2c.cur_status; }

integer e_wdue(SpiceContext *ctx) {
    F2cRuntime *rt = &ctx->f2c;
    if (rt->cur_status != 0) return rt->cur_status;
    if (rt->cur_unit_idx >= 0 && rt->cur_unit_idx < F2C_MAX_UNITS) {
        F2cUnit *u = &rt->units[rt->cur_unit_idx];
        /* Flush each direct record write immediately so ENOSPC/EIO surfaces
         * in WRITE IOSTAT rather than being discarded during CLOSE/eviction. */
        if (u->fp && fflush(u->fp) != 0) {
            rt->cur_status = errno ? errno : 109;
            return rt->cur_status;
        }
    }
    return 0;
}

/* --- Sequential formatted I/O (text kernels: .tls, .tpc, .tf, .tsc, .tm) --- */

/* Unified LF / CRLF / lone-CR line reader for FILE*.
 * Always consumes through the end-of-line marker even if a line exceeds `cap`.
 * Locks the stream once per line rather than once per byte. */
static int read_next_line(F2cUnit *u, char *buf, size_t cap, size_t *out_len) {
    if (!u->fp) return 110;
    lock_stream(u->fp);
    int ch = read_char(u->fp);
    if (ch == EOF) {
        int rc = feof(u->fp) ? -1 : (errno ? errno : 110);
        unlock_stream(u->fp);
        return rc;
    }
    size_t n = 0;
    while (ch != EOF) {
        if (ch == '\n') break;
        if (ch == '\r') {
            int nxt = read_char(u->fp);
            if (nxt != '\n' && nxt != EOF) {
                ungetc(nxt, u->fp);
            }
            break;
        }
        if (n + 1 < cap) buf[n++] = (char)ch;
        ch = read_char(u->fp);
    }
    unlock_stream(u->fp);
    buf[n] = '\0';
    *out_len = n;
    return 0;
}

integer s_rsfe(SpiceContext *ctx, cilist *a) {
    F2cRuntime *rt = &ctx->f2c;
    rt->cur_unit_idx = (int)a->ciunit;
    rt->cur_writing = 0;
    rt->cur_fmt = a->cifmt;
    rt->cur_item = 0;
    rt->cur_status = 0;
    rt->line_len = 0;
    rt->line_pos = 0;

    if (a->ciunit < 0 || a->ciunit >= F2C_MAX_UNITS || !rt->units[a->ciunit].in_use) {
        rt->cur_status = 101;
        return 101;
    }
    int rc = read_next_line(&rt->units[a->ciunit], rt->line_buf, sizeof(rt->line_buf), &rt->line_len);
    if (rc != 0) {
        rt->cur_status = rc;
        return rc;
    }
    return 0;
}

integer e_rsfe(SpiceContext *ctx) { return ctx->f2c.cur_status; }

integer s_wsfe(SpiceContext *ctx, cilist *a) {
    F2cRuntime *rt = &ctx->f2c;
    rt->cur_unit_idx = (int)a->ciunit;
    rt->cur_writing = 1;
    rt->cur_fmt = a->cifmt;
    rt->cur_item = 0;
    rt->cur_status = 0;
    if (a->ciunit < 0 || a->ciunit >= F2C_MAX_UNITS || !rt->units[a->ciunit].in_use) {
        rt->cur_status = 101;
        return 101;
    }
    F2cUnit *u = &rt->units[a->ciunit];
    if (u->fp && a->cifmt && strstr(a->cifmt, "1X") != NULL) {
        if (fputc(' ', u->fp) == EOF) {
            rt->cur_status = errno ? errno : 113;
            return rt->cur_status;
        }
    }
    return 0;
}

integer do_fio(SpiceContext *ctx, integer *number, char *ptr, ftnlen len) {
    F2cRuntime *rt = &ctx->f2c;
    if (rt->cur_status != 0) return rt->cur_status;
    F2cUnit *u = &rt->units[rt->cur_unit_idx];

    if (!rt->cur_writing) {
        for (integer k = 0; k < *number; k++) {
            char *dst = ptr + (size_t)k * (size_t)len;
            size_t copy_n = rt->line_len < (size_t)len ? rt->line_len : (size_t)len;
            if (copy_n > 0) memcpy(dst, rt->line_buf, copy_n);
            if (copy_n < (size_t)len) memset(dst + copy_n, ' ', (size_t)len - copy_n);
        }
        return 0;
    } else {
        if (!u->fp) { rt->cur_status = 109; return 109; }
        int is_d_item = (rt->cur_fmt && strstr(rt->cur_fmt, "D25.17") != NULL && rt->cur_item == 1);
        for (integer k = 0; k < *number; k++) {
            if (is_d_item && len == (ftnlen)sizeof(doublereal)) {
                double val;
                memcpy(&val, ptr + (size_t)k * sizeof(doublereal), sizeof(double));
                char dbuf[64];
                int n = snprintf(dbuf, sizeof(dbuf), "%25.17E", val);
                if (n < 0) { rt->cur_status = 113; return 113; }
                for (int j = 0; j < n; j++) {
                    if (dbuf[j] == 'E') dbuf[j] = 'D';
                }
                if (fwrite(dbuf, 1, (size_t)n, u->fp) != (size_t)n) {
                    rt->cur_status = errno ? errno : 113;
                    return rt->cur_status;
                }
            } else {
                if (fwrite(ptr + (size_t)k * (size_t)len, 1, (size_t)len, u->fp) != (size_t)len) {
                    rt->cur_status = errno ? errno : 113;
                    return rt->cur_status;
                }
            }
            rt->cur_item++;
        }
        return 0;
    }
}

integer e_wsfe(SpiceContext *ctx) {
    F2cRuntime *rt = &ctx->f2c;
    if (rt->cur_status != 0) return rt->cur_status;
    F2cUnit *u = &rt->units[rt->cur_unit_idx];
    if (u->fp) {
        if (!rt->cur_fmt || strchr(rt->cur_fmt, '$') == NULL) {
            if (fputc('\n', u->fp) == EOF) {
                rt->cur_status = errno ? errno : 113;
                return rt->cur_status;
            }
        }
        if (u->fp == stdout || u->fp == stderr) {
            (void)fflush(u->fp);
        }
    }
    return 0;
}

/* --- List-directed I/O (DAF/DAS transfer files: dafbt_/daftb_/dasbt_/dastb_) --- */

static int lio_next_char_skip_sep(F2cRuntime *rt) {
    F2cUnit *u = &rt->units[rt->cur_unit_idx];
    for (;;) {
        while (rt->line_pos < rt->line_len) {
            unsigned char ch = (unsigned char)rt->line_buf[rt->line_pos];
            if (ch == ' ' || ch == '\t') {
                rt->line_pos++;
                continue;
            }
            return (int)ch;
        }
        int rc = read_next_line(u, rt->line_buf, sizeof(rt->line_buf), &rt->line_len);
        rt->line_pos = 0;
        if (rc != 0) {
            rt->cur_status = rc;
            return -2;
        }
    }
}

static void lio_skip_post_delim(F2cRuntime *rt) {
    while (rt->line_pos < rt->line_len &&
           (rt->line_buf[rt->line_pos] == ' ' || rt->line_buf[rt->line_pos] == '\t')) {
        rt->line_pos++;
    }
    if (rt->line_pos < rt->line_len && rt->line_buf[rt->line_pos] == ',') {
        rt->line_pos++;
    }
}

static int lio_read_item(F2cRuntime *rt, integer type, char *dst, ftnlen len) {
    int ch = lio_next_char_skip_sep(rt);
    if (ch == -2) return rt->cur_status;

    if (type == 9) { /* TYCHAR */
        if (ch == '\'' || ch == '"') {
            char quote = (char)ch;
            rt->line_pos++;
            ftnlen out = 0;
            for (;;) {
                if (rt->line_pos >= rt->line_len) {
                    /* Quoted Fortran string continuing onto the next line */
                    int rc = read_next_line(&rt->units[rt->cur_unit_idx],
                                            rt->line_buf, sizeof(rt->line_buf), &rt->line_len);
                    rt->line_pos = 0;
                    if (rc != 0) { rt->cur_status = rc; return rc; }
                    continue;
                }
                char c = rt->line_buf[rt->line_pos++];
                if (c == quote) {
                    if (rt->line_pos < rt->line_len && rt->line_buf[rt->line_pos] == quote) {
                        rt->line_pos++;
                    } else {
                        break;
                    }
                }
                if (out < len) dst[out++] = c;
            }
            if (out < len) memset(dst + out, ' ', (size_t)(len - out));
            lio_skip_post_delim(rt);
            return 0;
        }
        /* Unquoted string token */
        ftnlen out = 0;
        while (rt->line_pos < rt->line_len) {
            char c = rt->line_buf[rt->line_pos];
            if (c == ' ' || c == '\t' || c == ',' || c == '/') break;
            rt->line_pos++;
            if (out < len) dst[out++] = c;
        }
        if (out < len) memset(dst + out, ' ', (size_t)(len - out));
        lio_skip_post_delim(rt);
        return 0;
    }

    /* Numeric / logical token */
    char tok[128];
    size_t tn = 0;
    while (rt->line_pos < rt->line_len) {
        char c = rt->line_buf[rt->line_pos];
        if (c == ' ' || c == '\t' || c == ',' || c == '/') break;
        rt->line_pos++;
        if (tn + 1 < sizeof(tok)) tok[tn++] = c;
    }
    tok[tn] = '\0';
    lio_skip_post_delim(rt);
    if (tn == 0) { rt->cur_status = 115; return 115; }

    if (type == 3) { /* TYLONG */
        char *end = NULL;
        long v = strtol(tok, &end, 10);
        if (end == tok || *end != '\0') { rt->cur_status = 115; return 115; }
        integer iv = (integer)v;
        memcpy(dst, &iv, sizeof(iv));
        return 0;
    }
    if (type == 4 || type == 5) { /* TYREAL / TYDREAL */
        for (size_t i = 0; i < tn; i++) {
            if (tok[i] == 'D' || tok[i] == 'd') tok[i] = 'E';
        }
        char *end = NULL;
        double dv = strtod(tok, &end);
        if (end == tok || *end != '\0') { rt->cur_status = 115; return 115; }
        if (type == 4) {
            real rv = (real)dv;
            memcpy(dst, &rv, sizeof(rv));
        } else {
            doublereal d = (doublereal)dv;
            memcpy(dst, &d, sizeof(d));
        }
        return 0;
    }
    if (type == 8) { /* TYLOGICAL */
        const char *p = (tok[0] == '.') ? tok + 1 : tok;
        logical lv;
        if (p[0] == 'T' || p[0] == 't') lv = TRUE_;
        else if (p[0] == 'F' || p[0] == 'f') lv = FALSE_;
        else { rt->cur_status = 115; return 115; }
        memcpy(dst, &lv, sizeof(lv));
        return 0;
    }
    rt->cur_status = 111;
    return 111;
}

integer s_rsle(SpiceContext *ctx, cilist *a) {
    F2cRuntime *rt = &ctx->f2c;
    rt->cur_unit_idx = (int)a->ciunit;
    rt->cur_writing = 0;
    rt->cur_fmt = NULL;
    rt->cur_item = 0;
    rt->cur_status = 0;
    rt->line_len = 0;
    rt->line_pos = 0;
    if (a->ciunit < 0 || a->ciunit >= F2C_MAX_UNITS || !rt->units[a->ciunit].in_use) {
        rt->cur_status = 101;
        return 101;
    }
    return 0;
}
integer e_rsle(SpiceContext *ctx) {
    ctx->f2c.line_len = 0;
    ctx->f2c.line_pos = 0;
    return ctx->f2c.cur_status;
}
integer s_wsle(SpiceContext *ctx, cilist *a) { return s_wsfe(ctx, a); }
integer e_wsle(SpiceContext *ctx) { return e_wsfe(ctx); }

integer do_lio(SpiceContext *ctx, integer *type, integer *number, char *ptr, ftnlen len) {
    F2cRuntime *rt = &ctx->f2c;
    if (rt->cur_status != 0) return rt->cur_status;
    if (!rt->cur_writing) {
        for (integer k = 0; k < *number; k++) {
            int rc = lio_read_item(rt, *type, ptr + (size_t)k * (size_t)len, len);
            if (rc != 0) return rc;
        }
        return 0;
    }
    F2cUnit *u = &rt->units[rt->cur_unit_idx];
    if (!u->fp) { rt->cur_status = 109; return 109; }
    for (integer k = 0; k < *number; k++) {
        int err = 0;
        if (*type == 9) { /* TYCHAR */
            err = (fwrite(ptr + (size_t)k * (size_t)len, 1, (size_t)len, u->fp) != (size_t)len);
        } else if (*type == 3) { /* TYLONG / integer */
            integer v;
            memcpy(&v, ptr + (size_t)k * sizeof(integer), sizeof(integer));
            err = (fprintf(u->fp, " %d", (int)v) < 0);
        } else if (*type == 4) { /* TYREAL */
            real v;
            memcpy(&v, ptr + (size_t)k * sizeof(real), sizeof(real));
            err = (fprintf(u->fp, " %.9g", (double)v) < 0);
        } else if (*type == 5) { /* TYDREAL */
            doublereal v;
            memcpy(&v, ptr + (size_t)k * sizeof(doublereal), sizeof(doublereal));
            err = (fprintf(u->fp, " %.17g", v) < 0);
        } else if (*type == 8) { /* TYLOGICAL */
            logical v;
            memcpy(&v, ptr + (size_t)k * sizeof(logical), sizeof(logical));
            err = (fprintf(u->fp, " %c", v ? 'T' : 'F') < 0);
        }
        if (err) {
            rt->cur_status = errno ? errno : 113;
            return rt->cur_status;
        }
    }
    return 0;
}

/* --- OS intrinsics --- */

int date_and_time__(SpiceContext *ctx, char *date, char *time_out, char *zone,
                    integer *values, ftnlen date_len, ftnlen time_len, ftnlen zone_len) {
    (void)ctx;
    time_t now = time(NULL);
    struct tm tm_buf;
    int offset_min = 0;
#ifdef _WIN32
    localtime_s(&tm_buf, &now);
    TIME_ZONE_INFORMATION tzi;
    DWORD tzid = GetTimeZoneInformation(&tzi);
    if (tzid != TIME_ZONE_ID_INVALID) {
        long bias = tzi.Bias;
        if (tzid == TIME_ZONE_ID_DAYLIGHT) bias += tzi.DaylightBias;
        else if (tzid == TIME_ZONE_ID_STANDARD) bias += tzi.StandardBias;
        offset_min = -(int)bias;
    }
#else
    localtime_r(&now, &tm_buf);
    offset_min = (int)(tm_buf.tm_gmtoff / 60);
#endif
    char buf[32];
    if (date && date_len > 0) {
        snprintf(buf, sizeof(buf), "%04d%02d%02d", tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday);
        put_ftn_str(date, date_len, buf);
    }
    if (time_out && time_len > 0) {
        snprintf(buf, sizeof(buf), "%02d%02d%02d.000", tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
        put_ftn_str(time_out, time_len, buf);
    }
    if (zone && zone_len > 0) {
        int am = offset_min < 0 ? -offset_min : offset_min;
        snprintf(buf, sizeof(buf), "%c%02d%02d", offset_min >= 0 ? '+' : '-', am / 60, am % 60);
        put_ftn_str(zone, zone_len, buf);
    }
    if (values) {
        values[0] = tm_buf.tm_year + 1900;
        values[1] = tm_buf.tm_mon + 1;
        values[2] = tm_buf.tm_mday;
        values[3] = (integer)offset_min;
        values[4] = tm_buf.tm_hour;
        values[5] = tm_buf.tm_min;
        values[6] = tm_buf.tm_sec;
        values[7] = 0;
    }
    return 0;
}

int exit_(SpiceContext *ctx, integer *status) {
    (void)ctx;
    exit(status ? (int)(*status) : 1);
    return 0;
}
