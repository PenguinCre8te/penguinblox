"""Selective APK extraction: arm64 native libs, assets, manifest.

Keeps the original APK pristine; writes into workspace/apk/. Records per-file
sha256 metadata so re-runs are no-ops when inputs are unchanged.
"""

from __future__ import annotations

import json
import sys
import zipfile
from pathlib import Path

import cache
from common import ensure_dir, get_logger, load_config, resolve, sha256_file

log = get_logger("extract")

META_NAME = "extract-manifest.json"


def _wanted(name: str, abis: list[str]) -> bool:
    if name == "AndroidManifest.xml" or name.startswith("assets/"):
        return True
    for abi in abis:
        if name.startswith(f"lib/{abi}/"):
            return True
    return False


def extract(apk_path: Path | None = None, force: bool = False) -> Path:
    cfg = load_config()
    abis = cfg["runtime"]["abis"]
    out = resolve(cfg["paths"]["apk_dir"])
    meta_path = out / META_NAME

    if apk_path is None:
        latest = cache.get_latest()
        if not latest:
            raise SystemExit("extract: no cached APK; run `./pbx fetch` first")
        apk_path = Path(latest["path"])

    apk_sha = sha256_file(apk_path)
    if meta_path.exists() and not force:
        meta = json.loads(meta_path.read_text())
        if meta.get("apk_sha256") == apk_sha:
            log.info("extract cache hit (apk unchanged): %s", out)
            return out

    ensure_dir(out)
    # Clean stale ABIs/files from previous versions.
    for child in out.iterdir():
        if child.name != META_NAME:
            if child.is_dir():
                import shutil

                shutil.rmtree(child)
            else:
                child.unlink()

    entries: list[dict] = []
    with zipfile.ZipFile(apk_path) as zf:
        for info in zf.infolist():
            if info.is_dir() or not _wanted(info.filename, abis):
                continue
            target = out / info.filename
            ensure_dir(target.parent)
            with zf.open(info) as src, open(target, "wb") as dst:
                dst.write(src.read())
            entries.append({"path": info.filename, "size": info.file_size})
            if info.filename.startswith("lib/"):
                log.debug("  %s (%.1f MB)", info.filename, info.file_size / 1e6)

    # Verify the primary payload exists.
    primary = out / f"lib/{abis[0]}/libroblox.so"
    if not primary.exists():
        raise SystemExit(f"extract: {primary} missing from APK (wrong ABI?)")
    log.info("extracted %d files -> %s", len(entries), out)
    log.info("primary lib: %s (%.1f MB)", primary, primary.stat().st_size / 1e6)

    meta_path.write_text(json.dumps({
        "apk_sha256": apk_sha,
        "apk": apk_path.name,
        "abis": abis,
        "files": entries,
    }, indent=2))
    return out


def main(argv: list[str]) -> int:
    extract(force="--force" in argv)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
