"""Adopt a manually downloaded Roblox APK or APKMirror APKM bundle."""
from __future__ import annotations

import os
import platform
import sys
from pathlib import Path

import cache
from common import REPO_ROOT, get_logger, load_config, sha256_file

log = get_logger("fetch")


def _resolve_target_abi(cfg: dict) -> str:
    abis = cfg.get("runtime", {}).get("abis")
    if abis and abis[0] and abis[0].lower() != "auto":
        return abis[0]
    machine = platform.machine().lower()
    aliases = {"aarch64": "arm64-v8a", "arm64": "arm64-v8a",
               "x86_64": "x86_64", "amd64": "x86_64"}
    if machine not in aliases:
        raise SystemExit(f"fetch: unsupported architecture: {machine}")
    return aliases[machine]


def fetch(cfg: dict | None = None) -> Path:
    cfg = cfg or load_config()
    _resolve_target_abi(cfg)
    explicit = os.environ.get("PBX_APK_FILE")
    if explicit:
        src = Path(explicit).expanduser().resolve()
        if not src.is_file() or src.suffix.lower() not in (".apk", ".apkm"):
            raise SystemExit(f"fetch: PBX_APK_FILE is not an APK/APKM file: {src}")
    else:
        local = [p for p in REPO_ROOT.iterdir() if p.is_file()
                 and p.name.startswith("com.roblox.client")
                 and p.suffix.lower() in (".apk", ".apkm")]
        src = max(local, key=lambda p: p.stat().st_mtime, default=None)
        if src is None:
            latest = cache.get_latest()
            if latest:
                log.info("using cached APK: %s", latest["file"])
                return Path(latest["path"])
            raise SystemExit("fetch: download a Roblox APK/APKM for your ABI manually, "
                             "place it in the repository root, or set PBX_APK_FILE")
    latest = cache.get_latest()
    if latest and latest.get("sha256") == sha256_file(src):
        log.info("using cached APK: %s", latest["file"])
        return Path(latest["path"])
    log.info("adopting local APK: %s", src.name)
    return Path(cache.record_apk(src, cache.parse_version(src.name), "local")["path"])


def main(argv: list[str]) -> int:
    print(fetch())
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
