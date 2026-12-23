# spice-ctx

Stock NAIF CSPICE (`libcspice`) is not thread-safe: its translated Fortran 77 routines and C wrappers store kernel tables, error state, GF callback registries, and working buffers in global `SAVE` / `static` variables, forcing multithreaded applications into a global lock or separate processes.

`spice-ctx` translates official upstream NAIF SPICELIB N0067 Fortran 77 with `f2c -a -A`, adapts **all 651 public CSPICE C wrappers** (`foo_c` → `spice_foo(SpiceContext *ctx, ...)`), and hoists every mutable variable, `f2c` I/O table, GF callback slot, and wrapper buffer into an explicit, heap-allocated `SpiceContext` handle — with **zero** writable globals across all translated SPICELIB and wrapper object files, **zero** thread-local storage (TLS) anywhere, and a mutex-protected process-wide read-only kernel `mmap` registry. Because a `SpiceContext *` is not tied to any OS thread, callers can either guard a single context with a mutex across arbitrary platform or virtual threads (zero copying, zero thread hops), or clone a loaded template context into independent per-worker handles for lock-free parallel execution. Binary DAF/DAS kernels are `mmap`'d read-only and shared across contexts, and frame, name, and time lookups are cached per context against SPICE's kernel-pool counters. NAIF's numerical routines are not rewritten.

> `spice-ctx` is an independent, unofficial project and is not affiliated with, endorsed by, or supported by NASA, JPL, Caltech, or NAIF. It exposes the full CSPICE N0067 routine set behind an explicit-context C API (`spice_<name>(SpiceContext *ctx, ...)`) in `spice_ctx.h` rather than NAIF's global `*_c` API.

## Optimizations and Modified Routines

Upstream NAIF SPICELIB N0067 Fortran 77 is translated with `f2c -a -A`, all 663 handwritten CSPICE N0067 C wrapper files are adapted to explicit-context `spice_*` routines, and everything is compiled with `-ffp-contract=off` and Release LTO:

| Area | Intercepted / replaced routines | Implementation | What it does |
|---|---|---|---|
| Shared binary I/O & DAF/SPK/PCK/CK fast paths | `zzddhopn_`, `zzddhcls_`, `zzascii_`, `s_rdue`, `dafgda_`, `spkr02_`, `spkr03_`, `spkr09_`, `spkr19_`, `pckr02_`, `ckr03_` | [`runtime/mmap_cache.c`](runtime/mmap_cache.c), [`runtime/f2c_rt.c`](runtime/f2c_rt.c), [`runtime/daf_readers.c`](runtime/daf_readers.c), [`runtime/spice_ctx.c`](runtime/spice_ctx.c) | Maps read-only binary DAF/DAS kernels once process-wide (`mmap` / `MapViewOfFile`), caches native-endian read-only DAF handles in a 16-slot direct-mapped table, and serves `dafgda_`, `spkr02_`, `spkr03_`, `spkr09_` (SPK 9/13), `spkr19_`, `pckr02_`, and `ckr03_` directly from mmap with monotonic search hints while keeping all numerical evaluators (`*eNN`) untouched in stock SPICELIB. |
| SPK segment lookup & state reuse | `spksfs_`, `spkpvn_` | [`runtime/spk_cache.c`](runtime/spk_cache.c) | Serves SPKSFS's own per-body reuse interval directly, and returns a segment state already produced by NAIF's evaluator when file, segment, and epoch bits are identical (e.g. the repeated chain walks inside one `LT+S` + dynamic-frame call). 32 slots per context, read-only mmapped kernels only, dropped whenever a DAF/DAS file is closed. |
| Dynamic frame cache | `zzdynrot_`, `zzdynrt0_`, `zzdynfrm_`, `zzdynfr0_` | [`runtime/dynframe_cache.c`](runtime/dynframe_cache.c) | Parses `FRAME_<id>_*` kernel-pool definitions once per context (invalidated via POOL, `ZZBODTRN`, and `PCKBSR` state), supports `OBSERVER_TARGET_POSITION`, `OBSERVER_TARGET_VELOCITY`, `CONSTANT`, and of-date families with per-path rot/xform constant memoization, and evaluates using NAIF's own math routines. |
| Name / frame / metadata cache | `namfrm_`, `zznamfrm_`, `frinfo_`, `tkfram_`, `bods2c_`, `zzbods2c_`, `zzprscor_`, `ckmeta_`, `zzsclk_` | [`runtime/name_cache.c`](runtime/name_cache.c) | Fast caller-slot checks plus POOL/body-counter-validated hash tables for frame/body names, `frinfo_`, `tkfram_`, `ckmeta_`, and `zzsclk_`, and a pure aberration-correction parser. |
| Time / UTC cache | `deltet_`, `unitim_`, `et2utc_`, `etcal_` | [`runtime/time_cache.c`](runtime/time_cache.c), [`runtime/spice_ctx.c`](runtime/spice_ctx.c) | Caches `DELTET/*` leap-second constants against the pool counter, evaluates `deltet_`, `unitim_`, and `ISOC` `et2utc_` directly (falling back to `*_uncached_` on edge cases), and guards `etcal_` against non-finite epochs on error paths. |
| Inline error state & counters | `return_`, `failed_`, `seterr_`, `putact_`, `getact_`, `outmsg_`, `zzctrchk_`, `zzpctrck_` | [`runtime/spice_ctx_internal.h`](runtime/spice_ctx_internal.h), [`runtime/spice_ctx.c`](runtime/spice_ctx.c) | Packs `err_return`, `err_failed`, `err_action`, `trace_off`, and cache pointers at the front of `SpiceContext`, skips `outmsg_` formatting when `errdev="NULL"`, and eliminates pointer chases/lazy allocation on every `RETURN()`/`FAILED()` and counter check. |
| Explicit-context CSPICE wrappers & GF runtime | all 651 public `*_c` / `*_pl02` wrappers, `gfsstp_`, `gfevnt_`, `gffove_`, `gfocce_`, `gfudb_`, `gfuds_`, `zzgfdsps_` | [`translator/adapt_cspice_wrappers.py`](translator/adapt_cspice_wrappers.py), [`runtime/gf_sync.c`](runtime/gf_sync.c), [`runtime/spice_ctx.c`](runtime/spice_ctx.c) | Renames `foo_c` → `spice_foo(SpiceContext *ctx, ...)`, threads `ctx` through GF callbacks (`gfevnt`, `gffove`, `gfocce`, `gfudb`, `gfuds`, `uddc`, `uddf`) with reentrancy/clone guards, hoists the 4 mutable wrapper statics onto `SpiceContext`, and refcounts `SIGINT` GF bail handlers. |
| Fast `trcoff` path | `trcoff_`, `chkin_`, `chkout_` (SPICELIB + wrappers) | [`translator/hoist_context.py`](translator/hoist_context.py), [`translator/adapt_cspice_wrappers.py`](translator/adapt_cspice_wrappers.py), [`runtime/spice_ctx.c`](runtime/spice_ctx.c) | `spice_ctx_new()` initializes `erract="RETURN"` and `errdev="NULL"` with tracing enabled; calling `spice_trcoff(ctx)` sets `ctx->trace_off = 1` (inherited by clones), skipping `chkin_`/`chkout_` inline in both SPICELIB and public C wrappers. |
| Trivial leaf replacements | `dpmax_`, `dpmin_`, `moved_`, `movei_`, `dafus_`, `zzhashi_` | [`runtime/spice_ctx.c`](runtime/spice_ctx.c) | Replaces `dpmax_`/`dpmin_`/`moved_`/`movei_`/`dafus_` with `DBL_MAX`/`-DBL_MAX`/`memmove`, and fixes signed `abs(INT32_MIN)` UB in `zzhashi_`. |
| Batch API | `spice_*_batch` | [`api/spice_ctx_batch.c`](api/spice_ctx_batch.c) | Amortizes FFI/ctypes call overhead over `n` epochs (`unitim`, `spkezp`, `spkez`, `pxform`, `et2utc`, `sce2s`, `recgeo`, `m2eul`, `m2q`). |
| Fortran string & text input runtime | `s_copy`, `s_cmp`, formatted reads | [`runtime/f2c_rt.h`](runtime/f2c_rt.h), [`runtime/f2c_rt.c`](runtime/f2c_rt.c) | Expands literal-length string copies in place, decides most comparisons on the first character, and locks the stream once per line instead of once per byte when loading text kernels. |
| Link-time optimization | all translation units | [`CMakeLists.txt`](CMakeLists.txt) | Builds `libspicectx` with LTO/ThinLTO, hidden internal symbols, and `-ffp-contract=off` for cross-architecture reproducibility. |

## Getting `libspicectx`

### Pre-built binaries

Shared libraries for six targets, along with `include/` (`spice_ctx.h`, `spice_ctx_api.h`, and NAIF type headers), `SHA256SUMS`, `LICENSE`, and `THIRD_PARTY_NOTICES.md`, are built by [`.github/workflows/build-release-libraries.yml`](.github/workflows/build-release-libraries.yml) and published on [GitHub Releases](../../releases) for `v*` tags:

| Target | Library | Toolchain | Baseline |
|---|---|---|---|
| `macos-arm64` | `libspicectx.dylib` | Apple Clang (ThinLTO) | macOS 13.0 |
| `macos-x64` | `libspicectx.dylib` | Apple Clang (ThinLTO) | macOS 13.0 |
| `linux-x64` | `libspicectx.so` | `manylinux2014_x86_64` GCC (LTO) | glibc <= 2.17 |
| `linux-arm64` | `libspicectx.so` | `manylinux2014_aarch64` GCC (LTO) | glibc <= 2.17 |
| `windows-x64` | `spicectx.dll` | LLVM-MinGW UCRT `x86_64` (ThinLTO) | Windows Vista+ (UCRT) |
| `windows-arm64` | `spicectx.dll` | LLVM-MinGW UCRT `aarch64` (ThinLTO) | Windows 10+ (ARM64 UCRT) |

### Building from source

Requires CMake >= 3.20, Ninja (or Make), Python 3, and a C11 compiler. Upstream `f2c`, NAIF SPICELIB N0067, and NAIF CSPICE N0067 archives are fetched and SHA-256 verified into `.cache/upstream/` at build time rather than vendored in git.

```sh
python3 scripts/fetch_upstream.py
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix /usr/local
```

Headers install into `<prefix>/include/spice_ctx/` (avoiding collisions with stock CSPICE headers) alongside a `pkg-config` file (`spice_ctx.pc`), so consumers can compile with `$(pkg-config --cflags --libs spice_ctx)` or `-I<prefix>/include/spice_ctx`. To build and verify a stripped release bundle locally, run `python3 scripts/build_release.py <target> --output build/release-libraries`.

## Usage

### C / C++

```c
#include "spice_ctx.h"
#include <stdio.h>

int main(void) {
    SpiceContext *ctx = spice_ctx_new();
    if (!ctx) return 1;

    spice_furnsh(ctx, "naif0012.tls");
    spice_furnsh(ctx, "de430.bsp");
    if (spice_failed(ctx)) {
        char msg[256];
        spice_getmsg(ctx, "LONG", sizeof(msg), msg);
        fprintf(stderr, "SPICE error: %s\n", msg);
        spice_ctx_free(ctx);
        return 1;
    }

    /* Clone into independent worker contexts for lock-free parallelism,
     * or guard a single `ctx` with a mutex across threads/virtual threads. */
    SpiceContext *worker = spice_ctx_clone(ctx);
    SpiceDouble et = 0.0, pos[3], lt = 0.0;
    spice_utc2et(worker, "2026-08-12T12:00:00", &et);
    spice_spkezp(worker, 399, et, "J2000", "LT+S", 10, pos, &lt);
    if (!spice_failed(worker)) {
        printf("%.3f %.3f %.3f km\n", pos[0], pos[1], pos[2]);
    }

    spice_ctx_free(worker);
    spice_ctx_free(ctx);
    return 0;
}
```

## API Overview

`libspicectx` exports **663** `spice_*` symbols (`#include "spice_ctx.h"`):

- **Context lifecycle (3)**: `spice_ctx_new()`, `spice_ctx_clone(src)`, `spice_ctx_free(ctx)`
- **Full explicit-context CSPICE N0067 API (651)**: Every public NAIF CSPICE routine (`foo_c` → `spice_foo`, `*_pl02` → `spice_*_pl02`) with `SpiceContext *ctx` as the first parameter and NAIF's standard parameter list and return type (generated into `spice_ctx_api.h`). GF callbacks (`spice_gfevnt`, `spice_gffove`, `spice_gfocce`, `spice_gfudb`, `spice_gfuds`, `spice_uddc`, `spice_uddf`) also receive `SpiceContext *` as their first parameter. Note that NAIF's `SPICEDOUBLE_CELL` / `SPICEINT_CELL` / `SPICECHAR_CELL` macros declare `static` storage; multithreaded callers should allocate per-thread `SpiceCell` structs on the stack or heap.
- **Native batch routines (9)**: `spice_unitim_batch`, `spice_spkezp_batch`, `spice_spkez_batch`, `spice_pxform_batch`, `spice_et2utc_batch`, `spice_sce2s_batch`, `spice_recgeo_batch`, `spice_m2eul_batch`, `spice_m2q_batch` — return `0` on success and `-1` on error (with `spice_failed(ctx)` set).

A `SpiceContext *` is not thread-safe for unsynchronized concurrent mutation: either serialize access to one context (safe across OS threads and virtual threads) or clone separate contexts per concurrent worker.

## Verification

- **Zero-globals & zero-TLS gate**: `scripts/check_no_globals.py` runs in non-LTO, non-ASan builds (e.g., Debug or TSan) and inspects every compiled SPICELIB (1,415) and CSPICE wrapper (663) `.o` file to verify zero writable static/global data and zero TLS.
- **Concurrency, GF callbacks, migration & regressions**: `tests/concurrency/test_concurrency.c` tests 8-thread parallel cloning + batch/scalar/GF-callback execution, cross-thread migration of a single `SpiceContext *` under a mutex, error isolation, atomic kernel replacement, and edge cases under Release, ThreadSanitizer (`-DSPICE_CTX_TSAN=ON`), and AddressSanitizer + UBSan (`-DSPICE_CTX_ASAN=ON`).
- **Numerical parity**: `tests/parity/test_parity_vs_stock_cspice.py` builds a temporary `-ffp-contract=off` stock NAIF `libcspice` and asserts exact `0.0` (0-ULP) equality across frames (heliospheric, `IAU_SUN`, `IAU_EARTH`, `ITRF93`, `SOLO_*`), SPK/CK sweeps, SCLK, coordinates, time conversions, and pool invalidation.

## Licenses and Notices

- Original code in this repository (`translator/`, `runtime/`, `api/`, `scripts/`, `tests/`, `CMakeLists.txt`) is licensed under the MIT License ([`LICENSE`](LICENSE)).
- Upstream NAIF SPICELIB/CSPICE N0067 and Bell Labs/Lucent `f2c` are governed by their respective terms in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
