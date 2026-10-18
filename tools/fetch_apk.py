"""Fetch the latest Roblox arm64-v8a APK.

Source priority:
  1. Local APK files in the repo root matching `local_glob` (user-provided, preferred).
  2. Configured APKMirror direct `download.php` URL (follows the 302 to signed storage).
  3. APKMirror HTML scrape of the release listing (fresh id+key when the direct key expires).
  4. Environment variable `PBX_APK_URL`.
"""

from __future__ import annotations

import os
import re
import sys
from pathlib import Path
from urllib.request import Request, urlopen

import cache
from common import REPO_ROOT, ensure_dir, get_logger, load_config, resolve, run

log = get_logger("fetch")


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
    run(["curl", "-fL", "--retry", "3", "--retry-delay", "2",
         "-A", ua, "-o", str(dest), url])
    if dest.stat().st_size < 1_000_000:
        head = dest.read_bytes()[:200]
        dest.unlink(missing_ok=True)
        raise RuntimeError(f"download too small, probably an HTML challenge page: {head[:80]!r}")
    return dest


def _guess_filename(url: str) -> str:
    from urllib.parse import unquote, urlparse

    name = Path(unquote(urlparse(url).path)).name
    return name if name.endswith(".apk") else "apkmirror-download.apk"


def fetch_from_apkmirror_scrape(cfg: dict, ua: str) -> str | None:
    """Parse the APKMirror release listing for the newest bundle, return a download URL."""
    pkg = cfg["apk"].get("apkmirror_package", "roblox")
    base = "https://www.apkmirror.com"
    listing = f"{base}/apk/{pkg}/"
    page_urls = [f"{base}/apk/{pkg}/", f"{base}/apk/roblox-corporation/{pkg}/"]

    req_headers = {"User-Agent": ua, "Accept": "text/html"}
    release_href = None
    for url in page_urls:
        try:
            with urlopen(Request(url, headers=req_headers), timeout=20) as resp:
                html = resp.read().decode("utf-8", "replace")
        except Exception as exc:  # noqa: BLE001
            log.debug("listing fetch failed %s: %s", url, exc)
            continue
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
    log.info("scrape: found release page %s", release_href)

    release_url = base + release_href
    with urlopen(Request(release_url, headers=req_headers), timeout=20) as resp:
        html = resp.read().decode("utf-8", "replace")

    # Variant download pages contain a link to .../download/?id=..&key=..
    variant_hrefs = re.findall(r'href="(/apk/[^"]+download/\?id=\d+&key=[0-9a-f]+[^"]*)"', html)
    if not variant_hrefs:
        variant_hrefs = re.findall(r'href="(/apk/[^"]+/download/[^"]*)"', html)
    if not variant_hrefs:
        return None

    for href in variant_hrefs:
        page_url = href if href.startswith("http") else base + href
        with urlopen(Request(page_url, headers=req_headers), timeout=20) as resp:
            page = resp.read().decode("utf-8", "replace")
        # Prefer arm64 variant when multiple are listed on the page.
        arm64 = re.search(
            r'href="([^"]*/wp-content/themes/APKMirror/download\.php\?[^"]*(?:arm64|arm64-v8a)[^"]*)"',
            page, re.I)
        m = arm64 or re.search(r'href="([^"]*/wp-content/themes/APKMirror/download\.php\?[^"]*)"', page)
        if m:
            url = m.group(1).replace("&amp;", "&")
            return url if url.startswith("http") else base + url
    return None


def fetch(cfg: dict | None = None) -> Path:
    cfg = cfg or load_config()
    ua = cfg["apk"]["user_agent"]

    # 0. Already cached?
    latest = cache.get_latest()
    if latest:
        log.info("cache hit: %s (version %s, sha256 %s…)",
                 latest["file"], latest["version"], latest["sha256"][:12])
        return Path(latest["path"])

    # 1. Local APK in the repo root (highest priority: user may place one there).
    local = sorted(REPO_ROOT.glob(cfg["apk"]["local_glob"]))
    if not local:
        local = sorted(REPO_ROOT.glob("*.apk"))
    if local:
        src = max(local, key=lambda p: p.stat().st_mtime)
        log.info("adopting local apk: %s", src.name)
        return Path(cache.record_apk(src, cache.parse_version(src.name), "local")["path"])

    # 2. Direct APKMirror URL from config.
    url = cfg["apk"].get("apkmirror_url") or os.environ.get("PBX_APK_URL")
    if url:
        log.info("trying configured download URL…")
        dest = ensure_dir(resolve(cfg["paths"]["cache_dir"]) / "apk") / _guess_filename(url)
        try:
            _download(url, dest, ua)
            return Path(cache.record_apk(dest, cache.parse_version(dest.name), "apkmirror-direct")["path"])
        except Exception as exc:  # noqa: BLE001
            log.warning("configured URL failed (%s); falling back to scrape", exc)

    # 3. Environment override.
    url = os.environ.get("PBX_APK_URL")
    if url:
        dest = ensure_dir(resolve(cfg["paths"]["cache_dir"]) / "apk") / _guess_filename(url)
        _download(url, dest, ua)
        return Path(cache.record_apk(dest, cache.parse_version(dest.name), "env-PBX_APK_URL")["path"])

    # 4. Scrape APKMirror for a fresh link.
    log.info("scraping APKMirror for latest release…")
    scraped = fetch_from_apkmirror_scrape(cfg, ua)
    if not scraped:
        raise SystemExit(
            "fetch: no APK source succeeded (local file, direct URL, scrape). "
            "Place com.roblox.client_*.apk in the repo root or set PBX_APK_URL."
        )
    dest = ensure_dir(resolve(cfg["paths"]["cache_dir"]) / "apk") / _guess_filename(scraped)
    _download(scraped, dest, ua)
    return Path(cache.record_apk(dest, cache.parse_version(dest.name), "apkmirror-scrape")["path"])


def main(argv: list[str]) -> int:
    path = fetch()
    print(path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
