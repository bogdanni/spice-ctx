#!/usr/bin/env python3
"""Exact (0-ULP) numerical parity check between libspicectx and stock NAIF CSPICE.

Builds a temporary stock libcspice shared library from `.cache/upstream/cspice`
with `-ffp-contract=off` (matching libspicectx's cross-architecture IEEE-754
semantics) inside a TemporaryDirectory (0 bytes left on disk on exit), points
SpiceyPy at it via CSPICE_SHARED_LIB, and asserts exact 0.0 equality across
all frames, ephemerides, coordinates, and time conversions.
"""

import concurrent.futures
import ctypes
import math
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def assert_vec_exact(got, ref, label: str) -> None:
    got_l = [float(x) for x in got]
    ref_l = [float(x) for x in ref]
    assert len(got_l) == len(ref_l), f"{label}: length mismatch"
    assert all(math.isfinite(x) for x in got_l), f"{label}: non-finite actual value ({got_l})"
    assert all(math.isfinite(x) for x in ref_l), f"{label}: non-finite reference value ({ref_l})"
    diffs = [abs(a - b) for a, b in zip(got_l, ref_l)]
    max_diff = max(diffs)
    assert max_diff == 0.0, f"{label}: max_abs_diff={max_diff:.3e} != 0 ({got_l} vs {ref_l})"


def build_temp_stock_cspice(tmp_dir: Path) -> Path:
    repo_root = Path(__file__).resolve().parents[2]
    src_dir = repo_root / ".cache/upstream/cspice/cspice/src/cspice"
    inc_dir = repo_root / ".cache/upstream/cspice/cspice/include"
    if not src_dir.is_dir() or not inc_dir.is_dir():
        raise SystemExit(
            f"Expected upstream CSPICE sources at {src_dir}; run `python3 scripts/fetch_upstream.py` first "
            "or set CSPICE_SHARED_LIB to a -ffp-contract=off stock libcspice shared library."
        )

    c_files = sorted(p for p in src_dir.glob("*.c") if p.name != "main.c")
    cc = os.environ.get("CC", "cc")

    def compile_one(cf: Path) -> Path:
        obj = tmp_dir / f"{cf.stem}.o"
        cmd = [
            cc, "-c", "-O2", "-ffp-contract=off", "-fno-strict-aliasing",
            "-fPIC", "-DNON_UNIX_STDIO", "-std=gnu89", "-w",
            f"-I{inc_dir}", str(cf), "-o", str(obj),
        ]
        subprocess.run(cmd, check=True)
        return obj

    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
        objs = list(ex.map(compile_one, c_files))

    ext = ".dylib" if sys.platform == "darwin" else ".so"
    stock_lib = tmp_dir / f"libcspice_nofma{ext}"
    subprocess.run([cc, "-shared", "-o", str(stock_lib)] + [str(o) for o in objs] + ["-lm"], check=True)
    return stock_lib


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
    lib.spice_sxform.argtypes = [c_ctx, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_double, c_double_p]
    lib.spice_sxform.restype = None
    lib.spice_m2q.argtypes = [c_ctx, c_double_p, c_double_p]
    lib.spice_m2q.restype = None
    lib.spice_sce2s.argtypes = [c_ctx, c_i32, ctypes.c_double, c_i32, ctypes.c_char_p]
    lib.spice_sce2s.restype = None
    lib.spice_sce2c.argtypes = [c_ctx, c_i32, ctypes.c_double, c_double_p]
    lib.spice_sce2c.restype = None
    lib.spice_sce2t.argtypes = [c_ctx, c_i32, ctypes.c_double, c_double_p]
    lib.spice_sce2t.restype = None
    lib.spice_scdecd.argtypes = [c_ctx, c_i32, ctypes.c_double, c_i32, ctypes.c_char_p]
    lib.spice_scdecd.restype = None
    lib.spice_sce2s_batch.argtypes = [c_ctx, c_i32, c_i32, c_double_p, c_i32, ctypes.c_char_p]
    lib.spice_sce2s_batch.restype = c_i32
    lib.spice_ckgp.argtypes = [c_ctx, c_i32, ctypes.c_double, ctypes.c_double, ctypes.c_char_p, c_double_p, c_double_p, c_i32_p]
    lib.spice_ckgp.restype = None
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


def run_parity_checks(lib_path: Path, data_dir: Path) -> int:
    import spiceypy as sp

    lib = load_libspicectx(lib_path)
    ctx = lib.spice_ctx_new()
    assert ctx

    try:
        kernels = [
            data_dir / "generic/lsk/naif0012.tls",
            data_dir / "generic/pck/pck00010.tpc",
            *sorted((data_dir / "generic/pck").glob("*.bpc")),
            data_dir / "generic/fk/heliospheric.tf",
            data_dir / "generic/fk/geomagnetic.tf",
            data_dir / "generic/ck/geomagnetic.bc",
            data_dir / "generic/sclk/tdt_shifted.tsc",
            data_dir / "generic/spk/de430.bsp",
            data_dir / "kernels/sdo/fk/sdo.tf",
            data_dir / "kernels/sdo/spk/sdo.bsp",
            data_dir / "kernels/stereo/fk/stereo_ids.tf",
            data_dir / "kernels/stereo/fk/stereo_rtn.tf",
            data_dir / "kernels/stereo/spk/sta.bsp",
            *sorted((data_dir / "kernels/solo/fk").glob("*.tf")),
            *sorted((data_dir / "kernels/solo/sclk").glob("*.tsc")),
            *sorted((data_dir / "kernels/solo/spk").glob("*.bsp")),
            *sorted((data_dir / "kernels/solo/ck").glob("*.bc")),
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

        # 2. Ephemerides (6D state + 3D position) across SPK types, PCK, and dynamic frames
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
            (-144, 10, "SOLO_HCI", "NONE"),
            (-144, 10, "SOLO_HEE", "NONE"),
            (-144, 10, "SOLO_SUN_RTN", "NONE"),
            (-144, 10, "SOLO_ORBIT_NORM", "NONE"),
            (-144, 10, "SOLO_VSO", "NONE"),
            (399, 10, "SOLO_IAU_SUN_2009", "NONE"),
            (399, 10, "IAU_SUN", "NONE"),
            (399, 10, "IAU_EARTH", "NONE"),
            (399, 10, "SUN_ARIES_ECL", "NONE"),
        ]
        for pass_idx in range(2):
            et_i = et + pass_idx * 3600.0
            for targ, obs, ref, abcorr in cases:
                st_ref, lt_ref = sp.spkez(targ, et_i, ref, abcorr, obs)
                st_got = (ctypes.c_double * 6)()
                lt_got = ctypes.c_double()
                lib.spice_spkez(ctx, targ, et_i, ref.encode(), abcorr.encode(), obs, st_got, ctypes.byref(lt_got))
                assert not lib.spice_failed(ctx)
                assert_vec_exact(st_got[:3], st_ref[:3], f"spkez pos (pass {pass_idx}) {(targ, ref, abcorr)}")
                assert_vec_exact(st_got[3:], st_ref[3:], f"spkez vel (pass {pass_idx}) {(targ, ref, abcorr)}")
                assert_vec_exact([lt_got.value], [lt_ref], f"spkez lt (pass {pass_idx}) {(targ, ref, abcorr)}")

                pos_ref, ltp_ref = sp.spkezp(targ, et_i, ref, abcorr, obs)
                pos_got = (ctypes.c_double * 3)()
                ltp_got = ctypes.c_double()
                lib.spice_spkezp(ctx, targ, et_i, ref.encode(), abcorr.encode(), obs, pos_got, ctypes.byref(ltp_got))
                assert not lib.spice_failed(ctx)
                assert_vec_exact(pos_got, pos_ref, f"spkezp pos (pass {pass_idx}) {(targ, ref, abcorr)}")
                assert_vec_exact([ltp_got.value], [ltp_ref], f"spkezp lt (pass {pass_idx}) {(targ, ref, abcorr)}")

                v_in = (ctypes.c_double * 3)(*pos_ref)
                a, b, c = ctypes.c_double(), ctypes.c_double(), ctypes.c_double()
                for fn_name, sp_fn in (
                    ("reclat", sp.reclat),
                    ("recrad", sp.recrad),
                    ("recsph", sp.recsph),
                    ("reccyl", sp.reccyl),
                ):
                    getattr(lib, f"spice_{fn_name}")(ctx, v_in, ctypes.byref(a), ctypes.byref(b), ctypes.byref(c))
                    assert not lib.spice_failed(ctx)
                    assert_vec_exact([a.value, b.value, c.value], sp_fn(pos_ref), f"{fn_name} {(targ, ref)}")

        # 3. Frame transforms (3x3 pxform + 6x6 sxform + m2q)
        frame_pairs = [
            ("J2000", "HEEQ"),
            ("J2000", "HEE"),
            ("J2000", "HCI"),
            ("J2000", "GSE"),
            ("J2000", "GEORTN"),
            ("J2000", "ECLIPDATE"),
            ("J2000", "SOLO_HCI"),
            ("J2000", "SUN_INERTIAL"),
            ("J2000", "SOLO_GAE"),
            ("J2000", "SUN_ARIES_ECL"),
            ("J2000", "SOLO_HEE"),
            ("J2000", "SOLO_HEEQ"),
            ("J2000", "SUN_EARTH_CEQU"),
            ("J2000", "SOLO_SUN_RTN"),
            ("J2000", "SOLO_SOLAR_MHP"),
            ("J2000", "SOLO_ORBIT_NORM"),
            ("J2000", "SOLO_VSO"),
            ("J2000", "SOLO_IAU_SUN_2009"),
            ("J2000", "IAU_SUN"),
            ("J2000", "IAU_EARTH"),
            ("J2000", "ITRF93"),
            ("SOLO_SRF", "SOLO_HGA_URF"),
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
                assert_vec_exact(m_got, m_ref.flatten(), f"pxform (pass {pass_idx}) {f1}->{f2}")

                sx_ref = sp.sxform(f1, f2, et_i)
                sx_got = (ctypes.c_double * 36)()
                lib.spice_sxform(ctx, f1.encode(), f2.encode(), et_i, sx_got)
                assert not lib.spice_failed(ctx)
                assert_vec_exact(sx_got, sx_ref.flatten(), f"sxform (pass {pass_idx}) {f1}->{f2}")

                q_ref = sp.m2q(m_ref)
                q_got = (ctypes.c_double * 4)()
                lib.spice_m2q(ctx, m_got, q_got)
                assert not lib.spice_failed(ctx)
                assert_vec_exact(q_got, q_ref, f"m2q {f1}->{f2}")

        # 4. Spacecraft clock (SCLK) & CK pointing (cold + warm + batch)
        sclk_ets = [et + i * 1800.0 for i in range(12)]
        et_arr = (ctypes.c_double * len(sclk_ets))(*sclk_ets)
        stride = 64
        batch_buf = ctypes.create_string_buffer(len(sclk_ets) * stride)
        rc_b = lib.spice_sce2s_batch(ctx, -144, len(sclk_ets), et_arr, stride, batch_buf)
        assert rc_b == 0 and not lib.spice_failed(ctx)
        for idx, et_i in enumerate(sclk_ets):
            sclk_ref = sp.sce2s(-144, et_i)
            sbuf = ctypes.create_string_buffer(64)
            lib.spice_sce2s(ctx, -144, et_i, 64, sbuf)
            assert not lib.spice_failed(ctx)
            assert sbuf.value.decode() == sclk_ref, f"sce2s mismatch[{idx}]: {sbuf.value} vs {sclk_ref}"
            b_str = batch_buf.raw[idx * stride : (idx + 1) * stride].split(b"\x00", 1)[0].decode()
            assert b_str == sclk_ref, f"sce2s_batch mismatch[{idx}]: {b_str} vs {sclk_ref}"

            sc_c_ref = sp.sce2c(-144, et_i)
            sc_c_got = ctypes.c_double()
            lib.spice_sce2c(ctx, -144, et_i, ctypes.byref(sc_c_got))
            assert not lib.spice_failed(ctx)
            assert_vec_exact([sc_c_got.value], [sc_c_ref], f"sce2c[{idx}]")

            sc_t_ref = sp.sce2t(-144, et_i)
            sc_t_got = ctypes.c_double()
            lib.spice_sce2t(ctx, -144, et_i, ctypes.byref(sc_t_got))
            assert not lib.spice_failed(ctx)
            assert_vec_exact([sc_t_got.value], [sc_t_ref], f"sce2t[{idx}]")

            dec_ref = sp.scdecd(-144, sc_t_ref)
            lib.spice_scdecd(ctx, -144, sc_t_ref, 64, sbuf)
            assert not lib.spice_failed(ctx)
            assert sbuf.value.decode() == dec_ref, f"scdecd mismatch[{idx}]: {sbuf.value} vs {dec_ref}"

            # CK Type 3 direct-mmap ckr03 parity via ckgp (also exercises monotonic hint)
            cm_ref, clk_ref = sp.ckgp(-144000, sc_c_ref, 0.0, "J2000")
            cm_got = (ctypes.c_double * 9)()
            clk_got = ctypes.c_double()
            fnd_got = ctypes.c_int()
            lib.spice_ckgp(ctx, -144000, sc_c_ref, 0.0, b"J2000", cm_got, ctypes.byref(clk_got), ctypes.byref(fnd_got))
            assert not lib.spice_failed(ctx) and fnd_got.value == 1
            assert_vec_exact(cm_got, cm_ref.flatten(), f"ckgp SOLO_SRF[{idx}]")
            assert_vec_exact([clk_got.value], [clk_ref], f"ckgp clkout[{idx}]")

        # 4b. Forward + backward multi-epoch sweep over SPK Type 13 (STA), SPK Type 19 (SOLO),
        #     PCK Type 2 (ITRF93), and CK Type 3 (SOLO_SRF) to verify directory/hint transitions
        sweep_ets = [et + i * 300.0 for i in range(10)] + [et + i * 300.0 for i in range(9, -1, -1)]
        for idx, et_i in enumerate(sweep_ets):
            for targ in (-144, -234):
                st_ref, lt_ref = sp.spkez(targ, et_i, "J2000", "NONE", 10)
                st_got = (ctypes.c_double * 6)()
                lt_got = ctypes.c_double()
                lib.spice_spkez(ctx, targ, et_i, b"J2000", b"NONE", 10, st_got, ctypes.byref(lt_got))
                assert not lib.spice_failed(ctx)
                assert_vec_exact(st_got, st_ref, f"sweep spkez targ={targ}[{idx}]")
                assert_vec_exact([lt_got.value], [lt_ref], f"sweep lt targ={targ}[{idx}]")
            for f2 in ("ITRF93", "SOLO_SRF"):
                m_ref = sp.pxform("J2000", f2, et_i)
                m_got = (ctypes.c_double * 9)()
                lib.spice_pxform(ctx, b"J2000", f2.encode(), et_i, m_got)
                assert not lib.spice_failed(ctx)
                assert_vec_exact(m_got, m_ref.flatten(), f"sweep pxform {f2}[{idx}]")

        # 5. Pool invalidation check
        lib.spice_kclear(ctx)
        assert not lib.spice_failed(ctx)
        m_after = (ctypes.c_double * 9)()
        lib.spice_pxform(ctx, b"J2000", b"HEEQ", et, m_after)
        assert lib.spice_failed(ctx) != 0
        lib.spice_reset(ctx)

        sp.kclear()
        print(
            "OK: Exact 0.0 (0-ULP) parity with stock NAIF CSPICE (-ffp-contract=off) across all frames "
            "(HEEQ, HEE, HCI, GSE, GEORTN, ECLIPDATE, STAHGRTN, IAU_SUN, IAU_EARTH, SOLO_*) "
            "+ coordinates + SCLK + pool invalidation!"
        )
        return 0
    finally:
        lib.spice_ctx_free(ctx)


def main() -> int:
    if len(sys.argv) < 2:
        raise SystemExit(
            "Usage: SPICE_TEST_DATA_DIR=/path/to/kernels python3 test_parity_vs_stock_cspice.py <libspicectx> [kernel_dir]"
        )
    lib_path = Path(sys.argv[1])
    data_dir = resolve_data_dir()

    if not os.environ.get("CSPICE_SHARED_LIB"):
        with tempfile.TemporaryDirectory(prefix="spice_ctx_stock_") as td:
            stock_lib = build_temp_stock_cspice(Path(td))
            env = os.environ.copy()
            env["CSPICE_SHARED_LIB"] = str(stock_lib)
            return subprocess.run(
                [sys.executable, __file__, str(lib_path), str(data_dir)],
                env=env,
            ).returncode

    return run_parity_checks(lib_path, data_dir)


if __name__ == "__main__":
    raise SystemExit(main())
