#!/usr/bin/env python3
"""Numerical parity check between libspicectx (explicit-context API) and stock SpiceyPy.

Because libspicectx compiles with -ffp-contract=off for cross-architecture IEEE-754
reproducibility (arm64 == x86_64), results on arm64 may differ slightly from stock
FMA-contracted CSPICE (checked within 1e-13 for positions, 1e-12 for frames/light-time,
and 1e-11 for velocities).
"""

import ctypes
import math
import os
import sys
from pathlib import Path

import spiceypy as sp


def assert_vec_close(got, ref, label: str, rel_tol: float = 1e-12) -> float:
    got_l = [float(x) for x in got]
    ref_l = [float(x) for x in ref]
    assert len(got_l) == len(ref_l), f"{label}: length mismatch"
    assert all(math.isfinite(x) for x in got_l), f"{label}: non-finite actual value ({got_l})"
    assert all(math.isfinite(x) for x in ref_l), f"{label}: non-finite reference value ({ref_l})"
    scale = max(math.sqrt(sum(x * x for x in ref_l)), 1.0)
    err = max(abs(a - b) for a, b in zip(got_l, ref_l)) / scale
    assert err <= rel_tol, f"{label}: rel_err={err:.3e} > {rel_tol:.1e} ({got_l} vs {ref_l})"
    return err


def resolve_data_dir() -> Path:
    raw = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("SPICE_TEST_DATA_DIR", "")
    if not raw:
        raise SystemExit(
            "Usage: SPICE_TEST_DATA_DIR=/path/to/kernels python3 test_parity_vs_stock_cspice.py <libspicectx> [kernel_dir]"
        )
    p = Path(raw)
    if not (p / "generic/spk/de430.bsp").is_file():
        raise SystemExit(f"Expected generic/spk/de430.bsp under {p}")
    return p


def load_libspicectx(lib_path: Path):
    lib = ctypes.CDLL(str(lib_path))
    c_ctx = ctypes.c_void_p
    c_double_p = ctypes.POINTER(ctypes.c_double)
    c_i32 = ctypes.c_int32
    c_i32_p = ctypes.POINTER(ctypes.c_int32)

    lib.spice_ctx_new.argtypes = []
    lib.spice_ctx_new.restype = c_ctx
    lib.spice_ctx_free.argtypes = [c_ctx]
    lib.spice_ctx_free.restype = None

    lib.spice_furnsh.argtypes = [c_ctx, ctypes.c_char_p]
    lib.spice_furnsh.restype = None
    lib.spice_kclear.argtypes = [c_ctx]
    lib.spice_kclear.restype = None
    lib.spice_utc2et.argtypes = [c_ctx, ctypes.c_char_p, c_double_p]
    lib.spice_utc2et.restype = None
    lib.spice_et2utc.argtypes = [c_ctx, ctypes.c_double, ctypes.c_char_p, c_i32, c_i32, ctypes.c_char_p]
    lib.spice_et2utc.restype = None
    lib.spice_unitim.argtypes = [c_ctx, ctypes.c_double, ctypes.c_char_p, ctypes.c_char_p]
    lib.spice_unitim.restype = ctypes.c_double
    lib.spice_spkezp.argtypes = [c_ctx, c_i32, ctypes.c_double, ctypes.c_char_p, ctypes.c_char_p, c_i32, c_double_p, c_double_p]
    lib.spice_spkezp.restype = None
    lib.spice_spkez.argtypes = [c_ctx, c_i32, ctypes.c_double, ctypes.c_char_p, ctypes.c_char_p, c_i32, c_double_p, c_double_p]
    lib.spice_spkez.restype = None
    lib.spice_pxform.argtypes = [c_ctx, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_double, c_double_p]
    lib.spice_pxform.restype = None
    lib.spice_m2q.argtypes = [c_ctx, c_double_p, c_double_p]
    lib.spice_m2q.restype = None
    lib.spice_sce2s.argtypes = [c_ctx, c_i32, ctypes.c_double, c_i32, ctypes.c_char_p]
    lib.spice_sce2s.restype = None
    lib.spice_reclat.argtypes = [c_ctx, c_double_p, c_double_p, c_double_p, c_double_p]
    lib.spice_reclat.restype = None
    lib.spice_recrad.argtypes = [c_ctx, c_double_p, c_double_p, c_double_p, c_double_p]
    lib.spice_recrad.restype = None
    lib.spice_recsph.argtypes = [c_ctx, c_double_p, c_double_p, c_double_p, c_double_p]
    lib.spice_recsph.restype = None
    lib.spice_reccyl.argtypes = [c_ctx, c_double_p, c_double_p, c_double_p, c_double_p]
    lib.spice_reccyl.restype = None
    lib.spice_bods2c.argtypes = [c_ctx, ctypes.c_char_p, c_i32_p, c_i32_p]
    lib.spice_bods2c.restype = None
    lib.spice_failed.argtypes = [c_ctx]
    lib.spice_failed.restype = c_i32
    lib.spice_reset.argtypes = [c_ctx]
    lib.spice_reset.restype = None
    return lib


def main() -> int:
    if len(sys.argv) < 2:
        raise SystemExit(
            "Usage: SPICE_TEST_DATA_DIR=/path/to/kernels python3 test_parity_vs_stock_cspice.py <libspicectx> [kernel_dir]"
        )
    lib_path = Path(sys.argv[1])
    DATA = resolve_data_dir()
    lib = load_libspicectx(lib_path)
    ctx = lib.spice_ctx_new()
    assert ctx

    try:
        kernels = [
            DATA / "generic/lsk/naif0012.tls",
            DATA / "generic/pck/pck00010.tpc",
            DATA / "generic/fk/heliospheric.tf",
            DATA / "generic/fk/geomagnetic.tf",
            DATA / "generic/ck/geomagnetic.bc",
            DATA / "generic/sclk/tdt_shifted.tsc",
            DATA / "generic/spk/de430.bsp",
            DATA / "kernels/sdo/fk/sdo.tf",
            DATA / "kernels/sdo/spk/sdo.bsp",
            DATA / "kernels/stereo/fk/stereo_ids.tf",
            DATA / "kernels/stereo/fk/stereo_rtn.tf",
            DATA / "kernels/stereo/spk/sta.bsp",
            *sorted((DATA / "kernels/solo/fk").glob("*.tf")),
            *sorted((DATA / "kernels/solo/sclk").glob("*.tsc")),
            *sorted((DATA / "kernels/solo/spk").glob("*.bsp")),
            *sorted((DATA / "kernels/solo/ck").glob("*.bc")),
        ]

        for k in kernels:
            sp.furnsh(str(k))
            lib.spice_furnsh(ctx, str(k).encode())
            assert not lib.spice_failed(ctx), f"spice_furnsh failed on {k}"

        # 1. Time conversions (including leap second)
        for utc in ["2016-12-31T23:59:60.000", "2024-04-12T12:34:56.789", "2026-06-01T00:00:00.000"]:
            et_ref = sp.utc2et(utc)
            et_got = ctypes.c_double()
            lib.spice_utc2et(ctx, utc.encode(), ctypes.byref(et_got))
            assert not lib.spice_failed(ctx)
            assert et_got.value == et_ref, f"utc2et mismatch: {et_got.value} != {et_ref}"

            tai_ref = sp.unitim(et_ref, "ET", "TAI")
            tai_got = lib.spice_unitim(ctx, et_ref, b"ET", b"TAI")
            assert not lib.spice_failed(ctx)
            assert tai_got == tai_ref, f"unitim mismatch: {tai_got} != {tai_ref}"

            buf = ctypes.create_string_buffer(64)
            lib.spice_et2utc(ctx, et_ref, b"ISOC", 3, 64, buf)
            assert not lib.spice_failed(ctx)
            assert buf.value.decode() == sp.et2utc(et_ref, "ISOC", 3)

        # 2. Ephemerides (6D state + 3D position) across SPK types & dynamic frames
        et = sp.utc2et("2024-04-12T00:00:00")
        cases = [
            (399, 10, "HEEQ", "LT+S"),
            (399, 10, "HEE", "NONE"),
            (399, 10, "HCI", "NONE"),
            (10, 399, "GSE", "NONE"),
            (399, 10, "GEORTN", "NONE"),
            (301, 399, "ECLIPDATE", "NONE"),
            (-400, 399, "J2000", "NONE"),
            (-234, 10, "HEEQ", "NONE"),
            (-234, 10, "STAHGRTN", "NONE"),
            (-144, 10, "SOLO_HEEQ", "LT+S"),
            (-144, 10, "SOLO_SOLAR_MHP", "NONE"),
        ]
        max_err = 0.0
        for pass_idx in range(2):
            et_i = et + pass_idx * 3600.0
            for targ, obs, ref, abcorr in cases:
                st_ref, lt_ref = sp.spkez(targ, et_i, ref, abcorr, obs)
                st_got = (ctypes.c_double * 6)()
                lt_got = ctypes.c_double()
                lib.spice_spkez(ctx, targ, et_i, ref.encode(), abcorr.encode(), obs, st_got, ctypes.byref(lt_got))
                assert not lib.spice_failed(ctx)
                max_err = max(max_err, assert_vec_close(st_got[:3], st_ref[:3], f"spkez pos (pass {pass_idx}) {(targ, ref, abcorr)}", rel_tol=1e-13))
                max_err = max(max_err, assert_vec_close(st_got[3:], st_ref[3:], f"spkez vel (pass {pass_idx}) {(targ, ref, abcorr)}", rel_tol=1e-11))
                max_err = max(max_err, assert_vec_close([lt_got.value], [lt_ref], f"spkez lt (pass {pass_idx}) {(targ, ref, abcorr)}"))

                pos_ref, ltp_ref = sp.spkezp(targ, et_i, ref, abcorr, obs)
                pos_got = (ctypes.c_double * 3)()
                ltp_got = ctypes.c_double()
                lib.spice_spkezp(ctx, targ, et_i, ref.encode(), abcorr.encode(), obs, pos_got, ctypes.byref(ltp_got))
                assert not lib.spice_failed(ctx)
                max_err = max(max_err, assert_vec_close(pos_got, pos_ref, f"spkezp pos (pass {pass_idx}) {(targ, ref, abcorr)}", rel_tol=1e-13))
                max_err = max(max_err, assert_vec_close([ltp_got.value], [ltp_ref], f"spkezp lt (pass {pass_idx}) {(targ, ref, abcorr)}"))

                # Coordinate conversions from full explicit-context API (same input vector,
                # checking radial distances and angular components separately so large distances
                # do not weaken angular tolerances)
                v_in = (ctypes.c_double * 3)(*pos_ref)
                a, b, c = ctypes.c_double(), ctypes.c_double(), ctypes.c_double()
                for fn_name, sp_fn, is_cyl in (
                    ("reclat", sp.reclat, False),
                    ("recrad", sp.recrad, False),
                    ("recsph", sp.recsph, False),
                    ("reccyl", sp.reccyl, True),
                ):
                    getattr(lib, f"spice_{fn_name}")(ctx, v_in, ctypes.byref(a), ctypes.byref(b), ctypes.byref(c))
                    assert not lib.spice_failed(ctx)
                    r_ref, x_ref, y_ref = sp_fn(pos_ref)
                    max_err = max(max_err, assert_vec_close([a.value], [r_ref], f"{fn_name} r {(targ, ref)}", rel_tol=1e-13))
                    if is_cyl:
                        max_err = max(max_err, assert_vec_close([b.value], [x_ref], f"{fn_name} lon {(targ, ref)}", rel_tol=1e-13))
                        max_err = max(max_err, assert_vec_close([c.value], [y_ref], f"{fn_name} z {(targ, ref)}", rel_tol=1e-13))
                    else:
                        max_err = max(max_err, assert_vec_close([b.value, c.value], [x_ref, y_ref], f"{fn_name} ang {(targ, ref)}", rel_tol=1e-13))

        # 3. Frame transforms (3x3 pxform + m2q)
        frame_pairs = [
            ("J2000", "HEEQ"),
            ("J2000", "HEE"),
            ("J2000", "HCI"),
            ("J2000", "GSE"),
            ("J2000", "GEORTN"),
            ("J2000", "ECLIPDATE"),
            ("HEEQ", "GSE"),
            ("SOLO_SRF", "J2000"),
            ("SOLO_SRF", "HEEQ"),
            ("IAU_SUN", "HEEQ"),
            ("J2000", "STAHGRTN"),
        ]
        for pass_idx in range(2):
            et_i = et + pass_idx * 3600.0
            for f1, f2 in frame_pairs:
                m_ref = sp.pxform(f1, f2, et_i)
                m_got = (ctypes.c_double * 9)()
                lib.spice_pxform(ctx, f1.encode(), f2.encode(), et_i, m_got)
                assert not lib.spice_failed(ctx)
                max_err = max(max_err, assert_vec_close(m_got, m_ref.flatten(), f"pxform (pass {pass_idx}) {f1}->{f2}"))

                q_ref = sp.m2q(m_ref)
                q_got = (ctypes.c_double * 4)()
                lib.spice_m2q(ctx, m_got, q_got)
                assert not lib.spice_failed(ctx)
                max_err = max(max_err, assert_vec_close(q_got, q_ref, f"m2q {f1}->{f2}"))

        # 4. Spacecraft clock (SCLK)
        sclk_ref = sp.sce2s(-144, et)
        sbuf = ctypes.create_string_buffer(64)
        lib.spice_sce2s(ctx, -144, et, 64, sbuf)
        assert not lib.spice_failed(ctx)
        assert sbuf.value.decode() == sclk_ref, f"sce2s mismatch: {sbuf.value} vs {sclk_ref}"

        # 5. Pool invalidation check
        lib.spice_kclear(ctx)
        assert not lib.spice_failed(ctx)
        m_after = (ctypes.c_double * 9)()
        lib.spice_pxform(ctx, b"J2000", b"HEEQ", et, m_after)
        assert lib.spice_failed(ctx) != 0
        lib.spice_reset(ctx)

        sp.kclear()
        print(
            f"OK: Full numerical parity with stock NAIF CSPICE (max_rel_err={max_err:.3e}) across all dynamic frames "
            "(HEEQ, HEE, HCI, GSE, GEORTN, ECLIPDATE, STAHGRTN, SOLO_*) + coordinates + pool invalidation!"
        )
        return 0
    finally:
        lib.spice_ctx_free(ctx)


if __name__ == "__main__":
    raise SystemExit(main())
