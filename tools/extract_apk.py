"""Selective APK/APKM extraction: configured ABI native libs, assets, manifest.

Keeps the original APK pristine; writes into workspace/apk/. Records per-file
sha256 metadata so re-runs are no-ops when inputs are unchanged.
"""

from __future__ import annotations

import json
import shutil
import sys
import tempfile
import zipfile
from contextlib import contextmanager
from pathlib import Path
from typing import Iterator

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


@contextmanager
def _apk_archives(path: Path, abi: str) -> Iterator[list[zipfile.ZipFile]]:
    """Open a plain APK or each nested APK in an APKMirror .apkm bundle."""
    with zipfile.ZipFile(path) as outer:
        nested = [info for info in outer.infolist()
                  if not info.is_dir() and info.filename.lower().endswith(".apk")]
        if not nested:
            yield [outer]
            return

        # Extract base first for its manifest/assets, then ABI-specific splits.
        abi_name = abi.lower().replace("-", "_")
        nested.sort(key=lambda i: (
            0 if Path(i.filename).name.lower().startswith("base") else 1,
            0 if abi_name in i.filename.lower().replace("-", "_") else 1,
            i.filename,
        ))
        opened: list[zipfile.ZipFile] = []
        temps = []
        try:
            for info in nested:
                temp = tempfile.TemporaryFile()
                temps.append(temp)
                with outer.open(info) as src:
                    shutil.copyfileobj(src, temp)
                temp.seek(0)
                try:
                    archive = zipfile.ZipFile(temp)
                except zipfile.BadZipFile:
                    log.warning("skipping invalid APKM member %s", info.filename)
                    temp.close()
                    continue
                opened.append(archive)
            yield opened
        finally:
            for archive in opened:
                archive.close()
            for temp in temps:
                if not temp.closed:
                    temp.close()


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
        if meta.get("apk_sha256") == apk_sha and meta.get("abis") == abis:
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
    seen: set[str] = set()
    try:
        with _apk_archives(apk_path, abis[0]) as archives:
            for zf in archives:
                for info in zf.infolist():
                    if (info.is_dir() or info.filename in seen
                            or not _wanted(info.filename, abis)):
                        continue
                    target = (out / info.filename).resolve()
                    if not target.is_relative_to(out.resolve()):
                        raise SystemExit(
                            f"extract: unsafe archive path {info.filename!r}")
                    ensure_dir(target.parent)
                    with zf.open(info) as src, open(target, "wb") as dst:
                        shutil.copyfileobj(src, dst)
                    seen.add(info.filename)
                    entries.append({"path": info.filename, "size": info.file_size})
                    if info.filename.startswith("lib/"):
                        log.debug("  %s (%.1f MB)", info.filename, info.file_size / 1e6)
    except (zipfile.BadZipFile, OSError) as exc:
        raise SystemExit(f"extract: invalid APK/APKM archive {apk_path}: {exc}") from exc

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
