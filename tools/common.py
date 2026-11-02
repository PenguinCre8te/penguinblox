"""Shared helpers: repo root discovery, config loading, logging, subprocess."""

from __future__ import annotations

import logging
import os
import shutil
import subprocess
import sys
import tomllib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CONFIG_PATH = REPO_ROOT / "config" / "config.toml"
# install.sh drops this marker next to the pbx script; from then on the tree is
# a read-only install and every mutable byte goes to the XDG directories.
INSTALL_MARKER = REPO_ROOT / ".pbx-install"


def is_installed() -> bool:
    return INSTALL_MARKER.is_file()


def _xdg(name: str, fallback: str) -> Path:
    return Path(os.environ.get(name) or (Path.home() / fallback))


def data_root() -> Path:
    """Writable data root: auth, engine files, cache of app data, screenshots.

    Priority: $PBX_DATA_DIR -> installed: $XDG_DATA_HOME/penguinblox ->
    dev tree workspace/data.  The loader gets the same value through the
    PBX_DATA_DIR environment variable (runtime/loader/main.c).
    """
    env = os.environ.get("PBX_DATA_DIR")
    if env:
        return Path(env)
    if is_installed():
        return _xdg("XDG_DATA_HOME", ".local/share") / "penguinblox"
    return REPO_ROOT / "workspace/data"


def cache_root() -> Path:
    """Downloaded runtime inputs (client-settings document, ...)."""
    env = os.environ.get("PBX_CACHE_DIR")
    if env:
        return Path(env)
    if is_installed():
        return _xdg("XDG_CACHE_HOME", ".cache") / "penguinblox"
    return REPO_ROOT / "workspace/cache"


def config_path() -> Path:
    """Active config file: $PBX_CONFIG -> user override -> packaged default."""
    env = os.environ.get("PBX_CONFIG")
    if env:
        return Path(env)
    user = _xdg("XDG_CONFIG_HOME", ".config") / "penguinblox/config.toml"
    if user.is_file():
        return user
    return CONFIG_PATH


def load_config() -> dict:
    with open(config_path(), "rb") as fh:
        cfg = tomllib.load(fh)
    return cfg


def resolve(rel: str | Path) -> Path:
    p = Path(rel)
    return p if p.is_absolute() else (REPO_ROOT / p)


def get_logger(name: str, verbose: bool = False) -> logging.Logger:
    logger = logging.getLogger(name)
    if not logger.handlers:
        handler = logging.StreamHandler(sys.stderr)
        handler.setFormatter(
            logging.Formatter("%(asctime)s %(levelname)-7s %(name)s: %(message)s", "%H:%M:%S")
        )
        logger.addHandler(handler)
    logger.setLevel(logging.DEBUG if verbose else logging.INFO)
    return logger


def run(cmd: list[str], *, cwd: Path | None = None, check: bool = True,
        capture: bool = False, env: dict | None = None) -> subprocess.CompletedProcess:
    """Run a subprocess with consistent logging."""
    log = get_logger("run")
    log.debug("$ %s", " ".join(str(c) for c in cmd))
    merged_env = dict(os.environ)
    if env:
        merged_env.update(env)
    proc = subprocess.run(
        [str(c) for c in cmd], cwd=cwd, env=merged_env, check=False,
        text=True, capture_output=capture,
    )
    if check and proc.returncode != 0:
        if capture and proc.stderr:
            log.error(proc.stderr.strip())
        raise SystemExit(f"command failed ({proc.returncode}): {' '.join(str(c) for c in cmd)}")
    return proc


def have(prog: str) -> bool:
    return shutil.which(prog) is not None


def ensure_dir(path: Path) -> Path:
    path.mkdir(parents=True, exist_ok=True)
    return path


def sha256_file(path: Path, chunk: int = 1 << 20) -> str:
    import hashlib

    h = hashlib.sha256()
    with open(path, "rb") as fh:
        while True:
            block = fh.read(chunk)
            if not block:
                break
            h.update(block)
    return h.hexdigest()


def axml_version_name(data: bytes) -> str | None:
    """Read android:versionName out of a binary (AXML) AndroidManifest.xml.

    The engine needs the *versionName* ("2.742.1059"), not whatever tag the
    download file name carries ("2.742.1059-3222"): the Android client passes
    BuildConfig.VERSION_NAME straight to
    NativeSettingsInterface.nativeSetRobloxVersion, and the game server drops
    clients it cannot version-match with an authentication failure.
    """
    import struct

    if len(data) < 8 or data[0:2] != b"\x03\x00":
        return None
    off = 8  # XML chunk header, then its children
    strings: list[str] = []
    while off + 8 <= len(data):
        typ, _hdr, size = struct.unpack_from("<HHI", data, off)
        if size < 8:
            break
        if typ == 0x0001:  # string pool
            count, _styles, flags, str_start, _ = struct.unpack_from("<IIIII", data, off + 8)
            utf8 = bool(flags & 0x100)
            base = off + str_start
            for i in range(count):
                p = base + struct.unpack_from("<I", data, off + 28 + 4 * i)[0]
                if utf8:
                    n = data[p]
                    p += 1
                    if n & 0x80:
                        n = ((n & 0x7F) << 8) | data[p]
                        p += 1
                    m = data[p]
                    p += 1
                    if m & 0x80:
                        m = ((m & 0x7F) << 8) | data[p]
                        p += 1
                    strings.append(data[p:p + m].decode("utf-8", "replace"))
                else:
                    n = struct.unpack_from("<H", data, p)[0]
                    p += 2
                    if n & 0x8000:
                        n = ((n & 0x7FFF) << 16) | struct.unpack_from("<H", data, p)[0]
                        p += 2
                    strings.append(data[p:p + n * 2].decode("utf-16-le", "replace"))
        elif typ == 0x0102:  # START_ELEMENT
            attr_start, attr_size = struct.unpack_from("<HH", data, off + 24)
            attr_count = struct.unpack_from("<H", data, off + 28)[0]
            for i in range(attr_count):
                a = off + 16 + attr_start + attr_size * i
                _ans, aname, araw, _asz, _ares0, atype = struct.unpack_from(
                    "<IIIHBB", data, a)
                if strings and strings[aname] == "versionName" and atype == 0x03:
                    return strings[struct.unpack_from("<I", data, a + 16)[0]]
        off += size
    return None
