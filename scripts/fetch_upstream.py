#!/usr/bin/env python3
"""Fetch and SHA-256 verify pinned upstream archives into .cache/upstream/."""

import hashlib
import json
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / ".cache" / "upstream"
MANIFEST = ROOT / "upstream.json"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def download(url: str, dest: Path, expected_sha256: str | None) -> str:
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_name(dest.name + ".part")
    max_attempts = 5
    for attempt in range(1, max_attempts + 1):
        print(f"Downloading {url} -> {dest.relative_to(ROOT)} (attempt {attempt}/{max_attempts})")
        try:
            with urllib.request.urlopen(url, timeout=180) as resp, part.open("wb") as out:
                shutil.copyfileobj(resp, out)
            break
        except (urllib.error.URLError, TimeoutError, OSError) as exc:
            part.unlink(missing_ok=True)
            if attempt == max_attempts:
                raise
            delay = min(30, 2 ** attempt)
            print(f"Transient download error ({exc}); retrying in {delay}s...", file=sys.stderr)
            time.sleep(delay)
    digest = sha256_file(part)
    if expected_sha256 and digest != expected_sha256:
        part.unlink(missing_ok=True)
        raise SystemExit(
            f"SHA-256 mismatch for downloaded {url}:\n"
            f"  expected: {expected_sha256}\n"
            f"  actual:   {digest}"
        )
    part.replace(dest)
    return digest


def extract(archive: Path, target_dir: Path, digest: str) -> None:
    stamp = target_dir / ".sha256"
    if target_dir.exists() and stamp.is_file() and stamp.read_text(encoding="utf-8").strip() == digest:
        return
    if target_dir.exists():
        shutil.rmtree(target_dir)
    tmp = target_dir.with_name(target_dir.name + ".tmp")
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True, exist_ok=True)
    print(f"Extracting {archive.name} -> {target_dir.relative_to(ROOT)}")
    if archive.suffix == ".zip":
        with zipfile.ZipFile(archive) as zf:
            zf.extractall(tmp)
    elif archive.name.endswith(".tar.Z"):
        subprocess.run(["tar", "-xzf", str(archive), "-C", str(tmp)], check=True)
    else:
        with tarfile.open(archive) as tf:
            if hasattr(tarfile, "data_filter"):
                tf.extractall(tmp, filter="data")
            else:
                tf.extractall(tmp)
    (tmp / ".sha256").write_text(digest + "\n", encoding="utf-8")
    tmp.replace(target_dir)


def main() -> int:
    record_hashes = "--record-hashes" in sys.argv[1:]
    selected = [a for a in sys.argv[1:] if not a.startswith("-")]
    manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))

    names = selected or list(manifest.keys())
    changed = False
    for name in names:
        if name not in manifest:
            raise SystemExit(f"Unknown upstream entry: {name}")
        entry = manifest[name]
        archive = CACHE / entry["filename"]
        expected = None if record_hashes else entry.get("sha256")
        if archive.is_file():
            digest = sha256_file(archive)
            if expected and digest != expected:
                print(f"Cached {archive.name} digest differs from upstream.json; re-downloading")
                archive.unlink(missing_ok=True)
                digest = download(entry["url"], archive, expected)
        else:
            digest = download(entry["url"], archive, expected)

        if record_hashes or not entry.get("sha256"):
            if entry.get("sha256") != digest:
                entry["sha256"] = digest
                changed = True
                print(f"Recorded sha256 for {name}: {digest}")

        extract(archive, CACHE / name, digest)

    if changed:
        MANIFEST.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
