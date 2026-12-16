#!/usr/bin/env python3
"""Verify that compiled object files contain ZERO shared writable static/global data."""

import argparse
import platform
import subprocess
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("obj_dir", type=Path, help="Directory of .o files to inspect")
    args = ap.parse_args()

    objs = sorted(list(args.obj_dir.rglob("*.o")) + list(args.obj_dir.rglob("*.obj")))
    if not objs:
        raise SystemExit(f"No .o/.obj files found under {args.obj_dir}")

    is_macos = platform.system() == "Darwin"
    violations = []
    parsed_symbols = 0

    for i in range(0, len(objs), 200):
        batch = objs[i : i + 200]
        cmd = (
            ["nm", "-A", "-m", *[str(o) for o in batch]]
            if is_macos
            else ["nm", "-A", "-f", "sysv", *[str(o) for o in batch]]
        )
        res = subprocess.run(cmd, capture_output=True, text=True, check=True)
        for line in res.stdout.splitlines():
            if is_macos:
                if ": " not in line:
                    continue
                _, sym_part = line.split(": ", 1)
                if "(LTO," in sym_part:
                    raise SystemExit(
                        f"ERROR: {args.obj_dir} contains LLVM LTO bitcode ({line}); "
                        "run check_no_globals.py on non-LTO object files."
                    )
                if any(
                    tok in sym_part
                    for tok in ("__tsan", "__asan", "__sancov", "__llvm", "___asan", "__ubsan")
                ):
                    continue
                parsed_symbols += 1
                if "(__DATA,__mod_init_func)" in sym_part or "(__DATA,__const)" in sym_part:
                    continue
                if "(__DATA," in sym_part or "(__DATA_DIRTY," in sym_part or "(common)" in sym_part:
                    violations.append(line)
            else:
                # GNU nm -A -f sysv format:
                #   file.o:sym | value | class | type | size | line | section
                if "|" not in line:
                    continue
                cols = [c.strip() for c in line.split("|")]
                if len(cols) < 7:
                    continue
                sym_name = cols[0].rsplit(":", 1)[-1]
                if any(
                    tok in sym_name
                    for tok in ("__tsan", "__asan", "__sancov", "__llvm", "___asan", "__ubsan")
                ):
                    continue
                parsed_symbols += 1
                sym_class, sym_type, section = cols[2], cols[3], cols[6]
                if sym_type == "TLS" or section.startswith((".tdata", ".tbss")):
                    violations.append(line)
                    continue
                if section.startswith((".rodata", ".data.rel.ro", ".init_array", ".fini_array")):
                    continue
                if sym_class in ("d", "D", "b", "B", "c", "C", "g", "G", "s", "S", "v", "V", "u"):
                    violations.append(line)

    if parsed_symbols == 0:
        raise SystemExit(f"ERROR: Parsed 0 symbols from {len(objs)} object files in {args.obj_dir}")

    if violations:
        print(f"ERROR: Found {len(violations)} shared writable global/static symbols in {args.obj_dir}:")
        for v in violations[:40]:
            print(" ", v)
        return 1

    print(f"OK: Verified {len(objs)} object files ({parsed_symbols} symbols) in {args.obj_dir.name} have 0 shared writable globals.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
