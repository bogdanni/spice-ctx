#!/usr/bin/env python3
"""Build, verify, and package reproducible LTO libspicectx shared libraries.

Supports six release targets:
  - macos-arm64, macos-x64   (Apple Clang, ThinLTO, macOS 13.0, stripped)
  - linux-x64,   linux-arm64 (manylinux2014 GCC, LTO, glibc <= 2.17, stripped)
  - windows-x64, windows-arm64 (LLVM-MinGW UCRT Clang, ThinLTO, PE 5.2, static runtime, stripped)
"""

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

PLATFORMS = {
    "macos-arm64": ("macos-arm64", "libspicectx.dylib"),
    "macos-x64": ("macos-amd64", "libspicectx.dylib"),
    "linux-x64": ("linux-amd64", "libspicectx.so"),
    "linux-arm64": ("linux-arm64", "libspicectx.so"),
    "windows-x64": ("windows-amd64", "spicectx.dll"),
    "windows-arm64": ("windows-arm64", "spicectx.dll"),
}

MACOS_MINIMUM = "13.0"

def required_exports(build_dir: Path) -> frozenset[str]:
    pat = re.compile(r"^\s*SPICE_CTX_API\b[^;(]*?\b([A-Za-z_]\w*)\s*\(", re.MULTILINE)
    headers = [
        ROOT / "api" / "spice_ctx.h",
        build_dir / "generated-wrappers" / "public_include" / "spice_ctx_api.h",
    ]
    api_syms: set[str] = set()
    for h in headers:
        if not h.is_file():
            raise FileNotFoundError(f"Expected generated public header at {h}")
        api_syms.update(pat.findall(h.read_text(encoding="utf-8")))
    # Independent sanity bound against full CSPICE N0067 (651) + 3 lifecycle + 9 batch = 663
    if len(api_syms) != 663:
        raise ValueError(f"Expected 663 SPICE_CTX_API exports (651 CSPICE + 3 lifecycle + 9 batch), found {len(api_syms)}")
    return frozenset(api_syms)


def cmd_output(*command: str) -> str:
    return subprocess.check_output(command, text=True).strip()


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def can_execute_target(target: str) -> bool:
    sys_name = platform.system()
    mach = platform.machine().lower()
    if target == "macos-arm64":
        return sys_name == "Darwin" and mach in ("arm64", "aarch64")
    if target == "macos-x64":
        return sys_name == "Darwin" and mach in ("x86_64", "amd64")
    if target == "linux-x64":
        return sys_name == "Linux" and mach in ("x86_64", "amd64")
    if target == "linux-arm64":
        return sys_name == "Linux" and mach in ("aarch64", "arm64")
    if target == "windows-x64":
        return sys_name == "Windows" and mach in ("amd64", "x86_64")
    if target == "windows-arm64":
        return sys_name == "Windows" and mach in ("arm64", "aarch64")
    return False


def verify_exports(actual: set[str], target: str, build_dir: Path) -> None:
    expected = required_exports(build_dir)
    missing = sorted(expected - actual)
    extra = sorted(actual - expected)
    if missing or extra:
        raise ValueError(f"{target} export mismatch. Missing: {missing}. Extra: {extra}.")


def check_macos(library: Path, target: str, build_dir: Path) -> int:
    architecture = "arm64" if target == "macos-arm64" else "x86_64"
    if cmd_output("lipo", "-archs", str(library)) != architecture:
        raise ValueError(f"Unexpected macOS architecture for {target}: {cmd_output('lipo', '-archs', str(library))}")
    headers = cmd_output("otool", "-l", str(library))
    if not re.search(rf"\bminos\s+{re.escape(MACOS_MINIMUM)}\b", headers):
        raise ValueError(f"Library must target macOS {MACOS_MINIMUM}")
    if not re.search(r"\bnlocalsym\s+0\b", headers):
        raise ValueError("macOS Release library must be stripped of local symbols (nlocalsym == 0)")
    deps_lines = cmd_output("otool", "-L", str(library)).splitlines()[2:]
    deps = {line.strip().split()[0] for line in deps_lines if line.strip()}
    unexpected = deps - {"/usr/lib/libSystem.B.dylib"}
    if unexpected:
        raise ValueError(f"Unexpected macOS dynamic dependencies: {sorted(unexpected)}")
    raw_syms = cmd_output("nm", "-gUj", str(library)).splitlines()
    exports = {s.removeprefix("_") for s in raw_syms if s}
    verify_exports(exports, target, build_dir)
    return len(exports)


def check_linux(library: Path, target: str, build_dir: Path) -> int:
    architecture = "AArch64" if target == "linux-arm64" else "Advanced Micro Devices X86-64"
    header = cmd_output("readelf", "-h", str(library))
    if not re.search(rf"Machine:\s+{architecture}\b", header) or not re.search(r"Class:\s+ELF64\b", header):
        raise ValueError(f"Library architecture does not match {target}")
    versions = cmd_output("readelf", "--version-info", str(library))
    requirements = re.findall(r"\bGLIBC_(\d+)\.(\d+)(?:\.(\d+))?", versions)
    if not requirements or any(tuple(int(v or 0) for v in ver) > (2, 17, 0) for ver in requirements):
        raise ValueError("Library requires glibc newer than 2.17; build in manylinux2014")
    dependencies = set(re.findall(r"\(NEEDED\).*?\[(.*?)\]", cmd_output("readelf", "-d", str(library))))
    allowed = {"libc.so.6", "libm.so.6", "libpthread.so.0", "ld-linux-x86-64.so.2", "ld-linux-aarch64.so.1"}
    unexpected = dependencies - allowed
    if unexpected:
        raise ValueError(f"Unexpected Linux dynamic dependencies: {sorted(unexpected)}")
    if ".symtab" in cmd_output("readelf", "-SW", str(library)):
        raise ValueError("Linux Release library must be stripped (.symtab present)")
    raw_syms = cmd_output("nm", "-D", "--defined-only", "-P", str(library)).splitlines()
    elf_builtins = {"_init", "_fini", "__bss_start", "_edata", "_end"}
    exports = {line.split()[0] for line in raw_syms if line.strip()} - elf_builtins
    verify_exports(exports, target, build_dir)
    return len(exports)


def check_windows(library: Path, target: str, readobj: Path, build_dir: Path) -> int:
    machine = "ARM64" if target == "windows-arm64" else "AMD64"
    headers = cmd_output(str(readobj), "--file-headers", "--coff-imports", str(library))
    if (
        not re.search(rf"\bMachine: IMAGE_FILE_MACHINE_{machine}\b", headers)
        or not re.search(r"MajorSubsystemVersion:\s+5\b", headers)
        or not re.search(r"MinorSubsystemVersion:\s+2\b", headers)
    ):
        raise ValueError(f"Expected {target} DLL ({machine}) with PE subsystem version 5.2")
    if (
        not re.search(r"(?m)^\s*SymbolCount:\s+0$", headers)
        or not re.search(r"(?m)^\s*DebugRVA:\s+0x0$", headers)
        or not re.search(r"(?m)^\s*DebugSize:\s+0x0$", headers)
    ):
        raise ValueError("Windows Release DLL must be stripped at link time (no symbol table or debug dir)")
    if re.search(
        r"(?im)^\s*Name:\s*(?:libgcc|libstdc\+\+|libwinpthread|libc\+\+|libunwind|MSVCP|VCRUNTIME).*\.dll$",
        headers,
    ):
        raise ValueError("Windows DLL must link compiler runtimes statically")
    export_dump = cmd_output(str(readobj), "--coff-exports", str(library))
    exports = set(re.findall(r"^[ \t]*Name:\s+(\S+)$", export_dump, re.MULTILINE))
    verify_exports(exports, target, build_dir)
    return len(exports)


def smoke_test_ctypes(library: Path) -> str:
    script = (
        "import ctypes, math, sys\n"
        "lib = ctypes.CDLL(sys.argv[1])\n"
        "lib.spice_ctx_new.restype = ctypes.c_void_p\n"
        "lib.spice_ctx_clone.argtypes = [ctypes.c_void_p]\n"
        "lib.spice_ctx_clone.restype = ctypes.c_void_p\n"
        "lib.spice_ctx_free.argtypes = [ctypes.c_void_p]\n"
        "lib.spice_ctx_free.restype = None\n"
        "lib.spice_failed.argtypes = [ctypes.c_void_p]\n"
        "lib.spice_failed.restype = ctypes.c_int32\n"
        "lib.spice_tkvrsn.argtypes = [ctypes.c_void_p, ctypes.c_char_p]\n"
        "lib.spice_tkvrsn.restype = ctypes.c_char_p\n"
        "lib.spice_pi.argtypes = [ctypes.c_void_p]\n"
        "lib.spice_pi.restype = ctypes.c_double\n"
        "lib.spice_pdpool.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int32, ctypes.POINTER(ctypes.c_double)]\n"
        "lib.spice_pdpool.restype = None\n"
        "lib.spice_gdpool.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int32, ctypes.c_int32, "
        "ctypes.POINTER(ctypes.c_int32), ctypes.POINTER(ctypes.c_double), ctypes.POINTER(ctypes.c_int32)]\n"
        "lib.spice_gdpool.restype = None\n"
        "lib.spice_reclat.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_double), "
        "ctypes.POINTER(ctypes.c_double), ctypes.POINTER(ctypes.c_double), ctypes.POINTER(ctypes.c_double)]\n"
        "lib.spice_reclat.restype = None\n"
        "ctx = lib.spice_ctx_new()\n"
        "assert ctx\n"
        "v = lib.spice_tkvrsn(ctx, b'TOOLKIT').decode('ascii')\n"
        "assert v == 'CSPICE_N0067', v\n"
        "assert abs(lib.spice_pi(ctx) - math.pi) < 1e-15\n"
        "val = (ctypes.c_double * 1)(42.5)\n"
        "lib.spice_pdpool(ctx, b'SPICE_CTX_SMOKE', 1, val)\n"
        "assert not lib.spice_failed(ctx)\n"
        "clone = lib.spice_ctx_clone(ctx)\n"
        "assert clone\n"
        "fresh = lib.spice_ctx_new()\n"
        "assert fresh\n"
        "n = ctypes.c_int32(0); out = (ctypes.c_double * 1)(0.0); found = ctypes.c_int32(0)\n"
        "lib.spice_gdpool(fresh, b'SPICE_CTX_SMOKE', 0, 1, ctypes.byref(n), out, ctypes.byref(found))\n"
        "assert not lib.spice_failed(fresh) and found.value == 0\n"
        "lib.spice_gdpool(clone, b'SPICE_CTX_SMOKE', 0, 1, ctypes.byref(n), out, ctypes.byref(found))\n"
        "assert not lib.spice_failed(clone) and found.value == 1 and out[0] == 42.5\n"
        "vec = (ctypes.c_double * 3)(0.0, 1.0, 0.0)\n"
        "r = ctypes.c_double(); lon = ctypes.c_double(); lat = ctypes.c_double()\n"
        "lib.spice_reclat(clone, vec, ctypes.byref(r), ctypes.byref(lon), ctypes.byref(lat))\n"
        "assert abs(r.value - 1.0) < 1e-15 and abs(lon.value - math.pi / 2.0) < 1e-15 and abs(lat.value) < 1e-15\n"
        "lib.spice_ctx_free(fresh)\n"
        "lib.spice_ctx_free(clone)\n"
        "lib.spice_ctx_free(ctx)\n"
        "print(v)\n"
    )
    return cmd_output(sys.executable, "-c", script, str(library))


def git_revision() -> tuple[str, bool | None]:
    env_rev = os.environ.get("SOURCE_REVISION")
    try:
        rev = cmd_output("git", "-C", str(ROOT), "rev-parse", "HEAD")
        dirty = bool(cmd_output("git", "-C", str(ROOT), "-c", "core.fsmonitor=false", "status", "--porcelain"))
        return rev, dirty
    except Exception:
        return (env_rev or "unknown"), None


def build_target(target: str, output_dir: Path, skip_tests: bool) -> None:
    resource, lib_name = PLATFORMS[target]
    system, arch = target.split("-")
    host_sys = platform.system()
    host_mach = platform.machine().lower()

    cmake_opts: list[str] = []
    readobj: Path | None = None

    if system == "macos":
        if host_sys != "Darwin":
            raise SystemExit("macOS builds require macOS")
        osx_arch = "arm64" if arch == "arm64" else "x86_64"
        cmake_opts.extend([
            f"-DCMAKE_OSX_ARCHITECTURES={osx_arch}",
            f"-DCMAKE_OSX_DEPLOYMENT_TARGET={MACOS_MINIMUM}",
        ])
        if shutil.which("ninja"):
            cmake_opts.extend(["-G", "Ninja"])
    elif system == "linux":
        allowed_mach = ("aarch64", "arm64") if arch == "arm64" else ("x86_64", "amd64")
        if host_sys != "Linux" or host_mach not in allowed_mach:
            raise SystemExit(f"{target} builds require a matching Linux host")
        if shutil.which("ninja"):
            cmake_opts.extend(["-G", "Ninja"])
    else:
        if host_sys != "Windows":
            raise SystemExit("Windows builds require Windows")
        llvm_mingw = os.environ.get("LLVM_MINGW_ROOT")
        if not llvm_mingw:
            raise SystemExit("Set LLVM_MINGW_ROOT to an unpacked LLVM-MinGW UCRT toolchain")
        tools = Path(llvm_mingw).resolve() / "bin"
        processor = "aarch64" if arch == "arm64" else "x86_64"
        triplet = f"{processor}-w64-mingw32"
        readobj = tools / "llvm-readobj.exe"
        cmake_opts.extend([
            "-G", "Ninja",
            "-DCMAKE_SYSTEM_NAME=Windows",
            f"-DCMAKE_SYSTEM_PROCESSOR={processor}",
            f"-DCMAKE_C_COMPILER={(tools / f'{triplet}-clang.exe').as_posix()}",
        ])

    destination = output_dir.resolve()
    destination.mkdir(parents=True, exist_ok=True)
    build_dir = destination / f"{target}-build"
    if build_dir.exists():
        shutil.rmtree(build_dir)

    parallel = os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL", str(min(os.cpu_count() or 1, 8)))
    commands: list[list[str]] = []

    def run(cmd: list[str], log_path: Path | None = None) -> None:
        commands.append(cmd)
        if log_path is None:
            subprocess.run(cmd, check=True)
            return
        with log_path.open("wb") as fh:
            res = subprocess.run(cmd, stdout=fh, stderr=subprocess.STDOUT)
        sys.stdout.write(log_path.read_text(encoding="utf-8", errors="replace"))
        sys.stdout.flush()
        res.check_returncode()

    # Configure & build Release with LTO enabled (default in CMakeLists.txt)
    run([
        "cmake", "-S", str(ROOT), "-B", str(build_dir),
        "-DCMAKE_BUILD_TYPE=Release",
        *cmake_opts,
    ])
    targets = ["spicectx_shared"] if skip_tests else ["spicectx_shared", "test_concurrency"]
    run(["cmake", "--build", str(build_dir), "--target", *targets, "--parallel", parallel])

    library = build_dir / lib_name
    if not library.is_file():
        raise FileNotFoundError(f"Expected built library at {library}")

    logs_dir = destination / "validation" / target
    artifact_dir = destination / "artifacts" / target
    for p in (logs_dir, artifact_dir):
        if p.exists():
            shutil.rmtree(p)
    logs_dir.mkdir(parents=True)

    # Run native self-contained test suite when host matches target architecture
    tests_run: list[str] = []
    if not skip_tests and can_execute_target(target):
        run(
            ["ctest", "--test-dir", str(build_dir), "-R", "test_concurrency", "--output-on-failure", "-V"],
            log_path=logs_dir / "ctest.log",
        )
        tests_run.append("test_concurrency")

    # Verify binary architecture, OS/glibc/PE baseline, stripping, static runtime, and exports
    if system == "macos":
        export_count = check_macos(library, target, build_dir)
    elif system == "linux":
        export_count = check_linux(library, target, build_dir)
    else:
        assert readobj is not None
        export_count = check_windows(library, target, readobj, build_dir)

    toolkit_version = None
    if can_execute_target(target):
        toolkit_version = smoke_test_ctypes(library)
        tests_run.append("ctypes_smoke")

    # Stage per-platform library + full artifact bundle
    staged = destination / resource / lib_name
    staged.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(library, staged)

    upstream_manifest = json.loads((ROOT / "upstream.json").read_text(encoding="utf-8"))
    compiler_desc = (build_dir / "compiler.txt").read_text(encoding="utf-8").strip()
    lib_sha = sha256_file(staged)
    record = {
        "platform": target,
        "resource": resource,
        "library": lib_name,
        "upstream": upstream_manifest,
        "cmake": cmd_output("cmake", "--version").splitlines()[0],
        "compiler": compiler_desc,
        "exports": export_count,
        "bytes": staged.stat().st_size,
        "sha256": lib_sha,
        "toolkit_version": toolkit_version,
        "commands": commands,
    }
    if system == "linux":
        record["libc"] = cmd_output("getconf", "GNU_LIBC_VERSION")

    (destination / "builds.json").write_text(json.dumps([record], indent=2) + "\n", encoding="utf-8")

    artifact_dir.mkdir(parents=True)
    shutil.copy2(staged, artifact_dir / lib_name)
    inc_dir = artifact_dir / "include"
    inc_dir.mkdir(parents=True)
    shutil.copy2(ROOT / "api" / "spice_ctx.h", inc_dir / "spice_ctx.h")
    pub_inc = build_dir / "generated-wrappers" / "public_include"
    for hdr in sorted(pub_inc.glob("*.h")):
        shutil.copy2(hdr, inc_dir / hdr.name)
    shutil.copy2(ROOT / "LICENSE", artifact_dir / "LICENSE")
    shutil.copy2(ROOT / "THIRD_PARTY_NOTICES.md", artifact_dir / "THIRD_PARTY_NOTICES.md")
    (artifact_dir / "builds.json").write_text(json.dumps([record], indent=2) + "\n", encoding="utf-8")

    rev, dirty = git_revision()
    on_actions = os.environ.get("GITHUB_ACTIONS") == "true"
    validation = {
        "status": "passed",
        "platform": target,
        "binary_sha256": lib_sha,
        "exports": export_count,
        "toolkit_version": toolkit_version,
        "source_revision": rev,
        "source_dirty": dirty,
        "tests": tests_run,
        "host": {
            "system": platform.system(),
            "machine": platform.machine(),
            "release": platform.release(),
        },
        "workflow_commit": os.environ.get("WORKFLOW_COMMIT"),
        "workflow_ref": os.environ.get("WORKFLOW_REF"),
        "run_url": (
            f"{os.environ['GITHUB_SERVER_URL']}/{os.environ['GITHUB_REPOSITORY']}/actions/runs/{os.environ['GITHUB_RUN_ID']}"
            if on_actions
            else None
        ),
    }
    (artifact_dir / "validation.json").write_text(json.dumps(validation, indent=2) + "\n", encoding="utf-8")
    for log_file in sorted(logs_dir.iterdir()):
        shutil.copy2(log_file, artifact_dir / log_file.name)

    checksums = [
        f"{sha256_file(p)}  {p.name}"
        for p in sorted(artifact_dir.iterdir())
        if p.is_file()
    ]
    (artifact_dir / "SHA256SUMS").write_text("\n".join(checksums) + "\n", encoding="utf-8")

    print(
        f"Built & verified {target}: {staged} "
        f"({staged.stat().st_size:,} bytes, {export_count} exports, sha256={lib_sha[:16]}...)",
        flush=True,
    )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("target", choices=sorted(PLATFORMS))
    ap.add_argument("--output", type=Path, required=True, help="Output directory for build and artifacts")
    ap.add_argument("--skip-tests", action="store_true", help="Skip building/running test_concurrency")
    args = ap.parse_args()
    build_target(args.target, args.output, args.skip_tests)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
