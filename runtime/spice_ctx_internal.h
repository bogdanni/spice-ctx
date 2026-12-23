#ifndef SPICE_CTX_INTERNAL_H
#define SPICE_CTX_INTERNAL_H

#include <stdint.h>

#include "f2c_rt.h"
#include "dynframe_cache.h"
#include "name_cache.h"
#include "time_cache.h"
#include "spice_ctx_slots.h"

#if defined(__GNUC__) || defined(__clang__)
#define SCTX_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define SCTX_NOINLINE __declspec(noinline)
#else
#define SCTX_NOINLINE
#endif

typedef struct {
    void *fn[8];
} SpiceGfFuncs;

typedef struct {
    integer hand;
    integer base;
    integer count;
    integer l_idx;
} SpiceDafHint;

/* One SPKPVN result, identified by file, segment, and exact epoch bits. */
#define SPK_STATE_BITS  5
#define SPK_STATE_SLOTS (1u << SPK_STATE_BITS)
typedef struct {
    uint64_t   et_bits;
    integer    handle; /* 0 = empty */
    integer    begin;
    integer    end;
    integer    type;
    doublereal state[6];
} SpiceSpkState;

struct SpiceContext {
    /* Hottest per-call fields packed at the front of SpiceContext for locality: */
    logical err_return;       /* (err_failed && err_action == 3) */
    logical err_failed;       /* SETERR/FAILED error flag */
    integer err_action;       /* PUTACT/GETACT action code (5 = DEFAULT) */
    int trace_off;
    SpiceNameCache *name_cache;
    SpiceDynFrameCache *dyn_cache;
    SpiceTimeCache *time_cache;
    SpiceDafHint ckr03_hint;
    SpiceDafHint spkr09_hint;
    SpiceDafHint spkr19_hint;
    int gf_search_depth;
    int gf_cb_depth;
    int gf_search_cb_base;
    int in_errdev_io;
    SpiceSpkState spk_state[SPK_STATE_SLOTS];
    /* Less frequently accessed metadata and hoisted wrapper buffers: */
    uint64_t gf_sigint_ack;
    SpiceGfFuncs gf_funcs;
    /* Hoisted state from CSPICE's 4 stateful C wrappers (zero TLS): */
    int alloc_count;
    int zzerrorinit_done;
    /* Per-context command-line storage (replaces zzgetcml_c static globals): */
    int cml_argc;
    int cml_set;
    char **cml_argv;
    char tkvrsn_buf[256];
    char zzerror_buf[4048];
    SPICE_CTX_STATE_FIELDS
    F2cRuntime f2c;
};

int sctx_trcoff_(SpiceContext *ctx);
void sctx_spk_state_clear(SpiceContext *ctx);
int sctx_gf_sigint_acquire(void);
int sctx_gf_sigint_release(void);
uint64_t sctx_gf_sigint_gen(void);
void sctx_signal_error(SpiceContext *ctx, const char *caller,
                       const char *short_msg, const char *long_msg);

static inline void sctx_read_pool_state(const SpiceContext *ctx, int *init, integer ctr[2]) {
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

static inline void sctx_read_bod_state(const SpiceContext *ctx, int *init, integer ctr[2]) {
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

#endif /* SPICE_CTX_INTERNAL_H */
