"""Local APK cache: version/sha256 metadata so we never re-download needlessly."""

from __future__ import annotations

import json
import time
from pathlib import Path

from common import ensure_dir, get_logger, load_config, resolve, sha256_file

log = get_logger("cache")


def state_path() -> Path:
    return resolve(load_config()["paths"]["cache_dir"]) / "state.json"


def apk_store_dir() -> Path:
    return resolve(load_config()["paths"]["cache_dir"]) / "apk"


def load_state() -> dict:
    p = state_path()
    if p.exists():
        try:
            return json.loads(p.read_text())
        except json.JSONDecodeError:
            log.warning("corrupt cache state, rebuilding: %s", p)
    return {"apks": {}}


def save_state(state: dict) -> None:
    p = state_path()
    ensure_dir(p.parent)
    tmp = p.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(state, indent=2, sort_keys=True))
    tmp.replace(p)


def record_apk(path: Path, version: str | None, source: str,
               source_url: str | None = None) -> dict:
    """Store an APK in the cache dir (hardlink/copy) and record its metadata."""
    ensure_dir(apk_store_dir())
    dest = apk_store_dir() / path.name
    if path.resolve() != dest.resolve():
        if dest.exists():
            dest.unlink()
        try:
            dest.hardlink_to(path)
        except OSError:
            import shutil

            shutil.copy2(path, dest)
    digest = sha256_file(dest)
    entry = {
        "file": dest.name,
        "path": str(dest),
        "sha256": digest,
        "size": dest.stat().st_size,
        "version": version or parse_version(dest.name),
        "source": source,
        "source_url": source_url,
        "fetched_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
    }
    state = load_state()
    state["apks"][digest] = entry
    state["latest"] = digest
    save_state(state)
    log.info("cached apk: %s (sha256=%s…, version=%s)", dest.name, digest[:12], entry["version"])
    return entry


def get_latest() -> dict | None:
    state = load_state()
    digest = state.get("latest")
    if digest and digest in state["apks"]:
        entry = state["apks"][digest]
        if Path(entry["path"]).exists():
            return entry
    return None


def parse_version(filename: str) -> str | None:
    """Pull `2.742.1059-3222` out of an APKMirror-style filename."""
    import re

    m = re.search(r"_(\d+\.\d+\.\d+-\d+)_", filename)
    return m.group(1) if m else None
