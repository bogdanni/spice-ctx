#include "spice_ctx.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        abort(); \
    } \
} while (0)

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int ready;
    int go;
    int done;
} BenchBarrier;

typedef struct {
    const SpiceContext *tmpl;
    const double *ets;
    int count;
    double (*out_pos)[3];
    BenchBarrier *bar;
} BenchTask;

static void *bench_worker(void *arg) {
    BenchTask *t = (BenchTask *)arg;
    SpiceContext *ctx = spice_ctx_clone(t->tmpl);
    CHECK(ctx != NULL);
    pthread_mutex_lock(&t->bar->mu);
    t->bar->ready++;
    pthread_cond_broadcast(&t->bar->cv);
    while (!t->bar->go) pthread_cond_wait(&t->bar->cv, &t->bar->mu);
    pthread_mutex_unlock(&t->bar->mu);

    CHECK(spice_spkezp_batch(ctx, 399, t->count, t->ets, "HEEQ", "LT+S", 10, t->out_pos, NULL) == 0);

    pthread_mutex_lock(&t->bar->mu);
    t->bar->done++;
    pthread_cond_broadcast(&t->bar->cv);
    pthread_mutex_unlock(&t->bar->mu);
    spice_ctx_free(ctx);
    return NULL;
}

int main(void) {
    const char *base = getenv("SPICE_TEST_DATA_DIR");
    if (!base || !*base) {
        fprintf(stderr, "Usage: SPICE_TEST_DATA_DIR=/path/to/kernels ./bench_spicectx\n");
        return 2;
    }

    SpiceContext *ctx = spice_ctx_new();
    CHECK(ctx != NULL);
    spice_trcoff(ctx);

    const char *files[] = {
        "generic/lsk/naif0012.tls",
        "generic/pck/pck00010.tpc",
        "generic/fk/heliospheric.tf",
        "generic/spk/de430.bsp",
    };
    for (int i = 0; i < 4; i++) {
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", base, files[i]);
        spice_furnsh(ctx, p);
        CHECK(!spice_failed(ctx));
    }

    const int N = 100000;
    double *ets = (double *)malloc((size_t)N * sizeof(double));
    double *tais = (double *)malloc((size_t)N * sizeof(double));
    double *out_et = (double *)malloc((size_t)N * sizeof(double));
    double (*out_pos)[3] = (double (*)[3])malloc((size_t)N * sizeof(*out_pos));
    double (*out_mat)[3][3] = (double (*)[3][3])malloc((size_t)N * sizeof(*out_mat));
    char *out_utc = (char *)malloc((size_t)N * 32);
    CHECK(ets && tais && out_et && out_pos && out_mat && out_utc);

    double et0 = 0.0;
    spice_utc2et(ctx, "2024-01-01T00:00:00", &et0);
    CHECK(!spice_failed(ctx));
    for (int i = 0; i < N; i++) {
        ets[i] = et0 + i * 60.0;
        tais[i] = ets[i] - 32.184;
    }

    /* Warm caches once */
    double tmp_m[3][3], tmp_p[3], lt = 0.0;
    spice_pxform(ctx, "J2000", "HEEQ", ets[0], tmp_m);
    spice_spkezp(ctx, 399, ets[0], "HEEQ", "LT+S", 10, tmp_p, &lt);
    CHECK(!spice_failed(ctx));

    double t0, dt;

    const int nclones = 16;
    t0 = now_sec();
    for (int i = 0; i < nclones; i++) {
        SpiceContext *c = spice_ctx_clone(ctx);
        CHECK(c != NULL);
        spice_ctx_free(c);
    }
    dt = now_sec() - t0;
    printf("spice_ctx_clone+free (%d iters):     %7.2f ms/clone\n", nclones, (dt * 1e3) / nclones);

    t0 = now_sec();
    for (int i = 0; i < N; i++) spice_pxform(ctx, "J2000", "HEEQ", ets[i], tmp_m);
    CHECK(!spice_failed(ctx));
    dt = now_sec() - t0;
    printf("spice_pxform      (J2000->HEEQ, 1T): %7.2f ms  (%7.0f /s)\n", dt * 1e3, N / dt);

    t0 = now_sec();
    CHECK(spice_pxform_batch(ctx, "J2000", "HEEQ", N, ets, out_mat) == 0);
    dt = now_sec() - t0;
    printf("spice_pxform_batch(J2000->HEEQ, 1T): %7.2f ms  (%7.0f /s)\n", dt * 1e3, N / dt);

    t0 = now_sec();
    for (int i = 0; i < N; i++) spice_spkezp(ctx, 399, ets[i], "HEEQ", "LT+S", 10, tmp_p, &lt);
    CHECK(!spice_failed(ctx));
    dt = now_sec() - t0;
    printf("spice_spkezp      (HEEQ LT+S,   1T): %7.2f ms  (%7.0f /s)\n", dt * 1e3, N / dt);

    t0 = now_sec();
    CHECK(spice_spkezp_batch(ctx, 399, N, ets, "HEEQ", "LT+S", 10, out_pos, NULL) == 0);
    double dt1 = now_sec() - t0;
    printf("spice_spkezp_batch(HEEQ LT+S,   1T): %7.2f ms  (%7.0f /s)\n", dt1 * 1e3, N / dt1);

    t0 = now_sec();
    for (int i = 0; i < N; i++) out_et[i] = spice_unitim(ctx, tais[i], "TAI", "ET");
    CHECK(!spice_failed(ctx));
    dt = now_sec() - t0;
    printf("spice_unitim      (TAI->ET,     1T): %7.2f ms  (%7.0f /s)\n", dt * 1e3, N / dt);

    t0 = now_sec();
    CHECK(spice_unitim_batch(ctx, N, tais, "TAI", "ET", out_et) == 0);
    dt = now_sec() - t0;
    printf("spice_unitim_batch(TAI->ET,     1T): %7.2f ms  (%7.0f /s)\n", dt * 1e3, N / dt);

    t0 = now_sec();
    for (int i = 0; i < N; i++) spice_et2utc(ctx, ets[i], "ISOC", 3, 32, out_utc + (size_t)i * 32);
    CHECK(!spice_failed(ctx));
    dt = now_sec() - t0;
    printf("spice_et2utc      (ISOC prec 3, 1T): %7.2f ms  (%7.0f /s)\n", dt * 1e3, N / dt);

    t0 = now_sec();
    CHECK(spice_et2utc_batch(ctx, N, ets, "ISOC", 3, 32, out_utc) == 0);
    dt = now_sec() - t0;
    printf("spice_et2utc_batch(ISOC prec 3, 1T): %7.2f ms  (%7.0f /s)\n", dt * 1e3, N / dt);

    for (int nthreads = 2; nthreads <= 8; nthreads *= 2) {
        pthread_t th[8];
        BenchTask tasks[8];
        BenchBarrier bar = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0 };
        int chunk = N / nthreads;
        for (int i = 0; i < nthreads; i++) {
            tasks[i].tmpl = ctx;
            tasks[i].ets = ets + i * chunk;
            tasks[i].count = (i == nthreads - 1) ? (N - i * chunk) : chunk;
            tasks[i].out_pos = out_pos + i * chunk;
            tasks[i].bar = &bar;
            CHECK(pthread_create(&th[i], NULL, bench_worker, &tasks[i]) == 0);
        }
        pthread_mutex_lock(&bar.mu);
        while (bar.ready < nthreads) pthread_cond_wait(&bar.cv, &bar.mu);
        t0 = now_sec();
        bar.go = 1;
        pthread_cond_broadcast(&bar.cv);
        while (bar.done < nthreads) pthread_cond_wait(&bar.cv, &bar.mu);
        dt = now_sec() - t0;
        pthread_mutex_unlock(&bar.mu);
        for (int i = 0; i < nthreads; i++) CHECK(pthread_join(th[i], NULL) == 0);
        printf("spice_spkezp_batch(HEEQ LT+S,  %dT): %7.2f ms  (%7.0f /s, %.2fx)\n",
               nthreads, dt * 1e3, N / dt, dt1 / dt);
    }

    spice_ctx_free(ctx);
    free(ets); free(tais); free(out_et); free(out_pos); free(out_mat); free(out_utc);
    return 0;
}
