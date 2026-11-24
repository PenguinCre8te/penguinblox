"""Fetch a Roblox APK or APKMirror APKM bundle for the configured or host ABI.

Source priority:
1. Local APK files in the repo root matching `local_glob` (user-provided, preferred).
2. Configured APKMirror direct `download.php` URL (follows the 302 to signed storage).
3. APKMirror HTML scrape of the release listing (fresh id+key when the direct key expires).
4. Environment variable `PBX_APK_URL`.
"""

from __future__ import annotations

import os
import platform
import re
import sys
from pathlib import Path
from urllib.request import Request, urlopen

import cache
from common import REPO_ROOT, ensure_dir, get_logger, load_config, resolve, run

log = get_logger("fetch")


def _detect_host_abi() -> str:
    """Map host CPU architecture to an Android ABI."""
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64", "x64"):
        return "x86_64"
    if machine in ("aarch64", "arm64", "armv8l", "armv8b"):
        return "arm64-v8a"
    if machine in ("i386", "i686", "x86"):
        return "x86"
    if machine.startswith("armv7"):
        return "armeabi-v7a"
    raise RuntimeError(f"Unsupported host architecture: {machine!r}")


def _resolve_target_abi(cfg: dict) -> str:
    """Return configured ABI (if set and not 'auto'), otherwise detect from host."""
    abis = cfg.get("runtime", {}).get("abis")
    if abis and abis[0] and abis[0].lower() != "auto":
        return abis[0]
    detected = _detect_host_abi()
    log.info("auto-detected host ABI: %s", detected)
    return detected


def _http_head_ok(url: str, ua: str) -> bool:
    req = Request(url, method="GET", headers={"User-Agent": ua})
    try:
        with urlopen(req, timeout=20) as resp:
            ctype = resp.headers.get("Content-Type", "")
            # APK downloads are octet-stream; HTML means we hit a challenge page.
            return "text/html" not in ctype
    except Exception as exc:  # noqa: BLE001 - any failure means "try next source"
        log.debug("probe failed for %s: %s", url, exc)
        return False


def _download(url: str, dest: Path, ua: str) -> Path:
    ensure_dir(dest.parent)
    # curl -L: APKMirror responds 302 to a signed R2 URL (1h expiry).
    proc = run(["curl", "-fL", "--retry", "3", "--retry-delay", "2",
                "-A", ua, "-o", str(dest), url], check=False, capture=True)
    if proc.returncode:
        dest.unlink(missing_ok=True)
        detail = (proc.stderr or "").strip()
        raise RuntimeError(f"curl failed ({proc.returncode})"
                           + (f": {detail}" if detail else ""))
    if dest.stat().st_size < 1_000_000:
        head = dest.read_bytes()[:200]
        dest.unlink(missing_ok=True)
        raise RuntimeError(f"download too small, probably an HTML challenge page: {head[:80]!r}")
    return dest


def _guess_filename(url: str) -> str:
    from urllib.parse import unquote, urlparse

    path = unquote(urlparse(url).path)
    name = Path(path).name
    if name.lower().endswith((".apk", ".apkm")):
        return name
    # APKMirror bundle links use /download/ and return a nested .apkm archive.
    return "apkmirror-download.apkm" if path.rstrip("/").endswith("/download") \
        else "apkmirror-download.apk"


def fetch_from_apkmirror_scrape(cfg: dict, ua: str, target_abi: str) -> str | None:
    """Parse the APKMirror release listing for the newest bundle matching target_abi."""
    pkg = cfg["apk"].get("apkmirror_package", "roblox")
    base = "https://www.apkmirror.com"
    page_urls = [f"{base}/apk/{pkg}/", f"{base}/apk/roblox-corporation/{pkg}/"]

    req_headers = {"User-Agent": ua, "Accept": "text/html"}
    release_href = None
    configured_release = cfg["apk"].get("apkmirror_page_url")
    if configured_release:
        page_urls.insert(0, configured_release)

    for url in page_urls:
        try:
            with urlopen(Request(url, headers=req_headers), timeout=20) as resp:
                html = resp.read().decode("utf-8", "replace")
        except Exception as exc:  # noqa: BLE001
            log.debug("listing fetch failed %s: %s", url, exc)
            continue
        if configured_release and url == configured_release:
            release_href = url
            break
        # Newest first: /apk/roblox-corporation/roblox/<version>/release/
        m = re.search(r'href="(/apk/[^"]+/\d+[^"]*/release/)"', html)
        if m:
            release_href = m.group(1)
            break
        m = re.search(r'href="(/apk/[^"]+/release/[^"]+)"', html)
        if m:
            release_href = m.group(1)
            break

    if not release_href:
        return None
    log.info("scrape: found release page %s (target ABI: %s)", release_href, target_abi)

    release_url = release_href if release_href.startswith("http") else base + release_href
    with urlopen(Request(release_url, headers=req_headers), timeout=20) as resp:
        html = resp.read().decode("utf-8", "replace")

    variant_hrefs = re.findall(r'href="(/apk/[^"]*download/[^"]*)"', html, re.I)
    if not variant_hrefs:
        variant_hrefs = re.findall(r'href="(/apk/[^"]+/(?:[^/]*-)?download/)"', html, re.I)
    if not variant_hrefs:
        return None

    # Deduplicate while preserving order
    variant_hrefs = list(dict.fromkeys(variant_hrefs))

    aliases = {
        "arm64-v8a": ("arm64-v8a", "arm64"),
        "x86_64": ("x86_64", "x86-64"),
        "armeabi-v7a": ("armeabi-v7a", "armv7"),
        "x86": ("x86", "i686"),
    }
    abi_names = aliases.get(target_abi, (target_abi,))
    other_abis = [
        alias
        for abi_key, alias_tuple in aliases.items()
        if abi_key != target_abi
        for alias in alias_tuple
    ]

    # Separate variants that explicitly match our ABI from universal/unlabeled bundles,
    # and exclude variants explicitly tagged for a different architecture.
    matching_hrefs = [
        h for h in variant_hrefs
        if any(n in h.lower() for n in abi_names)
    ]
    neutral_hrefs = [
        h for h in variant_hrefs
        if h not in matching_hrefs and not any(o in h.lower() for o in other_abis)
    ]
    candidate_hrefs = matching_hrefs + neutral_hrefs

    abi_pattern = r"(?:" + "|".join(re.escape(n) for n in abi_names) + r")"

    for href in candidate_hrefs:
        page_url = href if href.startswith("http") else base + href
        with urlopen(Request(page_url, headers=req_headers), timeout=20) as resp:
            page = resp.read().decode("utf-8", "replace")

        matching = re.search(
            rf'href="([^"]*/wp-content/themes/APKMirror/download\.php\?[^"]*{abi_pattern}[^"]*)"',
            page, re.I,
        )
        m = matching or re.search(
            r'href="([^"]*/wp-content/themes/APKMirror/download\.php\?[^"]*)"', page
        )
        if m:
            url = m.group(1).replace("&amp;", "&")
            return url if url.startswith("http") else base + url

        bundle_link = re.search(r'href="([^"]*/download/\?[^"]+)"', page, re.I)
        if bundle_link:
            url = bundle_link.group(1).replace("&amp;", "&")
            return url if url.startswith("http") else base + url

    return None


def fetch(cfg: dict | None = None) -> Path:
    cfg = cfg or load_config()
    ua = cfg["apk"]["user_agent"]
    target_abi = _resolve_target_abi(cfg)

    # 0. Already cached?
    configured_url = cfg["apk"].get("apkmirror_url") or os.environ.get("PBX_APK_URL")
    latest = cache.get_latest()
    if (
        latest
        and (not configured_url or latest.get("source_url") == configured_url)
        and latest.get("abi", target_abi) == target_abi
    ):
        log.info("cache hit: %s (version %s, abi %s, sha256 %s…)",
                 latest["file"], latest["version"], target_abi, latest["sha256"][:12])
        return Path(latest["path"])

    # 1. Local APK in the repo root (highest priority: user may place one there).
    local = sorted(REPO_ROOT.glob(cfg["apk"]["local_glob"]))
    if not local:
        local = sorted([*REPO_ROOT.glob("*.apk"), *REPO_ROOT.glob("*.apkm")])
    if local:
        # Prefer a local file matching target_abi in its filename if multiple exist
        abi_local = [p for p in local if target_abi.replace("-", "_") in p.name.lower().replace("-", "_")]
        src = max(abi_local or local, key=lambda p: p.stat().st_mtime)
        log.info("adopting local apk: %s", src.name)
        return Path(cache.record_apk(src, cache.parse_version(src.name), "local")["path"])

    # 2. Direct APKMirror URL from config.
    url = cfg["apk"].get("apkmirror_url")
    if url:
        log.info("trying configured download URL…")
        dest = ensure_dir(resolve(cfg["paths"]["cache_dir"]) / "apk") / _guess_filename(url)
        try:
            _download(url, dest, ua)
            return Path(cache.record_apk(
                dest, cache.parse_version(dest.name), "apkmirror-direct",
                source_url=url)["path"])
        except Exception as exc:  # noqa: BLE001
            log.warning("configured URL failed (%s); falling back to scrape", exc)

    # 3. Environment override.
    url = os.environ.get("PBX_APK_URL")
    if url:
        dest = ensure_dir(resolve(cfg["paths"]["cache_dir"]) / "apk") / _guess_filename(url)
        _download(url, dest, ua)
        return Path(cache.record_apk(
            dest, cache.parse_version(dest.name), "env-PBX_APK_URL",
            source_url=url)["path"])

    # 4. Scrape APKMirror for a fresh link matching target_abi.
    log.info("scraping APKMirror for latest %s release…", target_abi)
    scraped = fetch_from_apkmirror_scrape(cfg, ua, target_abi)
    if not scraped:
        raise SystemExit(
            f"fetch: no APK source succeeded for ABI '{target_abi}' (local file, direct URL, scrape). "
            "Place a com.roblox.client APK/APKM in the repo root or set PBX_APK_URL."
        )
    dest = ensure_dir(resolve(cfg["paths"]["cache_dir"]) / "apk") / _guess_filename(scraped)
    _download(scraped, dest, ua)
    return Path(cache.record_apk(
        dest, cache.parse_version(dest.name), "apkmirror-scrape",
        source_url=configured_url or scraped)["path"])


def main(argv: list[str]) -> int:
    path = fetch()
    print(path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))