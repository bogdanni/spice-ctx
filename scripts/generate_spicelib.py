#!/usr/bin/env python3
"""Build host f2c tool, run f2c -a -A on SPICELIB, and hoist SpiceContext."""

import argparse
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def generate_f2c_headers(f2c_build: Path) -> None:
    """Generate tokdefs.h (from tokens) and Windows sysdep.hd if absent."""
    tokdefs = f2c_build / "tokdefs.h"
    tokens_file = f2c_build / "tokens"
    if not tokdefs.exists() and tokens_file.is_file():
        lines = []
        for idx, raw in enumerate(tokens_file.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            tok = raw.strip()
            if tok:
                lines.append(f"#define {tok} {idx}\n")
        tokdefs.write_text("".join(lines), encoding="utf-8")
    sysdep_hd = f2c_build / "sysdep.hd"
    if os.name == "nt" and not sysdep_hd.exists():
        sysdep_hd.write_text("#define NO_MKDTEMP\n#define NO_MKSTEMP\n", encoding="utf-8")


def build_f2c(f2c_src: Path, f2c_build: Path, cc: str) -> Path:
    exe = f2c_build / ("f2c.exe" if os.name == "nt" else "f2c")
    src_sha_file = f2c_src.parent / ".sha256"
    src_sig = src_sha_file.read_text(encoding="utf-8").strip() if src_sha_file.is_file() else ""
    want_stamp = f"{src_sig}|{cc}\n"
    stamp_file = f2c_build / ".f2c-stamp"
    if exe.is_file() and stamp_file.is_file() and stamp_file.read_text(encoding="utf-8") == want_stamp:
        return exe
    shutil.rmtree(f2c_build, ignore_errors=True)
    f2c_build.mkdir(parents=True, exist_ok=True)
    for item in f2c_src.iterdir():
        dst = f2c_build / item.name
        if item.is_file():
            shutil.copy2(item, dst)

    generate_f2c_headers(f2c_build)

    if os.name == "nt":
        cc_low = Path(cc).name.lower()
        if "cl" in cc_low and "clang" not in cc_low:
            res = subprocess.run(
                ["nmake", "/NOLOGO", "-f", "makefile.vc", "f2c.exe"],
                cwd=f2c_build,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
            )
            if res.returncode != 0:
                sys.stderr.write(f"nmake f2c.exe failed:\n{res.stderr}\n")
                raise subprocess.CalledProcessError(res.returncode, res.args, stderr=res.stderr)
            stamp_file.write_text(want_stamp, encoding="utf-8")
            return exe
        # Clang / LLVM-MinGW / MinGW GCC on Windows: compile f2c directly without make
        srcs = [
            "main.c", "init.c", "gram.c", "lex.c", "proc.c", "equiv.c", "data.c",
            "format.c", "expr.c", "exec.c", "intr.c", "io.c", "misc.c", "error.c",
            "mem.c", "names.c", "output.c", "p1output.c", "pread.c", "put.c",
            "putpcc.c", "vax.c", "formatdata.c", "parse_args.c", "niceprintf.c",
            "cds.c", "sysdep.c", "version.c",
        ]
        res = subprocess.run(
            [
                cc, "-O2", "-DNO_LONG_LONG", "-Wno-deprecated-non-prototype",
                "-Wno-implicit-function-declaration", "-Wno-implicit-int",
                "-Wno-incompatible-function-pointer-types", "-Wno-int-conversion",
                "-Wno-dangling-else", "-Wno-return-type", "-Wno-parentheses",
                "-o", str(exe), *srcs,
            ],
            cwd=f2c_build,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
        )
        if res.returncode != 0:
            sys.stderr.write(f"Building f2c.exe with {cc} failed:\n{res.stderr}\n")
            raise subprocess.CalledProcessError(res.returncode, res.args, stderr=res.stderr)
        stamp_file.write_text(want_stamp, encoding="utf-8")
        return exe

    cflags = (
        "-O2 -Wno-deprecated-non-prototype -Wno-implicit-function-declaration "
        "-Wno-implicit-int -Wno-return-type -Wno-parentheses"
    )
    res = subprocess.run(
        ["make", "-f", "makefile.u", f"CC={cc}", f"CFLAGS={cflags}", "f2c"],
        cwd=f2c_build,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    if res.returncode != 0:
        sys.stderr.write(f"Building f2c with {cc} failed:\n{res.stderr}\n")
        raise subprocess.CalledProcessError(res.returncode, res.args, stderr=res.stderr)
    stamp_file.write_text(want_stamp, encoding="utf-8")
    return exe


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--f2c-src", type=Path, required=True)
    ap.add_argument("--fortran-dir", type=Path, required=True)
    ap.add_argument("--cspice-src", type=Path, required=True)
    ap.add_argument("--work-dir", type=Path, required=True)
    ap.add_argument("--cc", default="cc")
    ap.add_argument("--stamp-hash", default="ok")
    args = ap.parse_args()

    f2c_build = args.work_dir / "f2c-host"
    f2c_a_dir = args.work_dir / "f2c-a"
    gen_dir = args.work_dir / "generated"
    stamp_path = gen_dir / ".stamp"
    if stamp_path.exists():
        stamp_path.unlink()

    f2c_exe = build_f2c(args.f2c_src, f2c_build, args.cc)
    f2c_a_dir.mkdir(parents=True, exist_ok=True)

    f_files = sorted(args.fortran_dir.glob("*.f"))
    expected_c = {f.stem + ".c" for f in f_files}
    for stale in f2c_a_dir.glob("*.c"):
        if stale.name not in expected_c:
            stale.unlink()
    gen_src_dir = gen_dir / "src"
    if gen_src_dir.is_dir():
        for stale in gen_src_dir.glob("*.c"):
            if stale.name not in expected_c:
                stale.unlink()
    # Translate in parallel chunks.
    # f2c's sysdep.c:c_name() only splits path components on '/', so pass POSIX
    # forward-slash paths even on Windows. On Windows, also pass 1 file per
    # invocation (f2c's multi-file _spawnvp kludge spawns a subprocess per file
    # anyway and mishandles quoting) and run inside a scratch cwd so Windows
    # temp files never pollute the source directory.
    chunk_size = 1 if os.name == "nt" else 64
    chunks = [f_files[i : i + chunk_size] for i in range(0, len(f_files), chunk_size)]
    f2c_tmp_dir = args.work_dir / "f2c-tmp"
    f2c_tmp_dir.mkdir(parents=True, exist_ok=True)
    out_dir_arg = f2c_a_dir.as_posix()

    def run_chunk(batch: list[Path]) -> None:
        cmd = [str(f2c_exe), "-a", "-A", "-d", out_dir_arg, *[f.as_posix() for f in batch]]
        res = subprocess.run(
            cmd,
            cwd=f2c_tmp_dir,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
        )
        if res.returncode != 0:
            sys.stderr.write(f"f2c failed (rc={res.returncode}) on {[f.name for f in batch]}:\n{res.stderr}\n")
            raise subprocess.CalledProcessError(res.returncode, cmd, stderr=res.stderr)

    workers = min(os.cpu_count() or 4, len(chunks))
    try:
        with ThreadPoolExecutor(max_workers=workers) as pool:
            list(pool.map(run_chunk, chunks))
    finally:
        shutil.rmtree(f2c_tmp_dir, ignore_errors=True)

    subprocess.run(
        [
            sys.executable,
            str(ROOT / "translator" / "hoist_context.py"),
            "--input-dir",
            str(f2c_a_dir),
            "--output-dir",
            str(gen_dir),
        ],
        check=True,
    )

    subprocess.run(
        [
            sys.executable,
            str(ROOT / "translator" / "adapt_cspice_wrappers.py"),
            "--cspice-src",
            str(args.cspice_src),
            "--f2c-a-dir",
            str(f2c_a_dir),
            "--output-dir",
            str(args.work_dir / "generated-wrappers"),
        ],
        check=True,
    )

    (gen_dir / ".stamp").write_text(args.stamp_hash + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
