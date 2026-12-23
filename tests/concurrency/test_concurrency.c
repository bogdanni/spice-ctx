#include "spice_ctx.h"

#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <process.h>
#include <wchar.h>
#define getpid _getpid
static FILE *test_fopen_wb(const char *path) {
    wchar_t wide[1024];
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024)
        ? _wfopen(wide, L"wb")
        : NULL;
}
static int test_unlink(const char *path) {
    wchar_t wide[1024];
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024)
        ? _wunlink(wide)
        : -1;
}
#define unlink test_unlink
typedef HANDLE pthread_t;
typedef CRITICAL_SECTION pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER {0}
static void test_mutex_init(pthread_mutex_t *m) { InitializeCriticalSection(m); }
static void test_mutex_destroy(pthread_mutex_t *m) { DeleteCriticalSection(m); }
static void test_mutex_lock(pthread_mutex_t *m) { EnterCriticalSection(m); }
static void test_mutex_unlock(pthread_mutex_t *m) { LeaveCriticalSection(m); }
typedef struct { void *(*fn)(void *); void *arg; } WinThreadArg;
static DWORD WINAPI win_thread_tramp(LPVOID p) {
    WinThreadArg *wa = (WinThreadArg *)p;
    void *(*fn)(void *) = wa->fn;
    void *arg = wa->arg;
    free(wa);
    (void)fn(arg);
    return 0;
}
static int pthread_create(pthread_t *th, void *attr, void *(*fn)(void *), void *arg) {
    (void)attr;
    WinThreadArg *wa = (WinThreadArg *)malloc(sizeof(*wa));
    if (!wa) return -1;
    wa->fn = fn; wa->arg = arg;
    *th = CreateThread(NULL, 0, win_thread_tramp, wa, 0, NULL);
    if (!*th) { free(wa); return -1; }
    return 0;
}
static int pthread_join(pthread_t th, void **ret) {
    (void)ret;
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    return 0;
}
static const char *test_tmp_dir(void) {
    static char utf8[1024];
    if (!utf8[0]) {
        wchar_t wide[512];
        DWORD n = GetTempPathW(512, wide);
        if (n > 0 && n < 512) {
            while (n > 1 && (wide[n - 1] == L'\\' || wide[n - 1] == L'/') &&
                   !(n == 3 && wide[1] == L':')) {
                wide[--n] = L'\0';
            }
            if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, (int)sizeof(utf8), NULL, NULL) > 0)
                return utf8;
        }
        return ".";
    }
    return utf8;
}
#else
#include <pthread.h>
#include <unistd.h>
static FILE *test_fopen_wb(const char *path) { return fopen(path, "wb"); }
static void test_mutex_init(pthread_mutex_t *m) { pthread_mutex_init(m, NULL); }
static void test_mutex_destroy(pthread_mutex_t *m) { pthread_mutex_destroy(m); }
static void test_mutex_lock(pthread_mutex_t *m) { pthread_mutex_lock(m); }
static void test_mutex_unlock(pthread_mutex_t *m) { pthread_mutex_unlock(m); }
static const char *test_tmp_dir(void) {
    const char *t = getenv("TMPDIR");
    return (t && *t) ? t : "/tmp";
}
#endif

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        abort(); \
    } \
} while (0)

#define NUM_THREADS 8
#define NUM_EPOCHS  1000

static const char *SYNTH_LSK =
    "KPL/LSK\n"
    "\\begindata\n"
    "DELTET/DELTA_T_A = 32.184\n"
    "DELTET/K         = 1.657D-3\n"
    "DELTET/EB        = 1.671D-2\n"
    "DELTET/M         = ( 6.239996D0 1.99096871D-7 )\n"
    "DELTET/DELTA_AT  = ( 10, @1972-JAN-1\n"
    "                     11, @1972-JUL-1\n"
    "                     12, @1973-JAN-1\n"
    "                     13, @1974-JAN-1\n"
    "                     14, @1975-JAN-1\n"
    "                     15, @1976-JAN-1\n"
    "                     16, @1977-JAN-1\n"
    "                     17, @1978-JAN-1\n"
    "                     18, @1979-JAN-1\n"
    "                     19, @1980-JAN-1\n"
    "                     20, @1981-JUL-1\n"
    "                     21, @1982-JUL-1\n"
    "                     22, @1983-JUL-1\n"
    "                     23, @1985-JUL-1\n"
    "                     24, @1988-JAN-1\n"
    "                     25, @1990-JAN-1\n"
    "                     26, @1991-JAN-1\n"
    "                     27, @1992-JUL-1\n"
    "                     28, @1993-JUL-1\n"
    "                     29, @1994-JUL-1\n"
    "                     30, @1996-JAN-1\n"
    "                     31, @1997-JUL-1\n"
    "                     32, @1999-JAN-1\n"
    "                     33, @2006-JAN-1\n"
    "                     34, @2009-JAN-1\n"
    "                     35, @2012-JUL-1\n"
    "                     36, @2015-JUL-1\n"
    "                     37, @2017-JAN-1 )\n"
    "\\begintext\n";

static const char *SYNTH_FK =
    "KPL/FK\n"
    "\\begindata\n"
    "FRAME_SYNTH_DYN             = 1900001\n"
    "FRAME_1900001_NAME          = 'SYNTH_DYN'\n"
    "FRAME_1900001_CLASS         = 5\n"
    "FRAME_1900001_CLASS_ID      = 1900001\n"
    "FRAME_1900001_CENTER        = 10\n"
    "FRAME_1900001_RELATIVE      = 'J2000'\n"
    "FRAME_1900001_DEF_STYLE     = 'PARAMETERIZED'\n"
    "FRAME_1900001_FAMILY        = 'TWO-VECTOR'\n"
    "FRAME_1900001_PRI_AXIS      = 'X'\n"
    "FRAME_1900001_PRI_VECTOR_DEF = 'OBSERVER_TARGET_POSITION'\n"
    "FRAME_1900001_PRI_OBSERVER  = 'SUN'\n"
    "FRAME_1900001_PRI_TARGET    = 'EARTH'\n"
    "FRAME_1900001_PRI_ABCORR    = 'NONE'\n"
    "FRAME_1900001_SEC_AXIS      = 'Z'\n"
    "FRAME_1900001_SEC_VECTOR_DEF = 'CONSTANT'\n"
    "FRAME_1900001_SEC_FRAME     = 'J2000'\n"
    "FRAME_1900001_SEC_SPEC      = 'RECTANGULAR'\n"
    "FRAME_1900001_SEC_VECTOR    = ( 0.0, 0.0, 1.0 )\n"
    "\\begintext\n";

static const char *SYNTH_SCLK =
    "KPL/SCLK\n"
    "\\begindata\n"
    "SCLK_KERNEL_ID                = ( @2024-01-01/00:00:00 )\n"
    "SCLK_DATA_TYPE_999            = ( 1 )\n"
    "SCLK01_TIME_SYSTEM_999        = ( 1 )\n"
    "SCLK01_N_FIELDS_999           = ( 2 )\n"
    "SCLK01_MODULI_999             = ( 4294967296 65536 )\n"
    "SCLK01_OFFSETS_999            = ( 0 0 )\n"
    "SCLK01_OUTPUT_DELIM_999       = ( 1 )\n"
    "SCLK_PARTITION_START_999      = ( 0.0 )\n"
    "SCLK_PARTITION_END_999        = ( 2.81474976710655E+14 )\n"
    "SCLK01_COEFFICIENTS_999       = ( 0.0  7.0E+8  1.0 )\n"
    "\\begintext\n";

static void write_text_file(const char *path, const char *text) {
    FILE *fp = test_fopen_wb(path);
    CHECK(fp != NULL);
    CHECK(fwrite(text, 1, strlen(text), fp) == strlen(text));
    fclose(fp);
}

/* Write a self-contained NAIF DAF/SPK type 8 file (little-endian IEEE) for
 * Earth (399) around Sun (10) in J2000 (frame 1). */
static void create_synth_spk(const char *path, double phase_offset) {
    const int n = 64;
    const double R = 1.496e8;
    const double omega = 2.0 * 3.14159265358979323846 / (365.25 * 86400.0);
    const double t0 = 7.0e8;
    const double step = 86400.0;
    const double t1 = t0 + (n - 1) * step;

    /* Record 1: file record (1024 B)
     * Record 2: summary record (1024 B) — 2 segments: Earth(399)->Sun(10), Sun(10)->SSB(0)
     * Record 3: name record (1024 B)
     * Records 4..: 2 segments of (n*6 + 4) doubles each */
    const int data_start_rec = 4;
    const int seg_doubles = n * 6 + 4;
    const int total_doubles = seg_doubles * 2;
    const int data_recs = (total_doubles * 8 + 1023) / 1024;
    const int total_recs = 3 + data_recs;
    const int begin1 = (data_start_rec - 1) * 128 + 1;
    const int end1 = begin1 + seg_doubles - 1;
    const int begin2 = end1 + 1;
    const int end2 = begin2 + seg_doubles - 1;
    const int free_addr = end2 + 1;

    unsigned char *buf = (unsigned char *)calloc((size_t)total_recs, 1024);
    CHECK(buf != NULL);

    /* Record 1: DAF file record */
    unsigned char *r1 = buf;
    memset(r1, ' ', 1024);
    memcpy(r1 + 0, "DAF/SPK ", 8);
    int32_t nd = 2, ni = 6;
    memcpy(r1 + 8, &nd, 4);
    memcpy(r1 + 12, &ni, 4);
    memcpy(r1 + 16, "SYNTH", 5);
    int32_t fward = 2, bward = 2, free_a = free_addr;
    memcpy(r1 + 76, &fward, 4);
    memcpy(r1 + 80, &bward, 4);
    memcpy(r1 + 84, &free_a, 4);
    memcpy(r1 + 88, "LTL-IEEE", 8);
    memset(r1 + 96, 0, 1024 - 96);
    memcpy(r1 + 699, "FTPSTR:\r:\n:\r\n:\r\0:\x81:\x10\xce:ENDFTP", 29);

    /* Record 2: summary record (2 summaries, 40 bytes each) */
    unsigned char *r2 = buf + 1024;
    double next_rec = 0.0, prev_rec = 0.0, nsum = 2.0;
    memcpy(r2 + 0, &next_rec, 8);
    memcpy(r2 + 8, &prev_rec, 8);
    memcpy(r2 + 16, &nsum, 8);
    memcpy(r2 + 24, &t0, 8);
    memcpy(r2 + 32, &t1, 8);
    int32_t ic1[6] = {399, 10, 1, 8, begin1, end1};
    memcpy(r2 + 40, ic1, sizeof(ic1));
    memcpy(r2 + 64, &t0, 8);
    memcpy(r2 + 72, &t1, 8);
    int32_t ic2[6] = {10, 0, 1, 8, begin2, end2};
    memcpy(r2 + 80, ic2, sizeof(ic2));

    /* Record 3: name record (40 bytes per name) */
    unsigned char *r3 = buf + 2048;
    memset(r3, ' ', 1024);
    memcpy(r3, "EARTH_SYNTH", 11);
    memcpy(r3 + 40, "SUN_SSB_SYNTH", 13);

    /* Records 4..: SPK type 8 segment 1 (Earth->Sun) & segment 2 (Sun->SSB at origin) */
    double *data1 = (double *)(buf + (size_t)(data_start_rec - 1) * 1024);
    for (int i = 0; i < n; i++) {
        double ang = phase_offset + omega * (i * step);
        data1[i * 6 + 0] =  R * cos(ang);
        data1[i * 6 + 1] =  R * sin(ang);
        data1[i * 6 + 2] =  1.0e6 * sin(2.0 * ang);
        data1[i * 6 + 3] = -R * omega * sin(ang);
        data1[i * 6 + 4] =  R * omega * cos(ang);
        data1[i * 6 + 5] =  2.0e6 * omega * cos(2.0 * ang);
    }
    data1[n * 6 + 0] = t0;
    data1[n * 6 + 1] = step;
    data1[n * 6 + 2] = 3.0;
    data1[n * 6 + 3] = (double)n;

    double *data2 = data1 + seg_doubles;
    data2[n * 6 + 0] = t0;
    data2[n * 6 + 1] = step;
    data2[n * 6 + 2] = 3.0;
    data2[n * 6 + 3] = (double)n;

#ifndef _WIN32
    char tmp_path[600];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE *fp = fopen(tmp_path, "wb");
    CHECK(fp != NULL);
    CHECK(fwrite(buf, 1024, (size_t)total_recs, fp) == (size_t)total_recs);
    CHECK(fclose(fp) == 0);
    CHECK(rename(tmp_path, path) == 0);
#else
    FILE *fp = test_fopen_wb(path);
    CHECK(fp != NULL);
    CHECK(fwrite(buf, 1024, (size_t)total_recs, fp) == (size_t)total_recs);
    CHECK(fclose(fp) == 0);
#endif
    free(buf);
}

typedef struct {
    int tid;
    const SpiceContext *tmpl;
    const double *ets;
    const double *tais;
    const double (*ref_pos_p)[3];
    const double (*ref_states)[6];
    const double *ref_lt_p;
    const double *ref_lt;
    const double (*ref_mats)[3][3];
    const double (*ref_eul)[3];
    const double (*ref_q)[4];
    const double (*ref_geo)[3];
    const double *ref_et;
    const char   *ref_utc;
    const char   *ref_sclk;
    const char   *frame;
    const char   *abcorr;
} WorkerArg;

/* Analytical GF callback: f(et) = sin(2*pi*(et - t0) / period) with known peak at t0 + period/4 */
static const double GF_T0     = 7.0e8 + 86400.0;
static const double GF_PERIOD = 20.0 * 86400.0;

static void gf_sin_cb(SpiceContext *ctx, SpiceDouble et, SpiceDouble *value) {
    (void)ctx;
    *value = sin(2.0 * 3.14159265358979323846 * (et - GF_T0) / GF_PERIOD);
}

static void gf_sin_decr_cb(SpiceContext *ctx,
                           void (*udfuns)(SpiceContext *, SpiceDouble, SpiceDouble *),
                           SpiceDouble et, SpiceBoolean *isdecr) {
    spice_uddc(ctx, udfuns, et, 1.0, isdecr);
}

static void gf_silent_repi(SpiceContext *ctx, SpiceCell *cnfine,
                           ConstSpiceChar *srcpre, ConstSpiceChar *srcsuf) {
    (void)ctx; (void)cnfine; (void)srcpre; (void)srcsuf;
}

static void gf_silent_repu(SpiceContext *ctx, SpiceDouble ivbeg,
                           SpiceDouble ivend, SpiceDouble et) {
    (void)ctx; (void)ivbeg; (void)ivend; (void)et;
}

static void gf_silent_repf(SpiceContext *ctx) {
    (void)ctx;
}

/* Callback used to test uddf short-circuiting on first error (single-threaded regression) */
static int g_uddf_err_calls = 0;
static void gf_failing_cb(SpiceContext *ctx, SpiceDouble et, SpiceDouble *value) {
    (void)et;
    (void)value;
    g_uddf_err_calls++;
    spice_chkin(ctx, "gf_failing_cb");
    spice_setmsg(ctx, "Intentional callback error");
    spice_sigerr(ctx, "SPICE(CALLBACKERROR)");
    spice_chkout(ctx, "gf_failing_cb");
}

/* Callback used to test nested-GF SPICE(RECURSIVECALL) guard (single-threaded regression) */
static void gf_nested_cb(SpiceContext *ctx, SpiceDouble et, SpiceDouble *value) {
    SpiceDouble cbuf[SPICE_CELL_CTRLSZ + 2], rbuf[SPICE_CELL_CTRLSZ + 4];
    SpiceCell c = { SPICE_DP, 0, 2, 0, SPICETRUE, SPICEFALSE, SPICEFALSE,
                    (void *)cbuf, (void *)(cbuf + SPICE_CELL_CTRLSZ) };
    SpiceCell r = { SPICE_DP, 0, 4, 0, SPICETRUE, SPICEFALSE, SPICEFALSE,
                    (void *)rbuf, (void *)(rbuf + SPICE_CELL_CTRLSZ) };
    spice_scard(ctx, 0, &c);
    spice_scard(ctx, 0, &r);
    spice_wninsd(ctx, et, et + 86400.0, &c);
    /* Cloning during an active GF callback must be refused */
    CHECK(spice_ctx_clone(ctx) == NULL);
    spice_gfdist(ctx, "EARTH", "NONE", "SUN", ">", 1.0e8, 0.0, 3600.0, 4, &c, &r);
    *value = 0.0;
}

#ifndef _WIN32
static void dummy_sigint_handler(int sig) {
    (void)sig;
}
#endif

static void *worker_fn(void *arg) {
    WorkerArg *a = (WorkerArg *)arg;
    SpiceContext *ctx = spice_ctx_clone(a->tmpl);
    CHECK(ctx != NULL);

    double (*pos)[3]     = (double (*)[3])malloc(NUM_EPOCHS * sizeof(*pos));
    double (*states)[6]  = (double (*)[6])malloc(NUM_EPOCHS * sizeof(*states));
    double *lt_p         = (double *)malloc(NUM_EPOCHS * sizeof(double));
    double *lt_s         = (double *)malloc(NUM_EPOCHS * sizeof(double));
    double (*mats)[3][3] = (double (*)[3][3])malloc(NUM_EPOCHS * sizeof(*mats));
    double (*eul)[3]     = (double (*)[3])malloc(NUM_EPOCHS * sizeof(*eul));
    double (*q)[4]       = (double (*)[4])malloc(NUM_EPOCHS * sizeof(*q));
    double (*geo)[3]     = (double (*)[3])malloc(NUM_EPOCHS * sizeof(*geo));
    double *et_b         = (double *)malloc(NUM_EPOCHS * sizeof(double));
    char   *utc          = (char *)malloc(NUM_EPOCHS * 32);
    char   *sclk         = (char *)malloc(NUM_EPOCHS * 64);
    CHECK(pos && states && lt_p && lt_s && mats && eul && q && geo && et_b && utc && sclk);

    /* Intentional error on odd threads verifies per-context isolation + clone refusal on pending error */
    if (a->tid & 1) {
        double m[3][3];
        spice_pxform(ctx, "NONEXISTENT_FRAME_XYZ", "J2000", a->ets[0], m);
        CHECK(spice_failed(ctx));
        CHECK(spice_ctx_clone(ctx) == NULL);
        char smsg[64];
        spice_getmsg(ctx, "SHORT", sizeof(smsg), smsg);
        CHECK(strstr(smsg, "UNKNOWNFRAME") != NULL);
        spice_reset(ctx);
        CHECK(!spice_failed(ctx));
    }

    CHECK(spice_unitim_batch(ctx, NUM_EPOCHS, a->tais, "TAI", "ET", et_b) == 0);
    CHECK(spice_spkezp_batch(ctx, 399, NUM_EPOCHS, a->ets, a->frame, a->abcorr, 10, pos, lt_p) == 0);
    CHECK(spice_spkez_batch(ctx, 399, NUM_EPOCHS, a->ets, a->frame, a->abcorr, 10, states, lt_s) == 0);
    CHECK(spice_pxform_batch(ctx, "J2000", a->frame, NUM_EPOCHS, a->ets, mats) == 0);
    CHECK(spice_m2eul_batch(ctx, NUM_EPOCHS, (const double (*)[3][3])mats, 3, 2, 1, eul) == 0);
    CHECK(spice_m2q_batch(ctx, NUM_EPOCHS, (const double (*)[3][3])mats, q) == 0);
    CHECK(spice_recgeo_batch(ctx, NUM_EPOCHS, (const double (*)[3])pos, 6378.14, 0.0033536422844278, geo) == 0);
    CHECK(spice_et2utc_batch(ctx, NUM_EPOCHS, a->ets, "ISOC", 3, 32, utc) == 0);
    CHECK(spice_sce2s_batch(ctx, -999, NUM_EPOCHS, a->ets, 64, sclk) == 0);
    CHECK(!spice_failed(ctx));

    CHECK(memcmp(et_b,   a->ref_et,     NUM_EPOCHS * sizeof(double)) == 0);
    CHECK(memcmp(pos,    a->ref_pos_p,  NUM_EPOCHS * sizeof(*pos)) == 0);
    CHECK(memcmp(lt_p,   a->ref_lt_p,   NUM_EPOCHS * sizeof(double)) == 0);
    CHECK(memcmp(states, a->ref_states, NUM_EPOCHS * sizeof(*states)) == 0);
    CHECK(memcmp(lt_s,   a->ref_lt,     NUM_EPOCHS * sizeof(double)) == 0);
    CHECK(memcmp(mats,   a->ref_mats,   NUM_EPOCHS * sizeof(*mats)) == 0);
    CHECK(memcmp(eul,    a->ref_eul,    NUM_EPOCHS * sizeof(*eul)) == 0);
    CHECK(memcmp(q,      a->ref_q,      NUM_EPOCHS * sizeof(*q)) == 0);
    CHECK(memcmp(geo,    a->ref_geo,    NUM_EPOCHS * sizeof(*geo)) == 0);
    for (int i = 0; i < NUM_EPOCHS; i++) {
        CHECK(strcmp(utc + (size_t)i * 32, a->ref_utc + (size_t)i * 32) == 0);
        CHECK(strcmp(sclk + (size_t)i * 64, a->ref_sclk + (size_t)i * 64) == 0);
    }

    /* Verify NULL lt pointer in batch API */
    CHECK(spice_spkezp_batch(ctx, 399, 8, a->ets, a->frame, a->abcorr, 10, pos, NULL) == 0);
    CHECK(spice_spkez_batch(ctx, 399, 8, a->ets, a->frame, a->abcorr, 10, states, NULL) == 0);

    /* Interleaved full-API scalar checks (spkpos, spkezr, reclat/latrec, recrad/radrec, recsph/sphrec, reccyl/cylrec) */
    for (int i = 0; i < 100; i++) {
        double p[3], sv[6], lt = 0.0, rt[3];
        double r = 0.0, lon = 0.0, lat = 0.0, ra = 0.0, dec = 0.0, colat = 0.0, z = 0.0;
        spice_spkpos(ctx, "EARTH", a->ets[i * 10], a->frame, a->abcorr, "SUN", p, &lt);
        CHECK(!spice_failed(ctx));
        CHECK(memcmp(p, a->ref_pos_p[i * 10], 3 * sizeof(double)) == 0);
        spice_spkezr(ctx, "EARTH", a->ets[i * 10], a->frame, a->abcorr, "SUN", sv, &lt);
        CHECK(!spice_failed(ctx));
        CHECK(memcmp(sv, a->ref_states[i * 10], 6 * sizeof(double)) == 0);

        spice_reclat(ctx, p, &r, &lon, &lat);
        spice_latrec(ctx, r, lon, lat, rt);
        CHECK(spice_vdist(ctx, p, rt) < 1e-6);
        spice_recrad(ctx, p, &r, &ra, &dec);
        spice_radrec(ctx, r, ra, dec, rt);
        CHECK(spice_vdist(ctx, p, rt) < 1e-6);
        spice_recsph(ctx, p, &r, &colat, &lon);
        spice_sphrec(ctx, r, colat, lon, rt);
        CHECK(spice_vdist(ctx, p, rt) < 1e-6);
        spice_reccyl(ctx, p, &r, &lon, &z);
        spice_cylrec(ctx, r, lon, z, rt);
        CHECK(spice_vdist(ctx, p, rt) < 1e-6);
    }

    /* Concurrent GF search using explicit-context user callback (spice_gfuds + spice_uddc) */
    {
        /* Note: NAIF's SPICEDOUBLE_CELL macro uses `static` storage, so multi-threaded callers
         * allocate per-thread SpiceCell buffers on the stack or heap. */
        SpiceDouble cnfine_buf[SPICE_CELL_CTRLSZ + 2];
        SpiceDouble result_buf[SPICE_CELL_CTRLSZ + 16];
        SpiceCell cnfine = { SPICE_DP, 0, 2, 0, SPICETRUE, SPICEFALSE, SPICEFALSE,
                             (void *)cnfine_buf, (void *)(cnfine_buf + SPICE_CELL_CTRLSZ) };
        SpiceCell result = { SPICE_DP, 0, 16, 0, SPICETRUE, SPICEFALSE, SPICEFALSE,
                             (void *)result_buf, (void *)(result_buf + SPICE_CELL_CTRLSZ) };
        spice_scard(ctx, 0, &cnfine);
        spice_scard(ctx, 0, &result);
        spice_wninsd(ctx, GF_T0, GF_T0 + GF_PERIOD, &cnfine);
        spice_gfuds(ctx, gf_sin_cb, gf_sin_decr_cb, "LOCMAX", 0.0, 0.0, 86400.0, 16, &cnfine, &result);
        CHECK(!spice_failed(ctx));
        CHECK(spice_wncard(ctx, &result) == 1);
        double lb = 0.0, rb = 0.0;
        spice_wnfetd(ctx, &result, 0, &lb, &rb);
        CHECK(fabs(lb - (GF_T0 + 0.25 * GF_PERIOD)) < 1.0 && fabs(rb - lb) < 1.0);

        /* Also exercise spice_gfdist and spice_gfevnt (with rpt=SPICETRUE + SIGINT bail refcount) */
        spice_scard(ctx, 0, &cnfine);
        spice_wninsd(ctx, a->ets[0], a->ets[NUM_EPOCHS - 1], &cnfine);
        spice_scard(ctx, 0, &result);
        spice_gfdist(ctx, "EARTH", "NONE", "SUN", ">", 1.49e8, 0.0, 86400.0, 16, &cnfine, &result);
        CHECK(!spice_failed(ctx));
        CHECK(spice_wncard(ctx, &result) >= 1);

        spice_scard(ctx, 0, &result);
        spice_gfsstp(ctx, 86400.0);
        const SpiceChar qpnams[3][32] = {"TARGET", "OBSERVER", "ABCORR"};
        const SpiceChar qcpars[3][32] = {"EARTH", "SUN", "NONE"};
        SpiceDouble qdpars[3] = {0.0, 0.0, 0.0};
        SpiceInt qipars[3] = {0, 0, 0};
        SpiceBoolean qlpars[3] = {SPICEFALSE, SPICEFALSE, SPICEFALSE};
        spice_gfevnt(ctx, spice_gfstep, spice_gfrefn, "DISTANCE", 3, 32, qpnams,
                     qcpars, qdpars, qipars, qlpars, ">", 1.49e8, 1e-6, 0.0,
                     SPICETRUE, gf_silent_repi, gf_silent_repu, gf_silent_repf,
                     16, SPICETRUE, spice_gfbail, &cnfine, &result);
        CHECK(!spice_failed(ctx));
        CHECK(spice_wncard(ctx, &result) >= 1);
    }

    spice_ctx_free(ctx);
    free(pos); free(states); free(lt_p); free(lt_s); free(mats);
    free(eul); free(q); free(geo); free(et_b); free(utc); free(sclk);
    return NULL;
}

static void run_parallel_suite(const SpiceContext *tmpl, const double *ets, const double *tais,
                               const char *frame, const char *abcorr) {
    SpiceContext *ref_ctx = spice_ctx_clone(tmpl);
    CHECK(ref_ctx != NULL);

    double (*ref_pos_p)[3]  = (double (*)[3])malloc(NUM_EPOCHS * sizeof(*ref_pos_p));
    double (*ref_states)[6] = (double (*)[6])malloc(NUM_EPOCHS * sizeof(*ref_states));
    double *ref_lt_p        = (double *)malloc(NUM_EPOCHS * sizeof(double));
    double *ref_lt          = (double *)malloc(NUM_EPOCHS * sizeof(double));
    double (*ref_mats)[3][3]= (double (*)[3][3])malloc(NUM_EPOCHS * sizeof(*ref_mats));
    double (*ref_eul)[3]    = (double (*)[3])malloc(NUM_EPOCHS * sizeof(*ref_eul));
    double (*ref_q)[4]      = (double (*)[4])malloc(NUM_EPOCHS * sizeof(*ref_q));
    double (*ref_geo)[3]    = (double (*)[3])malloc(NUM_EPOCHS * sizeof(*ref_geo));
    double *ref_et          = (double *)malloc(NUM_EPOCHS * sizeof(double));
    char   *ref_utc         = (char *)malloc(NUM_EPOCHS * 32);
    char   *ref_sclk        = (char *)malloc(NUM_EPOCHS * 64);
    CHECK(ref_pos_p && ref_states && ref_lt_p && ref_lt && ref_mats &&
          ref_eul && ref_q && ref_geo && ref_et && ref_utc && ref_sclk);

    for (int i = 0; i < NUM_EPOCHS; i++) {
        ref_et[i] = spice_unitim(ref_ctx, tais[i], "TAI", "ET");
        CHECK(!spice_failed(ref_ctx));
        spice_spkezp(ref_ctx, 399, ets[i], frame, abcorr, 10, ref_pos_p[i], &ref_lt_p[i]);
        if (spice_failed(ref_ctx)) {
            char sm[64], lm[512];
            spice_getmsg(ref_ctx, "SHORT", sizeof(sm), sm);
            spice_getmsg(ref_ctx, "LONG", sizeof(lm), lm);
            fprintf(stderr, "spice_spkezp failed (frame=%s abcorr=%s i=%d): %s: %s\n", frame, abcorr, i, sm, lm);
            abort();
        }
        spice_spkez(ref_ctx, 399, ets[i], frame, abcorr, 10, ref_states[i], &ref_lt[i]);
        spice_pxform(ref_ctx, "J2000", frame, ets[i], ref_mats[i]);
        spice_m2eul(ref_ctx, (const double (*)[3])ref_mats[i], 3, 2, 1,
                    &ref_eul[i][0], &ref_eul[i][1], &ref_eul[i][2]);
        spice_m2q(ref_ctx, (const double (*)[3])ref_mats[i], ref_q[i]);
        spice_recgeo(ref_ctx, ref_pos_p[i], 6378.14, 0.0033536422844278,
                     &ref_geo[i][0], &ref_geo[i][1], &ref_geo[i][2]);
        spice_et2utc(ref_ctx, ets[i], "ISOC", 3, 32, ref_utc + (size_t)i * 32);
        spice_sce2s(ref_ctx, -999, ets[i], 64, ref_sclk + (size_t)i * 64);
        CHECK(!spice_failed(ref_ctx));
    }

    pthread_t th[NUM_THREADS];
    WorkerArg args[NUM_THREADS];
    for (int t = 0; t < NUM_THREADS; t++) {
        args[t].tid        = t;
        args[t].tmpl       = tmpl;
        args[t].ets        = ets;
        args[t].tais       = tais;
        args[t].ref_pos_p  = (const double (*)[3])ref_pos_p;
        args[t].ref_states = (const double (*)[6])ref_states;
        args[t].ref_lt_p   = ref_lt_p;
        args[t].ref_lt     = ref_lt;
        args[t].ref_mats   = (const double (*)[3][3])ref_mats;
        args[t].ref_eul    = (const double (*)[3])ref_eul;
        args[t].ref_q      = (const double (*)[4])ref_q;
        args[t].ref_geo    = (const double (*)[3])ref_geo;
        args[t].ref_et     = ref_et;
        args[t].ref_utc    = ref_utc;
        args[t].ref_sclk   = ref_sclk;
        args[t].frame      = frame;
        args[t].abcorr     = abcorr;
        CHECK(pthread_create(&th[t], NULL, worker_fn, &args[t]) == 0);
    }
    for (int t = 0; t < NUM_THREADS; t++) {
        CHECK(pthread_join(th[t], NULL) == 0);
    }

    spice_ctx_free(ref_ctx);
    free(ref_pos_p); free(ref_states); free(ref_lt_p); free(ref_lt);
    free(ref_mats); free(ref_eul); free(ref_q); free(ref_geo);
    free(ref_et); free(ref_utc); free(ref_sclk);
}

/* Verify a single SpiceContext* can be safely migrated across OS threads under a mutex
 * with zero cloning (the JHV virtual-thread / ReentrantLock usage pattern). */
typedef struct {
    SpiceContext *shared_ctx;
    pthread_mutex_t *mu;
    double et;
    const double *ref_pos;
    int tid;
} SharedCtxArg;

static void *shared_ctx_worker(void *arg) {
    SharedCtxArg *a = (SharedCtxArg *)arg;
    for (int i = 0; i < 64; i++) {
        double p[3], lt = 0.0;
        test_mutex_lock(a->mu);
        spice_spkpos(a->shared_ctx, "EARTH", a->et, "SYNTH_DYN", "NONE", "SUN", p, &lt);
        CHECK(!spice_failed(a->shared_ctx));
        CHECK(memcmp(p, a->ref_pos, 3 * sizeof(double)) == 0);
        if ((i & 15) == 0 && (a->tid & 1)) {
            double bad[3][3];
            spice_pxform(a->shared_ctx, "NO_SUCH_FRAME", "J2000", a->et, bad);
            CHECK(spice_failed(a->shared_ctx));
            spice_reset(a->shared_ctx);
        }
        test_mutex_unlock(a->mu);
    }
    return NULL;
}

static void run_shared_migration_test(const SpiceContext *tmpl, double et) {
    SpiceContext *ctx = spice_ctx_clone(tmpl);
    CHECK(ctx != NULL);
    double ref_pos[3], lt = 0.0;
    spice_spkpos(ctx, "EARTH", et, "SYNTH_DYN", "NONE", "SUN", ref_pos, &lt);
    CHECK(!spice_failed(ctx));

    pthread_mutex_t mu;
    test_mutex_init(&mu);
    pthread_t th[NUM_THREADS];
    SharedCtxArg args[NUM_THREADS];
    for (int t = 0; t < NUM_THREADS; t++) {
        args[t].shared_ctx = ctx;
        args[t].mu = &mu;
        args[t].et = et;
        args[t].ref_pos = ref_pos;
        args[t].tid = t;
        CHECK(pthread_create(&th[t], NULL, shared_ctx_worker, &args[t]) == 0);
    }
    for (int t = 0; t < NUM_THREADS; t++) {
        CHECK(pthread_join(th[t], NULL) == 0);
    }
    test_mutex_destroy(&mu);
    spice_ctx_free(ctx);
}

static void run_regressions(const char *tmp, int pid, const char *lsk, const char *fk,
                            const char *sclk, const char *spk) {
    SpiceContext *ctx = spice_ctx_new();
    CHECK(ctx != NULL);

    /* 1. Toolkit version, math constants, call-stack tracing + trcoff inheritance, per-context cml, NULL ctx handling */
    const char *ver = spice_tkvrsn(ctx, "TOOLKIT");
    CHECK(ver != NULL && strcmp(ver, "CSPICE_N0067") == 0 && !spice_failed(ctx));
    {
        SpiceInt dep = -1;
        char trc[64] = "";
        spice_chkin(ctx, "T1");
        spice_chkin(ctx, "T2");
        spice_trcdep(ctx, &dep);
        CHECK(dep == 2);
        spice_qcktrc(ctx, sizeof(trc), trc);
        CHECK(strcmp(trc, "T1 --> T2") == 0);
        spice_chkout(ctx, "T2");
        spice_chkout(ctx, "T1");
        spice_trcdep(ctx, &dep);
        CHECK(dep == 0);

        SpiceContext *toff = spice_ctx_clone(ctx);
        CHECK(toff != NULL);
        spice_trcoff(toff);
        SpiceContext *toff_clone = spice_ctx_clone(toff);
        CHECK(toff_clone != NULL);
        spice_chkin(toff_clone, "IGNORED");
        spice_trcdep(toff_clone, &dep);
        CHECK(dep == 0);
        spice_ctx_free(toff_clone);
        spice_ctx_free(toff);
    }
    CHECK(fabs(spice_pi(ctx) - 3.14159265358979323846) < 1e-15);
    CHECK(fabs(spice_twopi(ctx) - 2.0 * spice_pi(ctx)) < 1e-15);
    CHECK(fabs(spice_halfpi(ctx) - 0.5 * spice_pi(ctx)) < 1e-15);
    CHECK(fabs(spice_dpr(ctx) * spice_rpd(ctx) - 1.0) < 1e-15);
    CHECK(spice_dpmax(ctx) > 1e300 && spice_dpmin(ctx) < -1e300);
    CHECK(spice_intmax(ctx) == INT32_MAX && spice_intmin(ctx) == INT32_MIN);
    CHECK(spice_failed(NULL) == SPICETRUE);
    CHECK(spice_ctx_clone(NULL) == NULL);
    spice_ctx_free(NULL);

    /* Per-context putcml/getcml isolation */
    {
        char a0[] = "prog", a1[] = "--flag";
        char *argv_in[2] = {a0, a1};
        SpiceInt argc_out = 0;
        SpiceChar **argv_out = NULL;
        spice_putcml(ctx, 2, argv_in);
        CHECK(!spice_failed(ctx));
        SpiceContext *cml_clone = spice_ctx_clone(ctx);
        SpiceContext *cml_fresh = spice_ctx_new();
        CHECK(cml_clone && cml_fresh);
        spice_getcml(cml_clone, &argc_out, &argv_out);
        CHECK(argc_out == 2 && strcmp(argv_out[0], "prog") == 0 && strcmp(argv_out[1], "--flag") == 0);
        argc_out = -1;
        argv_out = NULL;
        spice_getcml(cml_fresh, &argc_out, &argv_out);
        CHECK(spice_failed(cml_fresh));
        spice_reset(cml_fresh);
        /* NULL argv with positive argc must signal SPICE(NULLPOINTER), not crash */
        spice_putcml(cml_fresh, 1, NULL);
        CHECK(spice_failed(cml_fresh));
        spice_reset(cml_fresh);
        spice_ctx_free(cml_clone);
        spice_ctx_free(cml_fresh);
    }

    /* SPICE_CELL_SET_C / SPICE_CELL_GET_C public macros */
    {
        SpiceChar cbuf[SPICE_CELL_CTRLSZ + 2][16];
        SpiceCell ccell = { SPICE_CHR, 16, 2, 0, SPICETRUE, SPICEFALSE, SPICEFALSE,
                            (void *)cbuf, (void *)(cbuf + SPICE_CELL_CTRLSZ) };
        spice_scard(ctx, 0, &ccell);
        SPICE_CELL_SET_C("EARTH", 0, &ccell);
        char got_c[16] = "";
        SPICE_CELL_GET_C(&ccell, 0, sizeof(got_c), got_c);
        CHECK(strcmp(got_c, "EARTH") == 0);
    }

    /* 2. Pool gdpool 0-based indexing & clone isolation */
    double vals[3] = {10.5, 20.5, 30.5};
    spice_pdpool(ctx, "TEST/VALS", 3, vals);
    CHECK(!spice_failed(ctx));
    SpiceContext *clone = spice_ctx_clone(ctx);
    CHECK(clone != NULL);
    double out_vals[3] = {0};
    SpiceInt n = 0;
    SpiceBoolean found = SPICEFALSE;
    spice_gdpool(clone, "TEST/VALS", 1, 2, &n, out_vals, &found);
    CHECK(!spice_failed(clone) && found && n == 2 && out_vals[0] == 20.5 && out_vals[1] == 30.5);
    double mut = 99.0;
    spice_pdpool(clone, "TEST/ONLY_CLONE", 1, &mut);
    CHECK(!spice_failed(clone));
    spice_gdpool(ctx, "TEST/ONLY_CLONE", 0, 1, &n, out_vals, &found);
    CHECK(!spice_failed(ctx) && !found);
    spice_ctx_free(clone);

    /* 3. Load kernels + test time conversions, deltet, str2et, utc2et, sce2s/scs2e, vsep */
    spice_furnsh(ctx, lsk);
    spice_furnsh(ctx, fk);
    spice_furnsh(ctx, sclk);
    spice_furnsh(ctx, spk);
    CHECK(!spice_failed(ctx));

    double et_s = 0.0, et_u = 0.0, delta = 0.0;
    spice_str2et(ctx, "2024-01-01T12:00:00", &et_s);
    spice_utc2et(ctx, "2024-01-01T12:00:00", &et_u);
    CHECK(!spice_failed(ctx) && et_s == et_u);
    spice_deltet(ctx, 7.0e8, "UTC", &delta);
    CHECK(!spice_failed(ctx) && fabs(delta - 69.184) < 0.01);

    char sclk_buf[64] = "";
    double et_rt = 0.0;
    spice_sce2s(ctx, -999, 7.0e8 + 1234.5, sizeof(sclk_buf), sclk_buf);
    spice_scs2e(ctx, -999, sclk_buf, &et_rt);
    CHECK(!spice_failed(ctx) && fabs(et_rt - (7.0e8 + 1234.5)) < 1e-4);

    double vx[3] = {1.0, 0.0, 0.0}, vy[3] = {0.0, 1.0, 0.0};
    double sep = spice_vsep(ctx, vx, vy);
    CHECK(!spice_failed(ctx) && fabs(sep - 1.5707963267948966) < 1e-14);

    /* 4. All 5 UTC formats, leap-second boundary, 5-digit year STRINGTOOSHORT,
     * and clean nonfatal error handling for invalid args / nonfinite epochs / INT32_MIN */
    const double test_et = 7.0e8 + 86400.0;
    const char *fmts[5] = {"C", "D", "J", "ISOC", "ISOD"};
    for (int i = 0; i < 5; i++) {
        char ubuf[64] = "";
        spice_et2utc(ctx, test_et, fmts[i], 3, sizeof(ubuf), ubuf);
        CHECK(!spice_failed(ctx) && strlen(ubuf) > 8);
    }
    double leap_et = 0.0;
    char leap_s[32] = "", leap_b[32] = "";
    spice_utc2et(ctx, "2016-12-31T23:59:60.000", &leap_et);
    spice_et2utc(ctx, leap_et, "ISOC", 3, sizeof(leap_s), leap_s);
    CHECK(!spice_failed(ctx) && strcmp(leap_s, "2016-12-31T23:59:60.000") == 0);
    CHECK(spice_et2utc_batch(ctx, 1, &leap_et, "ISOC", 3, sizeof(leap_b), leap_b) == 0);
    CHECK(strcmp(leap_b, "2016-12-31T23:59:60.000") == 0);

    double far_et = 2.6e11;
    char s24[24], s25[25], smsg[64];
    spice_et2utc(ctx, test_et, "BADFMT", 3, sizeof(s25), s25);
    CHECK(spice_failed(ctx));
    spice_reset(ctx);
    spice_gdpool(ctx, "TEST/VALS", 0, 0, &n, out_vals, &found);
    CHECK(spice_failed(ctx));
    spice_getmsg(ctx, "SHORT", sizeof(smsg), smsg);
    CHECK(strstr(smsg, "BADARRAYSIZE") != NULL);
    spice_reset(ctx);
    CHECK(spice_et2utc_batch(ctx, 1, &far_et, "ISOC", 3, 24, s24) == -1);
    CHECK(spice_failed(ctx));
    spice_getmsg(ctx, "SHORT", sizeof(smsg), smsg);
    CHECK(strstr(smsg, "STRINGTOOSHORT") != NULL);
    spice_reset(ctx);
    CHECK(spice_et2utc_batch(ctx, 1, &far_et, "ISOC", 3, 25, s25) == 0);
    CHECK(strlen(s25) == 24);

    /* Nonfinite and out-of-range calendar epochs must fail cleanly (scalar + batch) */
    const double bad_ets[4] = {(double)NAN, (double)INFINITY, -(double)INFINITY, 1.0e20};
    for (int i = 0; i < 4; i++) {
        double d_out = 0.0, pos_bad[3], st_bad[6], mat_bad[3][3], lt_bad = 0.0;
        char u_bad[64] = "";
        spice_et2utc(ctx, bad_ets[i], "ISOC", 3, sizeof(u_bad), u_bad);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        spice_timout(ctx, bad_ets[i], "YYYY-MM-DDHR:MN:SC", sizeof(u_bad), u_bad);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        double batch_ets[3] = {test_et, bad_ets[i], test_et + 60.0};
        char batch_u[3 * 32];
        CHECK(spice_et2utc_batch(ctx, 3, batch_ets, "ISOC", 3, 32, batch_u) == -1);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        if (i < 3) {
            spice_etcal(ctx, bad_ets[i], sizeof(u_bad), u_bad);
            CHECK(!spice_failed(ctx) && strlen(u_bad) > 0);
            spice_deltet(ctx, bad_ets[i], "UTC", &d_out);
            CHECK(spice_failed(ctx));
            spice_reset(ctx);
            (void)spice_unitim(ctx, bad_ets[i], "TAI", "ET");
            CHECK(spice_failed(ctx));
            spice_reset(ctx);
            spice_spkezp(ctx, 399, bad_ets[i], "J2000", "NONE", 10, pos_bad, &lt_bad);
            CHECK(spice_failed(ctx));
            spice_reset(ctx);
            spice_spkez(ctx, 399, bad_ets[i], "J2000", "NONE", 10, st_bad, &lt_bad);
            CHECK(spice_failed(ctx));
            spice_reset(ctx);
            spice_pxform(ctx, "J2000", "SYNTH_DYN", bad_ets[i], mat_bad);
            CHECK(spice_failed(ctx));
            spice_reset(ctx);
            spice_sce2s(ctx, -999, bad_ets[i], sizeof(u_bad), u_bad);
            CHECK(spice_failed(ctx));
            spice_reset(ctx);
            double batch_out[3];
            CHECK(spice_unitim_batch(ctx, 3, batch_ets, "TAI", "ET", batch_out) == -1 && spice_failed(ctx));
            spice_reset(ctx);
            double batch_pos[3][3];
            CHECK(spice_spkezp_batch(ctx, 399, 3, batch_ets, "J2000", "NONE", 10, batch_pos, NULL) == -1 && spice_failed(ctx));
            spice_reset(ctx);
            double batch_mat[3][3][3];
            CHECK(spice_pxform_batch(ctx, "J2000", "SYNTH_DYN", 3, batch_ets, batch_mat) == -1 && spice_failed(ctx));
            spice_reset(ctx);
            CHECK(spice_sce2s_batch(ctx, -999, 3, batch_ets, 32, batch_u) == -1 && spice_failed(ctx));
            spice_reset(ctx);
        }
    }

    /* Scalar pool start edge cases (negative start treated as 0 per NAIF spec;
     * INT32_MAX rejected cleanly on both clean and pending-error contexts),
     * INT32_MIN spacecraft ID, and ZZHASHI (BODDEF/BODS2C) */
    {
        /* Negative start treated as 0 across gdpool/gipool/gcpool/gnpool */
        SpiceInt ivals[2] = {11, 22}, iout[2] = {0, 0};
        const char cvals[2][16] = {"ALPHA", "BETA"};
        char cout[2][16];
        char kvars[2][32];
        spice_pipool(ctx, "TEST/IVALS", 2, ivals);
        spice_pcpool(ctx, "TEST/CVALS", 2, 16, cvals);
        CHECK(!spice_failed(ctx));

        n = 0; found = SPICEFALSE;
        spice_gdpool(ctx, "TEST/VALS", -1, 2, &n, out_vals, &found);
        CHECK(!spice_failed(ctx) && found && n == 2 && fabs(out_vals[0] - 10.5) < 1e-12 && fabs(out_vals[1] - 20.5) < 1e-12);
        n = 0; found = SPICEFALSE;
        spice_gipool(ctx, "TEST/IVALS", -5, 2, &n, iout, &found);
        CHECK(!spice_failed(ctx) && found && n == 2 && iout[0] == 11 && iout[1] == 22);
        n = 0; found = SPICEFALSE;
        spice_gcpool(ctx, "TEST/CVALS", -2, 2, 16, &n, cout, &found);
        CHECK(!spice_failed(ctx) && found && n == 2 && strcmp(cout[0], "ALPHA") == 0);
        n = 0; found = SPICEFALSE;
        spice_gnpool(ctx, "TEST/*", -3, 2, 32, &n, kvars, &found);
        CHECK(!spice_failed(ctx) && found && n >= 1);

        /* INT32_MAX rejected cleanly on a clean context */
        spice_gdpool(ctx, "TEST/VALS", INT32_MAX, 1, &n, out_vals, &found);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        spice_gipool(ctx, "TEST/IVALS", INT32_MAX, 1, &n, iout, &found);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        spice_gcpool(ctx, "TEST/CVALS", INT32_MAX, 1, 16, &n, cout, &found);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        spice_gnpool(ctx, "TEST/*", INT32_MAX, 1, 32, &n, kvars, &found);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);

        /* INT32_MAX must also return safely (no start+1 signed overflow) when RETURN error is pending */
        spice_sigerr(ctx, "SPICE(TESTPENDING)");
        CHECK(spice_failed(ctx));
        spice_gdpool(ctx, "TEST/VALS", INT32_MAX, 1, &n, out_vals, &found);
        spice_gipool(ctx, "TEST/IVALS", INT32_MAX, 1, &n, iout, &found);
        spice_gcpool(ctx, "TEST/CVALS", INT32_MAX, 1, 16, &n, cout, &found);
        spice_gnpool(ctx, "TEST/*", INT32_MAX, 1, 32, &n, kvars, &found);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);

        char sc_bad[64];
        double sc_dp = 0.0, et_bad = 0.0;
        spice_sce2s(ctx, INT32_MIN, test_et, sizeof(sc_bad), sc_bad);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        spice_sce2c(ctx, INT32_MIN, test_et, &sc_dp);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        spice_scs2e(ctx, INT32_MIN, "1/0000000000:00000", &et_bad);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);
        CHECK(spice_sce2s_batch(ctx, INT32_MIN, 1, &test_et, sizeof(sc_bad), sc_bad) == -1 && spice_failed(ctx));
        spice_reset(ctx);

        SpiceInt bcode = 0;
        SpiceBoolean bfound = SPICEFALSE;
        spice_boddef(ctx, "TEST_INT32_MIN_BODY", INT32_MIN);
        CHECK(!spice_failed(ctx));
        spice_bods2c(ctx, "TEST_INT32_MIN_BODY", &bcode, &bfound);
        CHECK(!spice_failed(ctx) && bfound && bcode == INT32_MIN);
    }

    /* GF workspace overflow, uddf error short-circuit, nested GF RECURSIVECALL,
     * per-context SIGINT acknowledgement, and POSIX sigaction preservation */
    {
        SpiceDouble cbuf[SPICE_CELL_CTRLSZ + 2], rbuf[SPICE_CELL_CTRLSZ + 4];
        SpiceCell c = { SPICE_DP, 0, 2, 0, SPICETRUE, SPICEFALSE, SPICEFALSE,
                        (void *)cbuf, (void *)(cbuf + SPICE_CELL_CTRLSZ) };
        SpiceCell r = { SPICE_DP, 0, 4, 0, SPICETRUE, SPICEFALSE, SPICEFALSE,
                        (void *)rbuf, (void *)(rbuf + SPICE_CELL_CTRLSZ) };
        spice_scard(ctx, 0, &c);
        spice_scard(ctx, 0, &r);
        spice_wninsd(ctx, test_et, test_et + 86400.0, &c);

        /* Overflowing nintvls rejected cleanly */
        spice_gfdist(ctx, "EARTH", "NONE", "SUN", ">", 1.0e8, 0.0, 3600.0, INT32_MAX, &c, &r);
        CHECK(spice_failed(ctx));
        spice_reset(ctx);

        /* uddf stops after first failing callback */
        double deriv = 123.0;
        g_uddf_err_calls = 0;
        spice_uddf(ctx, gf_failing_cb, test_et, 1.0, &deriv);
        CHECK(spice_failed(ctx) && g_uddf_err_calls == 1);
        spice_reset(ctx);
        /* Context remains cloneable after callback error */
        SpiceContext *after_cb = spice_ctx_clone(ctx);
        CHECK(after_cb != NULL);
        spice_ctx_free(after_cb);

        /* Nested GF search raises SPICE(RECURSIVECALL) */
        spice_gfuds(ctx, gf_nested_cb, gf_sin_decr_cb, "LOCMAX", 0.0, 0.0, 3600.0, 4, &c, &r);
        CHECK(spice_failed(ctx));
        spice_getmsg(ctx, "SHORT", sizeof(smsg), smsg);
        CHECK(strstr(smsg, "RECURSIVECALL") != NULL);
        spice_reset(ctx);

        /* Per-context SIGINT acknowledgement via spice_gfinth(NULL, SIGINT) + spice_gfclrh,
         * and fresh clones must not inherit a stale pending SIGINT from the template */
        SpiceContext *ctx_a = spice_ctx_new();
        SpiceContext *ctx_b = spice_ctx_new();
        CHECK(ctx_a && ctx_b);
        CHECK(!spice_gfbail(ctx_a) && !spice_gfbail(ctx_b));
        spice_gfinth(NULL, SIGINT);
        CHECK(spice_gfbail(ctx_a) && spice_gfbail(ctx_b));
        spice_gfclrh(ctx_b);
        CHECK(spice_gfbail(ctx_a) && !spice_gfbail(ctx_b));
        SpiceContext *ctx_after_sig = spice_ctx_clone(ctx_a);
        CHECK(ctx_after_sig != NULL);
        CHECK(!spice_gfbail(ctx_after_sig));
        spice_ctx_free(ctx_after_sig);
        spice_gfclrh(ctx_a);
        CHECK(!spice_gfbail(ctx_a) && !spice_gfbail(ctx_b));
        spice_ctx_free(ctx_a);
        spice_ctx_free(ctx_b);

#ifndef _WIN32
        /* POSIX sigaction mask and flags must be preserved across GF bail search */
        struct sigaction orig_sa, custom_sa, after_sa;
        memset(&custom_sa, 0, sizeof(custom_sa));
        custom_sa.sa_handler = dummy_sigint_handler;
        sigemptyset(&custom_sa.sa_mask);
        sigaddset(&custom_sa.sa_mask, SIGUSR1);
        custom_sa.sa_flags = SA_NODEFER;
        CHECK(sigaction(SIGINT, &custom_sa, &orig_sa) == 0);

        spice_gfsstp(ctx, 3600.0);
        const SpiceChar qpnams[3][32] = {"TARGET", "OBSERVER", "ABCORR"};
        const SpiceChar qcpars[3][32] = {"EARTH", "SUN", "NONE"};
        SpiceDouble qdpars[3] = {0.0, 0.0, 0.0};
        SpiceInt qipars[3] = {0, 0, 0};
        SpiceBoolean qlpars[3] = {SPICEFALSE, SPICEFALSE, SPICEFALSE};
        spice_scard(ctx, 0, &r);
        spice_gfevnt(ctx, spice_gfstep, spice_gfrefn, "DISTANCE", 3, 32, qpnams,
                     qcpars, qdpars, qipars, qlpars, ">", 1.0e8, 1e-6, 0.0,
                     SPICEFALSE, gf_silent_repi, gf_silent_repu, gf_silent_repf,
                     4, SPICETRUE, spice_gfbail, &c, &r);
        CHECK(!spice_failed(ctx));
        CHECK(sigaction(SIGINT, NULL, &after_sa) == 0);
        CHECK(after_sa.sa_handler == dummy_sigint_handler);
        CHECK((after_sa.sa_flags & SA_NODEFER) != 0);
        CHECK(sigismember(&after_sa.sa_mask, SIGUSR1) == 1);
        CHECK(sigaction(SIGINT, &orig_sa, NULL) == 0);
#endif
    }

    /* unitim overflow, first-error ordering in unitim_batch, and nonfinite DELTET constants */
    {
        (void)spice_unitim(ctx, 1.0e308, "JED", "TAI");
        CHECK(spice_failed(ctx));
        spice_reset(ctx);

        double ord_in[2] = {1.0, (double)NAN};
        double ord_out[2] = {0.0, 0.0};
        CHECK(spice_unitim_batch(ctx, 2, ord_in, "BAD", "TAI", ord_out) == -1 && spice_failed(ctx));
        spice_getmsg(ctx, "SHORT", sizeof(smsg), smsg);
        CHECK(strstr(smsg, "BADTIMETYPE") != NULL);
        spice_reset(ctx);

        SpiceContext *nctx = spice_ctx_clone(ctx);
        CHECK(nctx != NULL);
        double nan_val = (double)NAN;
        spice_pdpool(nctx, "DELTET/DELTA_T_A", 1, &nan_val);
        CHECK(!spice_failed(nctx));
        char bad_utc[32] = "";
        spice_et2utc(nctx, 0.0, "ISOC", 3, sizeof(bad_utc), bad_utc);
        CHECK(spice_failed(nctx));
        spice_reset(nctx);
        spice_et2utc(nctx, 0.0, "C", 3, sizeof(bad_utc), bad_utc);
        CHECK(spice_failed(nctx));
        spice_reset(nctx);
        /* Finite extreme DELTET constants overflowing delta must fail cleanly */
        double huge_val = 1.0e308;
        spice_pdpool(nctx, "DELTET/DELTA_T_A", 1, &huge_val);
        spice_pdpool(nctx, "DELTET/K", 1, &huge_val);
        double d_overflow = 0.0;
        spice_deltet(nctx, 1.0e308, "UTC", &d_overflow);
        CHECK(spice_failed(nctx));
        spice_reset(nctx);
        spice_ctx_free(nctx);
    }

    /* Dynamic-frame cache invalidates when pool definition changes */
    {
        double m_before[3][3], m_after[3][3];
        spice_pxform(ctx, "J2000", "SYNTH_DYN", test_et, m_before);
        CHECK(!spice_failed(ctx));
        double new_sec[3] = {0.0, 1.0, 0.0};
        spice_pdpool(ctx, "FRAME_1900001_SEC_VECTOR", 3, new_sec);
        spice_pxform(ctx, "J2000", "SYNTH_DYN", test_et, m_after);
        CHECK(!spice_failed(ctx) && memcmp(m_before, m_after, sizeof(m_before)) != 0);
        double orig_sec[3] = {0.0, 0.0, 1.0};
        spice_pdpool(ctx, "FRAME_1900001_SEC_VECTOR", 3, orig_sec);
        CHECK(!spice_failed(ctx));
    }

    /* 5. Multi-second leap transition matches stock N0067 (2000-01-01T23:59:60.000) */
    char multi_lsk[512];
    snprintf(multi_lsk, sizeof(multi_lsk), "%s/spice_ctx_multilsk_%d.tls", tmp, pid);
    write_text_file(multi_lsk,
        "KPL/LSK\n\\begindata\n"
        "DELTET/DELTA_T_A = 32.184\n"
        "DELTET/K         = 1.657D-3\n"
        "DELTET/EB        = 1.671D-2\n"
        "DELTET/M         = ( 6.239996D0 1.99096871D-7 )\n"
        "DELTET/DELTA_AT  = ( 32, @1999-JAN-1\n"
        "                     34, @2000-JAN-2 )\n"
        "\\begintext\n");
    SpiceContext *mctx = spice_ctx_new();
    CHECK(mctx != NULL);
    spice_furnsh(mctx, multi_lsk);
    CHECK(!spice_failed(mctx));
    double met = 0.0;
    spice_utc2et(mctx, "2000-01-01T23:59:60.000", &met);
    char mutc[32];
    spice_et2utc(mctx, met, "ISOC", 3, sizeof(mutc), mutc);
    CHECK(!spice_failed(mctx) && strcmp(mutc, "2000-01-01T23:59:60.000") == 0);
    spice_ctx_free(mctx);
    unlink(multi_lsk);

    /* 6. Remapping EARTH via spice_boddef invalidates cached body IDs */
    SpiceInt code = 0;
    spice_bods2c(ctx, "EARTH", &code, &found);
    CHECK(!spice_failed(ctx) && found && code == 399);
    spice_boddef(ctx, "EARTH", 301);
    spice_bods2c(ctx, "EARTH", &code, &found);
    CHECK(!spice_failed(ctx) && found && code == 301);

    /* 7. Leading spaces in kernel filenames must not be stripped */
    char spaced[512];
    snprintf(spaced, sizeof(spaced), "%s/ spice_ctx_lead_%d.tls", tmp, pid);
    write_text_file(spaced, SYNTH_LSK);
    SpiceContext *sctx = spice_ctx_new();
    CHECK(sctx != NULL);
    spice_furnsh(sctx, spaced);
    CHECK(!spice_failed(sctx));
    double set = 0.0;
    spice_utc2et(sctx, "2024-01-01T00:00:00", &set);
    CHECK(!spice_failed(sctx));
    spice_ctx_free(sctx);
    unlink(spaced);

#ifdef _WIN32
    /* Exercise Unicode directory + filenames through stdio, mmap, inquire, create, and clone. */
    {
        wchar_t wtmp[512], udir[544], src_lsk[512], src_spk[512];
        wchar_t dst_lsk[600], dst_spk[600], dst_new[600];
        char u_lsk[2048], u_spk[2048], u_new[2048];
        CHECK(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, tmp, -1, wtmp, 512));
        CHECK(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, lsk, -1, src_lsk, 512));
        CHECK(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, spk, -1, src_spk, 512));
        CHECK(swprintf(udir, 544, L"%ls\\spice_ctx_caf\x00e9_\x03b1_%d", wtmp, pid) > 0);
        CHECK(CreateDirectoryW(udir, NULL) || GetLastError() == ERROR_ALREADY_EXISTS);
        CHECK(swprintf(dst_lsk, 600, L"%ls\\lsk caf\x00e9.tls", udir) > 0);
        CHECK(swprintf(dst_spk, 600, L"%ls\\spk \x03b1.bsp", udir) > 0);
        CHECK(swprintf(dst_new, 600, L"%ls\\new \x03b1.bsp", udir) > 0);
        CHECK(CopyFileW(src_lsk, dst_lsk, FALSE));
        CHECK(CopyFileW(src_spk, dst_spk, FALSE));
        (void)DeleteFileW(dst_new);
        CHECK(WideCharToMultiByte(CP_UTF8, 0, dst_lsk, -1, u_lsk, sizeof(u_lsk), NULL, NULL));
        CHECK(WideCharToMultiByte(CP_UTF8, 0, dst_spk, -1, u_spk, sizeof(u_spk), NULL, NULL));
        CHECK(WideCharToMultiByte(CP_UTF8, 0, dst_new, -1, u_new, sizeof(u_new), NULL, NULL));

        SpiceContext *unicode = spice_ctx_new();
        CHECK(unicode != NULL);
        CHECK(spice_exists(unicode, u_lsk) == SPICETRUE);
        CHECK(spice_exists(unicode, u_spk) == SPICETRUE);
        spice_furnsh(unicode, u_lsk);
        spice_furnsh(unicode, u_spk);
        CHECK(!spice_failed(unicode));

        SpiceContext *uclone = spice_ctx_clone(unicode);
        CHECK(uclone != NULL);
        double et, pos[3], lt;
        spice_utc2et(uclone, "2022-03-10T00:00:00", &et);
        CHECK(!spice_failed(uclone));
        spice_spkezp(uclone, 399, et, "J2000", "NONE", 10, pos, &lt);
        CHECK(!spice_failed(uclone) && lt > 0.0);

        SpiceInt nh = 0;
        spice_spkopn(unicode, u_new, "UNICODE_NEW", 0, &nh);
        CHECK(!spice_failed(unicode) && nh != 0);
        spice_dafcls(unicode, nh);
        CHECK(!spice_failed(unicode) && spice_exists(unicode, u_new) == SPICETRUE);

        spice_ctx_free(uclone);
        spice_ctx_free(unicode);
        CHECK(DeleteFileW(dst_new));
        CHECK(DeleteFileW(dst_lsk));
        CHECK(DeleteFileW(dst_spk));
        CHECK(RemoveDirectoryW(udir));
    }
#else
    /* 8. Atomic SPK replacement via rename() keeps existing contexts on old mmap
     *    even when reading a previously uncached record after replacement. */
    {
        char repl_spk[512];
        snprintf(repl_spk, sizeof(repl_spk), "%s/spice_ctx_repl_%d.bsp", tmp, pid);
        create_synth_spk(repl_spk, 0.2);
        SpiceContext *old_ctx = spice_ctx_new();
        CHECK(old_ctx != NULL);
        spice_furnsh(old_ctx, lsk);
        spice_furnsh(old_ctx, repl_spk);
        CHECK(!spice_failed(old_ctx));

        const double et_a = 7.0e8 + 1000.0;
        const double et_b = 7.0e8 + 50.0 * 86400.0; /* distant record, uncached on old_ctx */
        double p_old_a[3], p_old_b_ref[3], p_old_b_after[3], p_new_b[3], lt = 0.0;
        spice_spkezp(old_ctx, 399, et_a, "J2000", "NONE", 10, p_old_a, &lt);
        CHECK(!spice_failed(old_ctx));

        /* Compute reference at et_b on a clone so old_ctx's record buffer stays at et_a */
        SpiceContext *ref_old = spice_ctx_clone(old_ctx);
        CHECK(ref_old != NULL);
        spice_spkezp(ref_old, 399, et_b, "J2000", "NONE", 10, p_old_b_ref, &lt);
        CHECK(!spice_failed(ref_old));
        spice_ctx_free(ref_old);

        create_synth_spk(repl_spk, 1.7);
        SpiceContext *new_ctx = spice_ctx_new();
        CHECK(new_ctx != NULL);
        spice_furnsh(new_ctx, lsk);
        spice_furnsh(new_ctx, repl_spk);
        CHECK(!spice_failed(new_ctx));
        spice_spkezp(old_ctx, 399, et_b, "J2000", "NONE", 10, p_old_b_after, &lt);
        spice_spkezp(new_ctx, 399, et_b, "J2000", "NONE", 10, p_new_b, &lt);
        CHECK(!spice_failed(old_ctx) && !spice_failed(new_ctx));
        CHECK(memcmp(p_old_b_ref, p_old_b_after, sizeof(p_old_b_ref)) == 0);
        CHECK(memcmp(p_old_b_ref, p_new_b, sizeof(p_old_b_ref)) != 0);
        spice_ctx_free(old_ctx);
        spice_ctx_free(new_ctx);
        unlink(repl_spk);
    }
#endif

    /* 8b. Synthetic Type 2 & Type 3 SPK (spkr02_/spkr03_ fast paths, record boundaries,
     * spkpvn non-finite/huge epoch guards) and frinfo_ cache invalidation */
    {
        char spk23[512];
        snprintf(spk23, sizeof(spk23), "%s/spice_ctx_test_t23_%d.bsp", tmp, pid);
        unlink(spk23);

        SpiceContext *wctx = spice_ctx_new();
        CHECK(wctx != NULL);
        SpiceInt h = 0;
        spice_spkopn(wctx, spk23, "SYNTH_T23", 0, &h);
        CHECK(!spice_failed(wctx));

        /* Two 100s Chebyshev records covering [1000, 1200] for body -202 (Type 2) and -203 (Type 3).
         * Linear position: x(t) = 1000 + 2*(t - mid) on each record: c0 = mid, c1 = 2*radius = 100. */
        double c2[2][3][2] = {
            { {1050.0, 100.0}, {2050.0, 50.0}, {3050.0, -50.0} },
            { {1250.0, 100.0}, {2150.0, 50.0}, {2950.0, -50.0} },
        };
        spice_spkw02(wctx, h, -202, 10, "J2000", 1000.0, 1200.0, "SEG_T2", 100.0, 2, 1, &c2[0][0][0], 1000.0);
        CHECK(!spice_failed(wctx));

        double c3[2][6][2] = {
            { {1050.0, 100.0}, {2050.0, 50.0}, {3050.0, -50.0}, {2.0, 0.0}, {1.0, 0.0}, {-1.0, 0.0} },
            { {1250.0, 100.0}, {2150.0, 50.0}, {2950.0, -50.0}, {2.0, 0.0}, {1.0, 0.0}, {-1.0, 0.0} },
        };
        spice_spkw03(wctx, h, -203, 10, "J2000", 1000.0, 1200.0, "SEG_T3", 100.0, 2, 1, &c3[0][0][0], 1000.0);
        CHECK(!spice_failed(wctx));

        /* Coefficients of this Type 2 record double as a one-state Type 5 segment with GM = 0
         * (state, epoch, GM, count), which PROP2B rejects before writing any output. */
        double c5[1][3][3] = {{ {1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {1100.0, 0.0, 1.0} }};
        spice_spkw02(wctx, h, -204, 10, "J2000", 1000.0, 1200.0, "SEG_T5", 200.0, 1, 2, &c5[0][0][0], 1000.0);
        CHECK(!spice_failed(wctx));
        spice_spkcls(wctx, h);
        CHECK(!spice_failed(wctx));
        spice_ctx_free(wctx);

        spice_furnsh(ctx, spk23);
        CHECK(!spice_failed(ctx));

        /* Check start, interior, exact boundary (1100), and exact end (1200, exercises recno clamp) */
        const double t_pts[4] = {1000.0, 1050.0, 1100.0, 1200.0};
        const double exp_x[4] = { 950.0, 1050.0, 1150.0, 1350.0};
        SpiceInt t23_handle = 0;
        SpiceDouble t23_descr[2][5];
        for (int b = 0; b < 2; b++) {
            SpiceInt body = (b == 0) ? -202 : -203;
            for (int k = 0; k < 4; k++) {
                double st[6], lt_v = 0.0;
                spice_spkez(ctx, body, t_pts[k], "J2000", "NONE", 10, st, &lt_v);
                CHECK(!spice_failed(ctx));
                CHECK(fabs(st[0] - exp_x[k]) < 1e-12);
                CHECK(fabs(st[3] - 2.0) < 1e-12);
            }

            /* Direct spkpvn with valid, NaN, and 1e300 epochs (must fail cleanly without UB) */
            SpiceInt sh = 0, ref_id = 0, ctr_id = 0;
            SpiceDouble descr[5], st[6];
            char ident[41];
            SpiceBoolean sfound = SPICEFALSE;
            spice_spksfs(ctx, body, 1050.0, sizeof(ident), &sh, descr, ident, &sfound);
            CHECK(!spice_failed(ctx) && sfound);
            spice_spkpvn(ctx, sh, descr, 1050.0, &ref_id, st, &ctr_id);
            CHECK(!spice_failed(ctx) && ctr_id == 10 && fabs(st[0] - 1050.0) < 1e-12);

            /* Repeat: SPKSFS reuse interval (with a truncated ident) + SPKPVN state reuse */
            {
                SpiceInt sh2 = 0, ref2 = 0, ctr2 = 0;
                SpiceDouble descr2[5], st2[6];
                char ident2[4];
                spice_spksfs(ctx, body, 1050.0, sizeof(ident2), &sh2, descr2, ident2, &sfound);
                CHECK(!spice_failed(ctx) && sfound && sh2 == sh);
                CHECK(memcmp(descr, descr2, sizeof(descr)) == 0 && strcmp(ident2, "SEG") == 0);
                spice_spkpvn(ctx, sh2, descr2, 1050.0, &ref2, st2, &ctr2);
                CHECK(!spice_failed(ctx) && ref2 == ref_id && ctr2 == ctr_id);
                CHECK(memcmp(st, st2, sizeof(st)) == 0);
            }

            spice_spkpvn(ctx, sh, descr, NAN, &ref_id, st, &ctr_id);
            CHECK(spice_failed(ctx));
            spice_reset(ctx);

            spice_spkpvn(ctx, sh, descr, 1.0e300, &ref_id, st, &ctr_id);
            CHECK(spice_failed(ctx));
            spice_reset(ctx);

            t23_handle = sh;
            memcpy(t23_descr[b], descr, sizeof(descr));
        }

        /* ERRACT=IGNORE signals errors without setting FAILED: such an evaluation must not be
         * reused, neither while ignoring errors nor after errors are enabled again. */
        {
            SpiceInt sh = 0, ref_id = 0, ctr_id = 0, ic[6];
            SpiceDouble descr[5], st[6];
            char ident[41], act[8] = "IGNORE", smsg[41];
            SpiceBoolean sfound = SPICEFALSE;
            spice_spksfs(ctx, -204, 1050.0, sizeof(ident), &sh, descr, ident, &sfound);
            CHECK(!spice_failed(ctx) && sfound);
            memcpy(ic, descr + 2, sizeof(ic));
            ic[3] = 5;          /* type */
            ic[4] += 2;         /* skip MID, RADIUS */
            ic[5] = ic[4] + 8;  /* 6 state + epoch + GM + count */
            memcpy(descr + 2, ic, sizeof(ic));

            spice_erract(ctx, "SET", sizeof(act), act);
            for (int k = 0; k < 2; k++) {
                for (int j = 0; j < 6; j++) st[j] = 100.0 + k;
                spice_spkpvn(ctx, sh, descr, 1050.0, &ref_id, st, &ctr_id);
                CHECK(!spice_failed(ctx));
                for (int j = 0; j < 6; j++) CHECK(st[j] == 100.0 + k);
            }
            strcpy(act, "RETURN");
            spice_erract(ctx, "SET", sizeof(act), act);
            spice_spkpvn(ctx, sh, descr, 1050.0, &ref_id, st, &ctr_id);
            CHECK(spice_failed(ctx));
            spice_getmsg(ctx, "SHORT", sizeof(smsg), smsg);
            CHECK(strcmp(smsg, "SPICE(NONPOSITIVEMASS)") == 0);
            spice_reset(ctx);
        }

        spice_unload(ctx, spk23);
        CHECK(!spice_failed(ctx));
        /* States evaluated from a closed file must not be served from the reuse cache.
         * Skipped under ASan/UBSan: stock SPKR02/03 convert the unread record to INTEGER
         * after DAFGDA fails on the closed handle, which UBSan reports. */
#ifdef SPICE_CTX_TEST_ASAN
        (void)t23_handle; (void)t23_descr;
#else
        for (int b = 0; b < 2; b++) {
            SpiceInt ref_id = 0, ctr_id = 0;
            SpiceDouble st[6];
            spice_spkpvn(ctx, t23_handle, t23_descr[b], 1050.0, &ref_id, st, &ctr_id);
            CHECK(spice_failed(ctx));
            spice_reset(ctx);
        }
#endif
        unlink(spk23);

        /* frinfo_ cache invalidation on kernel-pool redefinition */
        SpiceInt fcent = 0, fclss = 0, fclssid = 0;
        SpiceBoolean ffound = SPICEFALSE;
        SpiceInt f1_center = 10, f1_class = 4, f1_clssid = 1990001;
        const char f1_name[1][32] = {"TEST_FRINFO_FRAME"};
        spice_pcpool(ctx, "FRAME_1990001_NAME", 1, 32, f1_name);
        spice_pipool(ctx, "FRAME_1990001_CLASS", 1, &f1_class);
        spice_pipool(ctx, "FRAME_1990001_CLASS_ID", 1, &f1_clssid);
        spice_pipool(ctx, "FRAME_1990001_CENTER", 1, &f1_center);
        CHECK(!spice_failed(ctx));

        spice_frinfo(ctx, 1990001, &fcent, &fclss, &fclssid, &ffound);
        CHECK(!spice_failed(ctx) && ffound && fcent == 10 && fclss == 4 && fclssid == 1990001);
        /* Second call hits frinfo_ cache */
        spice_frinfo(ctx, 1990001, &fcent, &fclss, &fclssid, &ffound);
        CHECK(!spice_failed(ctx) && ffound && fcent == 10);
        /* Update center in kernel pool -> cache must invalidate */
        f1_center = 399;
        spice_pipool(ctx, "FRAME_1990001_CENTER", 1, &f1_center);
        CHECK(!spice_failed(ctx));
        spice_frinfo(ctx, 1990001, &fcent, &fclss, &fclssid, &ffound);
        CHECK(!spice_failed(ctx) && ffound && fcent == 399 && fclss == 4);

        /* tkfram_ cache hit and invalidation on kernel-pool redefinition */
        {
            const char tk_rel[1][32] = {"J2000"};
            const char tk_spec[1][32] = {"ANGLES"};
            const char tk_units[1][32] = {"DEGREES"};
            SpiceInt tk_axes[3] = {3, 2, 1};
            SpiceDouble tk_ang1[3] = {0.0, 0.0, 180.0};
            SpiceDouble tk_ang2[3] = {0.0, 0.0, 90.0};
            SpiceInt tk_id = 1990001;
            spice_pipool(ctx, "FRAME_TEST_FRINFO_FRAME", 1, &tk_id);
            spice_pcpool(ctx, "TKFRAME_1990001_RELATIVE", 1, 32, tk_rel);
            spice_pcpool(ctx, "TKFRAME_1990001_SPEC", 1, 32, tk_spec);
            spice_pcpool(ctx, "TKFRAME_1990001_UNITS", 1, 32, tk_units);
            spice_pipool(ctx, "TKFRAME_1990001_AXES", 3, tk_axes);
            spice_pdpool(ctx, "TKFRAME_1990001_ANGLES", 3, tk_ang1);
            CHECK(!spice_failed(ctx));

            SpiceDouble m1[3][3], m2[3][3], m3[3][3];
            spice_pxform(ctx, "TEST_FRINFO_FRAME", "J2000", test_et, m1);
            CHECK(!spice_failed(ctx));
            CHECK(fabs(m1[0][0] - 1.0) < 1e-14 && fabs(m1[1][1] + 1.0) < 1e-14 && fabs(m1[2][2] + 1.0) < 1e-14);
            /* Second call hits tkfram_ cache */
            spice_pxform(ctx, "TEST_FRINFO_FRAME", "J2000", test_et + 100.0, m2);
            CHECK(!spice_failed(ctx));
            CHECK(memcmp(m1, m2, sizeof(m1)) == 0);
            /* Update angle in pool -> tkfram_ cache must invalidate */
            spice_pdpool(ctx, "TKFRAME_1990001_ANGLES", 3, tk_ang2);
            CHECK(!spice_failed(ctx));
            spice_pxform(ctx, "TEST_FRINFO_FRAME", "J2000", test_et, m3);
            CHECK(!spice_failed(ctx));
            CHECK(fabs(m3[0][0] - 1.0) < 1e-14 && fabs(m3[1][1]) < 1e-14 && fabs(fabs(m3[1][2]) - 1.0) < 1e-14);
        }

        /* Constant/frozen dynamic frame + fixed-pole text-PCK Z-axis memoization & invalidation */
        {
            const char *pck_dyn_lines[] = {
                "FRAME_SYNTH_FIXED_PCK       = 1990010",
                "FRAME_1990010_NAME          = 'SYNTH_FIXED_PCK'",
                "FRAME_1990010_CLASS         = 2",
                "FRAME_1990010_CLASS_ID      = 1990010",
                "FRAME_1990010_CENTER        = 10",
                "BODY1990010_POLE_RA         = ( 286.13 0.0 0.0 )",
                "BODY1990010_POLE_DEC        = (  63.87 0.0 0.0 )",
                "BODY1990010_PM              = (  84.176 14.18440 0.0 )",
                "FRAME_SYNTH_CONST_DYN       = 1990011",
                "FRAME_1990011_NAME          = 'SYNTH_CONST_DYN'",
                "FRAME_1990011_CLASS         = 5",
                "FRAME_1990011_CLASS_ID      = 1990011",
                "FRAME_1990011_CENTER        = 10",
                "FRAME_1990011_RELATIVE      = 'J2000'",
                "FRAME_1990011_DEF_STYLE     = 'PARAMETERIZED'",
                "FRAME_1990011_FAMILY        = 'TWO-VECTOR'",
                "FRAME_1990011_PRI_AXIS      = 'Z'",
                "FRAME_1990011_PRI_VECTOR_DEF= 'CONSTANT'",
                "FRAME_1990011_PRI_FRAME     = 'SYNTH_FIXED_PCK'",
                "FRAME_1990011_PRI_SPEC      = 'RECTANGULAR'",
                "FRAME_1990011_PRI_VECTOR    = ( 0, 0, 1 )",
                "FRAME_1990011_SEC_AXIS      = 'Y'",
                "FRAME_1990011_SEC_VECTOR_DEF= 'CONSTANT'",
                "FRAME_1990011_SEC_FRAME     = 'ECLIPJ2000'",
                "FRAME_1990011_SEC_SPEC      = 'RECTANGULAR'",
                "FRAME_1990011_SEC_VECTOR    = ( 0, 0, 1 )",
                "FRAME_SYNTH_VEL_DYN         = 1990012",
                "FRAME_1990012_NAME          = 'SYNTH_VEL_DYN'",
                "FRAME_1990012_CLASS         = 5",
                "FRAME_1990012_CLASS_ID      = 1990012",
                "FRAME_1990012_CENTER        = 399",
                "FRAME_1990012_RELATIVE      = 'J2000'",
                "FRAME_1990012_DEF_STYLE     = 'PARAMETERIZED'",
                "FRAME_1990012_FAMILY        = 'TWO-VECTOR'",
                "FRAME_1990012_PRI_AXIS      = 'X'",
                "FRAME_1990012_PRI_VECTOR_DEF= 'OBSERVER_TARGET_POSITION'",
                "FRAME_1990012_PRI_OBSERVER  = 10",
                "FRAME_1990012_PRI_TARGET    = 399",
                "FRAME_1990012_PRI_ABCORR    = 'NONE'",
                "FRAME_1990012_SEC_AXIS      = 'Y'",
                "FRAME_1990012_SEC_VECTOR_DEF= 'OBSERVER_TARGET_VELOCITY'",
                "FRAME_1990012_SEC_OBSERVER  = 10",
                "FRAME_1990012_SEC_TARGET    = 399",
                "FRAME_1990012_SEC_ABCORR    = 'NONE'",
                "FRAME_1990012_SEC_FRAME     = 'J2000'",
            };
            char kbuf[45][80];
            memset(kbuf, ' ', sizeof(kbuf));
            for (int li = 0; li < 45; li++) {
                size_t len = strlen(pck_dyn_lines[li]);
                memcpy(kbuf[li], pck_dyn_lines[li], len);
                kbuf[li][len] = '\0';
            }
            spice_lmpool(ctx, kbuf, 80, 45);
            CHECK(!spice_failed(ctx));

            SpiceDouble c1[3][3], c2[3][3], c3[3][3];
            SpiceDouble sx1[6][6], sx2[6][6];
            spice_pxform(ctx, "J2000", "SYNTH_CONST_DYN", test_et, c1);
            spice_pxform(ctx, "J2000", "SYNTH_CONST_DYN", test_et + 86400.0, c2);
            spice_sxform(ctx, "J2000", "SYNTH_CONST_DYN", test_et, sx1);
            spice_sxform(ctx, "J2000", "SYNTH_CONST_DYN", test_et + 86400.0, sx2);
            CHECK(!spice_failed(ctx));
            CHECK(memcmp(c1, c2, sizeof(c1)) == 0);
            CHECK(memcmp(sx1, sx2, sizeof(sx1)) == 0);

            /* Mutate PCK pole RA -> constant frame cache must invalidate */
            SpiceDouble new_ra[3] = {200.0, 0.0, 0.0};
            spice_pdpool(ctx, "BODY1990010_POLE_RA", 3, new_ra);
            CHECK(!spice_failed(ctx));
            spice_pxform(ctx, "J2000", "SYNTH_CONST_DYN", test_et, c3);
            CHECK(!spice_failed(ctx));
            CHECK(fabs(c3[2][0] - c1[2][0]) > 0.1);

            /* Velocity dynamic frame: both pxform and sxform succeed across epochs */
            SpiceDouble vm1[3][3], vm2[3][3], vsx[6][6];
            spice_pxform(ctx, "J2000", "SYNTH_VEL_DYN", test_et, vm1);
            spice_pxform(ctx, "J2000", "SYNTH_VEL_DYN", test_et + 86400.0, vm2);
            spice_sxform(ctx, "J2000", "SYNTH_VEL_DYN", test_et, vsx);
            CHECK(!spice_failed(ctx));
            /* Rotating orbital frame changes orientation over 1 day */
            CHECK(fabs(vm1[0][0] - vm2[0][0]) + fabs(vm1[0][1] - vm2[0][1]) > 1e-3);
            /* Top-left 3x3 of sxform matches pxform */
            for (int r = 0; r < 3; r++) {
                for (int col = 0; col < 3; col++) {
                    CHECK(fabs(vsx[r][col] - vm1[r][col]) < 1e-14);
                }
            }

            /* Non-finite ET must not hit cached non-frozen constant matrix */
            {
                SpiceDouble nan_m[3][3], nan_sx[6][6];
                memset(nan_m, 0, sizeof(nan_m));
                memset(nan_sx, 0, sizeof(nan_sx));
                spice_pxform(ctx, "J2000", "SYNTH_CONST_DYN", (SpiceDouble)NAN, nan_m);
                if (spice_failed(ctx)) {
                    spice_reset(ctx);
                } else {
                    CHECK(!isfinite(nan_m[0][0]));
                }
                spice_sxform(ctx, "J2000", "SYNTH_CONST_DYN", (SpiceDouble)NAN, nan_sx);
                if (spice_failed(ctx)) {
                    spice_reset(ctx);
                } else {
                    CHECK(!isfinite(nan_sx[0][0]));
                }
            }

            /* Identical primary/secondary axes must fail cleanly via twovec/zztwovxf */
            {
                const char *bad_axis_lines[] = {
                    "FRAME_SYNTH_BADAXIS_DYN       = 1990013",
                    "FRAME_1990013_NAME            = 'SYNTH_BADAXIS_DYN'",
                    "FRAME_1990013_CLASS           = 5",
                    "FRAME_1990013_CLASS_ID        = 1990013",
                    "FRAME_1990013_CENTER          = 10",
                    "FRAME_1990013_RELATIVE        = 'J2000'",
                    "FRAME_1990013_DEF_STYLE       = 'PARAMETERIZED'",
                    "FRAME_1990013_FAMILY          = 'TWO-VECTOR'",
                    "FRAME_1990013_PRI_AXIS        = 'X'",
                    "FRAME_1990013_PRI_VECTOR_DEF  = 'CONSTANT'",
                    "FRAME_1990013_PRI_FRAME       = 'J2000'",
                    "FRAME_1990013_PRI_SPEC        = 'RECTANGULAR'",
                    "FRAME_1990013_PRI_VECTOR      = ( 1, 0, 0 )",
                    "FRAME_1990013_SEC_AXIS        = 'X'",
                    "FRAME_1990013_SEC_VECTOR_DEF  = 'CONSTANT'",
                    "FRAME_1990013_SEC_FRAME       = 'J2000'",
                    "FRAME_1990013_SEC_SPEC        = 'RECTANGULAR'",
                    "FRAME_1990013_SEC_VECTOR      = ( 0, 1, 0 )",
                };
                char bbuf[18][80];
                memset(bbuf, ' ', sizeof(bbuf));
                for (int li = 0; li < 18; li++) {
                    size_t len = strlen(bad_axis_lines[li]);
                    memcpy(bbuf[li], bad_axis_lines[li], len);
                    bbuf[li][len] = '\0';
                }
                spice_lmpool(ctx, bbuf, 80, 18);
                CHECK(!spice_failed(ctx));

                SpiceDouble bm[3][3], bsx[6][6];
                char smsg[64];
                spice_pxform(ctx, "J2000", "SYNTH_BADAXIS_DYN", test_et, bm);
                CHECK(spice_failed(ctx));
                spice_getmsg(ctx, "SHORT", sizeof(smsg), smsg);
                CHECK(strcmp(smsg, "SPICE(UNDEFINEDFRAME)") == 0);
                spice_reset(ctx);

                spice_sxform(ctx, "J2000", "SYNTH_BADAXIS_DYN", test_et, bsx);
                CHECK(spice_failed(ctx));
                spice_getmsg(ctx, "SHORT", sizeof(smsg), smsg);
                CHECK(strcmp(smsg, "SPICE(UNDEFINEDFRAME)") == 0);
                spice_reset(ctx);
            }

            /* Nested class-5 constant-vector cache must be bit-for-bit identical
             * regardless of whether pxform or sxform warms the cache first. */
            {
                const char *nested_lines[] = {
                    "FRAME_SYNTH_NESTED_DYN        = 1990014",
                    "FRAME_1990014_NAME            = 'SYNTH_NESTED_DYN'",
                    "FRAME_1990014_CLASS           = 5",
                    "FRAME_1990014_CLASS_ID        = 1990014",
                    "FRAME_1990014_CENTER          = 10",
                    "FRAME_1990014_RELATIVE        = 'J2000'",
                    "FRAME_1990014_DEF_STYLE       = 'PARAMETERIZED'",
                    "FRAME_1990014_FAMILY          = 'TWO-VECTOR'",
                    "FRAME_1990014_PRI_AXIS        = 'X'",
                    "FRAME_1990014_PRI_VECTOR_DEF  = 'OBSERVER_TARGET_POSITION'",
                    "FRAME_1990014_PRI_OBSERVER    = 10",
                    "FRAME_1990014_PRI_TARGET      = 399",
                    "FRAME_1990014_PRI_ABCORR      = 'NONE'",
                    "FRAME_1990014_SEC_AXIS        = 'Z'",
                    "FRAME_1990014_SEC_VECTOR_DEF  = 'CONSTANT'",
                    "FRAME_1990014_SEC_FRAME       = 'SYNTH_CONST_DYN'",
                    "FRAME_1990014_SEC_SPEC        = 'RECTANGULAR'",
                    "FRAME_1990014_SEC_VECTOR      = ( 0.3, -0.4, 0.8 )",
                };
                char nbuf[18][80];
                memset(nbuf, ' ', sizeof(nbuf));
                for (int li = 0; li < 18; li++) {
                    size_t len = strlen(nested_lines[li]);
                    memcpy(nbuf[li], nested_lines[li], len);
                    nbuf[li][len] = '\0';
                }
                spice_lmpool(ctx, nbuf, 80, 18);
                CHECK(!spice_failed(ctx));

                SpiceContext *ca = spice_ctx_clone(ctx);
                SpiceContext *cb = spice_ctx_clone(ctx);
                CHECK(ca != NULL && cb != NULL);

                SpiceDouble px_a[3][3], px_b[3][3];
                SpiceDouble sx_a[6][6], sx_b[6][6];
                /* Context A: warm via pxform first, then sxform */
                spice_pxform(ca, "J2000", "SYNTH_NESTED_DYN", test_et, px_a);
                spice_sxform(ca, "J2000", "SYNTH_NESTED_DYN", test_et, sx_a);
                /* Context B: warm via sxform first, then pxform */
                spice_sxform(cb, "J2000", "SYNTH_NESTED_DYN", test_et, sx_b);
                spice_pxform(cb, "J2000", "SYNTH_NESTED_DYN", test_et, px_b);
                CHECK(!spice_failed(ca) && !spice_failed(cb));
                CHECK(memcmp(px_a, px_b, sizeof(px_a)) == 0);
                CHECK(memcmp(sx_a, sx_b, sizeof(sx_a)) == 0);

                /* Second epoch (cached hit on both paths) must also match bit-for-bit */
                spice_pxform(ca, "J2000", "SYNTH_NESTED_DYN", test_et + 7200.0, px_a);
                spice_sxform(ca, "J2000", "SYNTH_NESTED_DYN", test_et + 7200.0, sx_a);
                spice_sxform(cb, "J2000", "SYNTH_NESTED_DYN", test_et + 7200.0, sx_b);
                spice_pxform(cb, "J2000", "SYNTH_NESTED_DYN", test_et + 7200.0, px_b);
                CHECK(!spice_failed(ca) && !spice_failed(cb));
                CHECK(memcmp(px_a, px_b, sizeof(px_a)) == 0);
                CHECK(memcmp(sx_a, sx_b, sizeof(sx_a)) == 0);

                spice_ctx_free(ca);
                spice_ctx_free(cb);
            }
        }

        /* Multi-handle RO-DAF cache lookup and unpin regression */
        {
            char spk2[512];
            snprintf(spk2, sizeof(spk2), "%s/spice_ctx_daf2_%d.bsp", tmp, pid);
            create_synth_spk(spk2, 0.5);
            SpiceInt h1 = 0, h2 = 0;
            spice_dafopr(ctx, spk, &h1);
            spice_dafopr(ctx, spk2, &h2);
            CHECK(!spice_failed(ctx) && h1 != 0 && h2 != 0 && h1 != h2);
            SpiceDouble d1[4], d2[4], d1b[4];
            spice_dafgda(ctx, h1, 129, 132, d1);
            spice_dafgda(ctx, h2, 129, 132, d2);
            spice_dafgda(ctx, h1, 129, 132, d1b);
            CHECK(!spice_failed(ctx));
            CHECK(memcmp(d1, d1b, sizeof(d1)) == 0);
            spice_dafcls(ctx, h2);
            spice_dafcls(ctx, h1);
            CHECK(!spice_failed(ctx));
            (void)unlink(spk2);
        }

        /* CK Type 3 + ckmeta/zzsclk + SCLK multi-partition regression:
         * >250-record multi-interval Type 3 CK crossing 100/200 directory
         * boundaries, gaps, tolerances, avflag=0/1 segments, and POOL invalidation. */
        {
            char sclk2[512], fk_ck[512], ck_path[512];
            snprintf(sclk2,   sizeof(sclk2),   "%s/spice_ctx_sclk2_%d.tsc", tmp, pid);
            snprintf(fk_ck,   sizeof(fk_ck),   "%s/spice_ctx_ckfk_%d.tf",   tmp, pid);
            snprintf(ck_path, sizeof(ck_path), "%s/spice_ctx_ck3_%d.bc",    tmp, pid);

            write_text_file(sclk2,
                "KPL/SCLK\n\\begindata\n"
                "SCLK_KERNEL_ID                = ( @2024-01-01/00:00:00 )\n"
                "SCLK_DATA_TYPE_998            = ( 1 )\n"
                "SCLK01_TIME_SYSTEM_998        = ( 2 )\n"
                "SCLK01_N_FIELDS_998           = ( 2 )\n"
                "SCLK01_MODULI_998             = ( 1000000 1000 )\n"
                "SCLK01_OFFSETS_998            = ( 5 10 )\n"
                "SCLK01_OUTPUT_DELIM_998       = ( 2 )\n"
                "SCLK_PARTITION_START_998      = ( 0.0, 1000.0 )\n"
                "SCLK_PARTITION_END_998        = ( 1000000.0, 5000000.0 )\n"
                "SCLK01_COEFFICIENTS_998       = ( 0.0        7.0E+8  1.0\n"
                "                                  1000000.0  7.00001E+8 1.0001 )\n"
                "\\begintext\n");
            write_text_file(fk_ck,
                "KPL/FK\n\\begindata\n"
                "FRAME_SYNTH_CK3_FRM           = -998000\n"
                "FRAME_-998000_NAME            = 'SYNTH_CK3_FRM'\n"
                "FRAME_-998000_CLASS           = 3\n"
                "FRAME_-998000_CLASS_ID        = -998000\n"
                "FRAME_-998000_CENTER          = -998\n"
                "CK_-998000_SCLK               = -998\n"
                "CK_-998000_SPK                = -998\n"
                "\\begintext\n");

            /* Build a 250-record Type 3 CK with 3 intervals:
             *   interval 0: records 0..119   (ticks 1000..120000, step 1000; crosses rec #100 dir boundary)
             *   gap:        120000 .. 130000 (10000 ticks)
             *   interval 1: records 120..219 (ticks 130000..229000, step 1000; crosses rec #200 dir boundary)
             *   gap:        229000 .. 240000 (11000 ticks)
             *   interval 2: records 220..249 (ticks 240000..269000, step 1000)
             * Plus a second segment for inst -998001 with avflag = FALSE. */
            enum { NREC = 250 };
            SpiceDouble sclkdp[NREC];
            SpiceDouble quats[NREC][4];
            SpiceDouble avvs[NREC][3];
            for (int r = 0; r < NREC; r++) {
                double tick;
                if (r < 120) tick = 1000.0 + (double)r * 1000.0;
                else if (r < 220) tick = 130000.0 + (double)(r - 120) * 1000.0;
                else tick = 240000.0 + (double)(r - 220) * 1000.0;
                sclkdp[r] = tick;
                double half = 0.005 * (double)r;
                quats[r][0] = cos(half);
                quats[r][1] = 0.0;
                quats[r][2] = 0.0;
                quats[r][3] = sin(half);
                avvs[r][0] = 0.0;
                avvs[r][1] = 0.0;
                avvs[r][2] = 0.01;
            }
            SpiceDouble starts[3] = { sclkdp[0], sclkdp[120], sclkdp[220] };
            SpiceInt ckh = 0;
            SpiceContext *ckw = spice_ctx_new();
            CHECK(ckw != NULL);
            spice_ckopn(ckw, ck_path, "SYNTH_CK3", 0, &ckh);
            CHECK(!spice_failed(ckw));
            spice_ckw03(ckw, ckh, sclkdp[0], sclkdp[NREC - 1], -998000, "J2000",
                        SPICETRUE, "SEG_AV", NREC, sclkdp, quats, avvs, 3, starts);
            CHECK(!spice_failed(ckw));
            spice_ckw03(ckw, ckh, sclkdp[0], sclkdp[NREC - 1], -998001, "J2000",
                        SPICEFALSE, "SEG_NOAV", NREC, sclkdp, quats, avvs, 3, starts);
            CHECK(!spice_failed(ckw));
            spice_ckcls(ckw, ckh);
            CHECK(!spice_failed(ckw));
            spice_ctx_free(ckw);

            SpiceContext *sctx = spice_ctx_new();
            CHECK(sctx != NULL);
            spice_furnsh(sctx, lsk);
            spice_furnsh(sctx, sclk);
            spice_furnsh(sctx, sclk2);
            spice_furnsh(sctx, fk_ck);
            spice_furnsh(sctx, ck_path);
            CHECK(!spice_failed(sctx));

            /* SCLK TDT multi-partition + batch vs scalar exact match */
            double s_ets[6] = {
                7.0e8 + 5.0,
                7.0e8 + 250.5,
                7.0e8 + 999.0,
                7.0e8 + 1005.0,  /* crosses into partition 2 and coeff record 2 */
                7.0e8 + 1500.25,
                7.0e8 + 2500.75
            };
            char b_out[6][32];
            CHECK(spice_sce2s_batch(sctx, -998, 6, s_ets, 32, (char *)b_out) == 0);
            CHECK(!spice_failed(sctx));
            for (int i = 0; i < 6; i++) {
                char s_one[32], d_one[32];
                double t_c = 0.0, t_d = 0.0;
                spice_sce2s(sctx, -998, s_ets[i], sizeof(s_one), s_one);
                spice_sce2c(sctx, -998, s_ets[i], &t_c);
                spice_sce2t(sctx, -998, s_ets[i], &t_d);
                spice_scdecd(sctx, -998, t_d, sizeof(d_one), d_one);
                CHECK(!spice_failed(sctx));
                CHECK(strcmp(b_out[i], s_one) == 0);
                CHECK(strcmp(d_one, s_one) == 0);
                CHECK(fabs(t_c - t_d) <= 0.5000001);
            }
            /* Partition 2 string starts with "2/" */
            CHECK(strncmp(b_out[0], "1/", 2) == 0);
            CHECK(strncmp(b_out[4], "2/", 2) == 0);

            /* Short output buffer + out-of-range error delegation */
            char tiny[4];
            CHECK(spice_sce2s_batch(sctx, -998, 1, s_ets, sizeof(tiny), tiny) == -1 && spice_failed(sctx));
            spice_reset(sctx);
            double bad_t = 0.0;
            spice_sce2c(sctx, -998, 6.0e8, &bad_t);
            CHECK(spice_failed(sctx));
            spice_reset(sctx);

            /* CK Type 3 directory boundaries (rec #99/#100/#199/#200), gaps, tolerances, avflag */
            double probes[] = {
                sclkdp[0] - 50.0,     /* before start */
                sclkdp[0],            /* exact start */
                sclkdp[99],           /* exact 100th record (dir boundary 1) */
                sclkdp[99] + 250.0,   /* between 100th and 101st */
                sclkdp[100],          /* first record of group 2 */
                sclkdp[199],          /* exact 200th record (dir boundary 2) */
                sclkdp[199] + 500.0,  /* between 200th and 201st */
                120000.0 + 300.0,     /* gap, closer to left */
                125000.0,             /* gap, exact midpoint (tie -> right) */
                130000.0 - 300.0,     /* gap, closer to right */
                sclkdp[NREC - 1],     /* exact end */
                sclkdp[NREC - 1] + 50.0 /* after end */
            };
            for (size_t pi = 0; pi < sizeof(probes) / sizeof(probes[0]); pi++) {
                double cm[3][3], cm_av[3][3], av[3], clkout = 0.0, clkout_av = 0.0;
                SpiceBoolean f0 = SPICEFALSE, f_av = SPICEFALSE;
                spice_ckgp(sctx, -998000, probes[pi], 400.0, "J2000", cm, &clkout, &f0);
                spice_ckgpav(sctx, -998000, probes[pi], 400.0, "J2000", cm_av, av, &clkout_av, &f_av);
                CHECK(!spice_failed(sctx) && f0 == f_av);
                if (pi == 8) {
                    /* Gap midpoint: tol 400 misses, tol 5000 hits right boundary (130000) */
                    CHECK(!f0);
                    spice_ckgp(sctx, -998000, probes[pi], 5000.0, "J2000", cm, &clkout, &f0);
                    CHECK(!spice_failed(sctx) && f0 && clkout == 130000.0);
                } else if (pi == 7) {
                    CHECK(f0 && clkout == 120000.0);
                } else if (pi == 9) {
                    CHECK(f0 && clkout == 130000.0);
                } else {
                    CHECK(f0);
                    CHECK(memcmp(cm, cm_av, sizeof(cm)) == 0);
                    CHECK(clkout == clkout_av);
                }
            }
            /* avflag=FALSE segment: ckgp succeeds, ckgpav returns not found */
            {
                double cm[3][3], av[3], co = 0.0;
                SpiceBoolean f_noav = SPICEFALSE, f_needav = SPICETRUE;
                spice_ckgp(sctx, -998001, sclkdp[50], 0.0, "J2000", cm, &co, &f_noav);
                spice_ckgpav(sctx, -998001, sclkdp[50], 0.0, "J2000", cm, av, &co, &f_needav);
                CHECK(!spice_failed(sctx) && f_noav && !f_needav);
            }

            /* CK frame pxform (exercises ckmeta + zzsclk + ckr03) + clone + POOL invalidation */
            double ck_et = 7.0e8 + 50.0;
            double m_ck1[3][3], m_ck2[3][3], m_ck_clone[3][3];
            spice_pxform(sctx, "J2000", "SYNTH_CK3_FRM", ck_et, m_ck1);
            CHECK(!spice_failed(sctx));
            SpiceContext *sclone = spice_ctx_clone(sctx);
            CHECK(sclone != NULL);
            spice_pxform(sclone, "J2000", "SYNTH_CK3_FRM", ck_et, m_ck_clone);
            CHECK(!spice_failed(sclone) && memcmp(m_ck1, m_ck_clone, sizeof(m_ck1)) == 0);

            /* Mutating SCLK coefficients updates sctx without affecting sclone */
            double new_coeffs[6] = { 0.0, 7.0e8 - 10.0, 1.0, 1000000.0, 7.00001e8 - 10.0, 1.0001 };
            spice_pdpool(sctx, "SCLK01_COEFFICIENTS_998", 6, new_coeffs);
            CHECK(!spice_failed(sctx));
            spice_pxform(sctx, "J2000", "SYNTH_CK3_FRM", ck_et, m_ck2);
            CHECK(!spice_failed(sctx) && memcmp(m_ck1, m_ck2, sizeof(m_ck1)) != 0);
            spice_pxform(sclone, "J2000", "SYNTH_CK3_FRM", ck_et, m_ck_clone);
            CHECK(!spice_failed(sclone) && memcmp(m_ck1, m_ck_clone, sizeof(m_ck1)) == 0);

            /* Deleting SCLK variable invalidates zzsclk cache */
            spice_dvpool(sctx, "SCLK01_MODULI_998");
            CHECK(!spice_failed(sctx));
            spice_pxform(sctx, "J2000", "SYNTH_CK3_FRM", ck_et, m_ck2);
            CHECK(spice_failed(sctx));
            spice_reset(sctx);

            /* Remapping CK_-998000_SCLK invalidates ckmeta cache */
            SpiceInt alt_sclk = -999;
            spice_pipool(sctx, "CK_-998000_SCLK", 1, &alt_sclk);
            CHECK(!spice_failed(sctx));
            SpiceInt got_sclk = 0;
            spice_ckmeta(sctx, -998000, "SCLK", &got_sclk);
            CHECK(!spice_failed(sctx) && got_sclk == -999);

            spice_ctx_free(sclone);
            spice_ctx_free(sctx);
            (void)unlink(sclk2);
            (void)unlink(fk_ck);
            (void)unlink(ck_path);
        }

        /* Direct-mmap DAF reader regressions: SPK Type 9 (odd window),
         * SPK Type 13 (even window), and binary PCK Type 2 across >200
         * records / directory boundaries. */
        {
            char spk9_13[512], bpc_p[512];
            snprintf(spk9_13, sizeof(spk9_13), "%s/spice_ctx_spk913_%d.bsp", tmp, pid);
            snprintf(bpc_p,   sizeof(bpc_p),   "%s/spice_ctx_pck02_%d.bpc",  tmp, pid);

            enum { NPTS = 250 };
            SpiceDouble ep[NPTS], st[NPTS][6];
            for (int i = 0; i < NPTS; i++) {
                double t = 7.0e8 + (double)i * 60.0;
                ep[i] = t;
                double dt = t - 7.0e8;
                /* Exact quadratic polynomial so degree >= 3 recovers analytically. */
                st[i][0] = 1.0e5 + 10.0 * dt + 1.0e-4 * dt * dt;
                st[i][1] = 2.0e5 - 5.0 * dt;
                st[i][2] = 3.0e5 + 2.0 * dt;
                st[i][3] = 10.0 + 2.0e-4 * dt;
                st[i][4] = -5.0;
                st[i][5] = 2.0;
            }

            SpiceContext *wctx = spice_ctx_new();
            CHECK(wctx != NULL);
            SpiceInt sh = 0;
            spice_spkopn(wctx, spk9_13, "SYNTH_9_13", 0, &sh);
            CHECK(!spice_failed(wctx));
            /* Type 9 with degree=4 (odd wndsiz=5) for body -9909 */
            spice_spkw09(wctx, sh, -9909, 10, "J2000", ep[0], ep[NPTS - 1],
                         "SEG_T09", 4, NPTS, st, ep);
            CHECK(!spice_failed(wctx));
            /* Type 13 with degree=5 (even wndsiz=6) for body -9913 */
            spice_spkw13(wctx, sh, -9913, 10, "J2000", ep[0], ep[NPTS - 1],
                         "SEG_T13", 5, NPTS, st, ep);
            CHECK(!spice_failed(wctx));
            spice_spkcls(wctx, sh);
            CHECK(!spice_failed(wctx));

            /* Binary PCK Type 2 for body 3000 with 4 Chebyshev records */
            SpiceInt ph = 0;
            spice_pckopn(wctx, bpc_p, "SYNTH_PCK2", 0, &ph);
            CHECK(!spice_failed(wctx));
            SpiceDouble cdata[4][3][2];
            for (int r = 0; r < 4; r++) {
                cdata[r][0][0] = 0.1 * (double)(r + 1); cdata[r][0][1] = 0.01;
                cdata[r][1][0] = 0.2 * (double)(r + 1); cdata[r][1][1] = 0.02;
                cdata[r][2][0] = 0.3 * (double)(r + 1); cdata[r][2][1] = 0.03;
            }
            spice_pckw02(wctx, ph, 3000, "J2000", 7.0e8, 7.0e8 + 4.0 * 3600.0,
                         "SEG_P02", 3600.0, 4, 1, &cdata[0][0][0], 7.0e8);
            CHECK(!spice_failed(wctx));
            spice_pckcls(wctx, ph);
            CHECK(!spice_failed(wctx));
            spice_ctx_free(wctx);

            SpiceContext *rctx = spice_ctx_new();
            CHECK(rctx != NULL);
            spice_furnsh(rctx, spk9_13);
            spice_furnsh(rctx, bpc_p);
            CHECK(!spice_failed(rctx));

            double t_probes[] = {
                ep[0], ep[1] + 30.0, ep[99], ep[99] + 30.0, ep[100],
                ep[129], ep[129] + 30.0, ep[199], ep[199] + 30.0, ep[NPTS - 1]
            };
            for (size_t pi = 0; pi < sizeof(t_probes) / sizeof(t_probes[0]); pi++) {
                double t = t_probes[pi], dt = t - 7.0e8;
                double expect_x = 1.0e5 + 10.0 * dt + 1.0e-4 * dt * dt;
                double s9[6], s13[6], lt9 = 0, lt13 = 0;
                spice_spkez(rctx, -9909, t, "J2000", "NONE", 10, s9, &lt9);
                spice_spkez(rctx, -9913, t, "J2000", "NONE", 10, s13, &lt13);
                CHECK(!spice_failed(rctx));
                CHECK(fabs(s9[0]  - expect_x) < 1e-6);
                CHECK(fabs(s13[0] - expect_x) < 1e-6);
            }
            /* Binary PCK Type 2 via tisbod across multiple Chebyshev records */
            {
                double ts1[6][6], ts2[6][6];
                spice_tisbod(rctx, "J2000", 3000, 7.0e8 + 500.0, ts1);
                spice_tisbod(rctx, "J2000", 3000, 7.0e8 + 9000.0, ts2);
                CHECK(!spice_failed(rctx));
                CHECK(memcmp(ts1, ts2, sizeof(ts1)) != 0);
            }

            spice_ctx_free(rctx);
            (void)unlink(spk9_13);
            (void)unlink(bpc_p);
        }
    }

    /* 9. spice_unload / spice_kclear */
    spice_unload(ctx, spk);
    CHECK(!spice_failed(ctx));
    double tmp_p[3], lt_u = 0.0;
    spice_spkezp(ctx, 399, 7.0e8 + 1000.0, "J2000", "NONE", 10, tmp_p, &lt_u);
    CHECK(spice_failed(ctx));
    spice_reset(ctx);
    spice_kclear(ctx);
    CHECK(!spice_failed(ctx));

    spice_ctx_free(ctx);
}

int main(void) {
    const char *tmp = test_tmp_dir();
    int pid = (int)getpid();
    char lsk[512], fk[512], sclk[512], spk[512];
    snprintf(lsk,  sizeof(lsk),  "%s/spice_ctx_test_%d.tls", tmp, pid);
    snprintf(fk,   sizeof(fk),   "%s/spice_ctx_test_%d.tf",  tmp, pid);
    snprintf(sclk, sizeof(sclk), "%s/spice_ctx_test_%d.tsc", tmp, pid);
    snprintf(spk,  sizeof(spk),  "%s/spice_ctx_test_%d.bsp", tmp, pid);

    write_text_file(lsk, SYNTH_LSK);
    write_text_file(fk, SYNTH_FK);
    write_text_file(sclk, SYNTH_SCLK);
    create_synth_spk(spk, 0.4);

    SpiceContext *tmpl = spice_ctx_new();
    CHECK(tmpl != NULL);
    spice_furnsh(tmpl, lsk);
    spice_furnsh(tmpl, fk);
    spice_furnsh(tmpl, sclk);
    spice_furnsh(tmpl, spk);
    CHECK(!spice_failed(tmpl));

    double *ets  = (double *)malloc(NUM_EPOCHS * sizeof(double));
    double *tais = (double *)malloc(NUM_EPOCHS * sizeof(double));
    CHECK(ets && tais);
    for (int i = 0; i < NUM_EPOCHS; i++) {
        ets[i] = 7.0e8 + 86400.0 + (double)i * 3600.0;
        tais[i] = ets[i] - 32.184;
    }

    /* Warm template caches & lazy state slots before parallel cloning (matches GeometryService) */
    {
        double wm[3][3], wp[3], wlt = 0.0;
        char wutc[32], wsclk[32];
        spice_pxform(tmpl, "J2000", "SYNTH_DYN", ets[0], wm);
        spice_spkezp(tmpl, 399, ets[0], "SYNTH_DYN", "LT+S", 10, wp, &wlt);
        spice_et2utc(tmpl, ets[0], "ISOC", 3, sizeof(wutc), wutc);
        spice_sce2s(tmpl, -999, ets[0], sizeof(wsclk), wsclk);
        CHECK(!spice_failed(tmpl));
    }

    run_parallel_suite(tmpl, ets, tais, "SYNTH_DYN", "LT+S");
    run_parallel_suite(tmpl, ets, tais, "J2000", "NONE");
    run_shared_migration_test(tmpl, ets[42]);
    run_regressions(tmp, pid, lsk, fk, sclk, spk);

    spice_ctx_free(tmpl);
    free(ets);
    free(tais);
    unlink(lsk);
    unlink(fk);
    unlink(sclk);
    unlink(spk);

    printf("PASS: full explicit-context API concurrency, GF callbacks, thread migration, batch parity, and regressions\n");
    return 0;
}
