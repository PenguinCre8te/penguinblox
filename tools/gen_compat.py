"""Populate workspace/compat/ with everything the loader's LD_LIBRARY_PATH needs:

  * symlinks to the built shims (build/shims/*.so) — wrappers must shadow the
    system copies (libEGL.so especially),
  * real-ELF symlinks for every other DT_NEEDED of the patched libs. Bionic's
    `libc.so`/`libm.so`/`libdl.so` names hit GNU ld *linker scripts* (text
    files) on this distro — ld.so cannot read those, so compat provides
    `libc.so -> libc.so.6` style aliases that ARE ELF files.
"""

from __future__ import annotations

import os
import platform
from pathlib import Path

from common import ensure_dir, get_logger, load_config, resolve

log = get_logger("compat")

BUILD_SHIMS = resolve("build/shims")
COMPAT = resolve("workspace/compat")
ABI = load_config()["runtime"]["abis"][0]
PATCHED_ABI_DIRS = [resolve(f"workspace/patched/lib/{ABI}")]

# shim wrappers built by CMake (name -> expected file)
WRAPPERS = [
    "liblog.so",
    "libandroid.so",
    "libmediandk.so",
    "libjnigraphics.so",
    "libEGL.so",
    "libOpenSLES.so",
    "libOpenMAXAL.so",
]

MACHINE_TRIPLET = {
    "x86_64": "x86_64-linux-gnu",
    "aarch64": "aarch64-linux-gnu",
}.get(platform.machine())
SYSTEM_DIRS = (
    [Path(f"/usr/lib/{MACHINE_TRIPLET}"), Path(f"/lib/{MACHINE_TRIPLET}")]
    if MACHINE_TRIPLET else []
) + [Path("/usr/lib"), Path("/lib")]


def is_elf(path: Path) -> bool:
    try:
        with open(path, "rb") as fh:
            return fh.read(4) == b"\x7fELF"
    except OSError:
        return False


def link_elf_alias(dest: Path, target: Path) -> None:
    want = str(target)  # absolute: system targets; repo targets get relative
    if resolve("build/shims") in target.parents or resolve("runtime") in target.parents:
        try:
            want = os.path.relpath(target, dest.parent)
        except ValueError:
            pass
    if dest.is_symlink():
        if os.readlink(dest) == want:
            return
        dest.unlink()
    elif dest.exists():
        dest.unlink()
    os.symlink(want, dest)


def resolve_needed(name: str) -> Path | None:
    """Find a real-ELF provider for DT_NEEDED `name` on this host."""
    # 1. exact name, but only if it is an ELF file (skip GNU linker scripts)
    for d in SYSTEM_DIRS:
        cand = d / name
        if cand.exists() and is_elf(cand):
            return cand
    # 2. libNAME.so.N versioned sibling (libc.so -> libc.so.6, GLESv2 -> .so.2)
    if name.endswith(".so"):
        stem = name[:-3]  # "libc"
        best: tuple[tuple[int, ...], Path] | None = None
        for d in SYSTEM_DIRS:
            for cand in d.glob(stem + ".so.*"):
                if not is_elf(cand):
                    continue
                ver = tuple(
                    int(x) if x.isdigit() else 0
                    for x in cand.name[len(stem) + 4:].split(".")
                )
                if best is None or ver > best[0]:
                    best = (ver, cand)
        if best:
            return best[1]
    return None


def needed_by_patched() -> set[str]:
    import struct

    needed: set[str] = set()
    for d in PATCHED_ABI_DIRS:
        for so in sorted(d.glob("*.so")):
            data = so.read_bytes()
            # ELF64 header
            e_shoff = struct.unpack_from("<Q", data, 40)[0]
            e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
            shoff = e_shoff
            sections = []
            for i in range(e_shnum):
                off = shoff + i * e_shentsize
                sh_name, sh_type = struct.unpack_from("<II", data, off)
                sh_offset, sh_size, sh_link = struct.unpack_from(
                    "<QQI", data, off + 24
                )
                sh_entsize = struct.unpack_from("<Q", data, off + 56)[0]
                sections.append(
                    (sh_name, sh_type, sh_offset, sh_size, sh_link, sh_entsize)
                )
            # section name string table
            _, sh_type, sh_offset, sh_size, sh_link, _ = sections[e_shstrndx]
            shstr = data[sh_offset:sh_offset + sh_size]
            dyn = dynstr = None
            for sh_name, sh_type, off, size, _link, _entsz in sections:
                nm = shstr[sh_name:shstr.find(b"\x00", sh_name)]
                if nm == b".dynamic" and sh_type == 6:
                    dyn = (off, size)
                elif nm == b".dynstr" and sh_type == 3:
                    dynstr = (off, size)
            if not dyn or not dynstr:
                continue
            strtab = data[dynstr[0]:dynstr[0] + dynstr[1]]
            off, size = dyn
            pos = off
            while pos < off + size:
                tag, val = struct.unpack_from("<QQ", data, pos)
                pos += 16
                if tag == 0:  # DT_NULL
                    break
                if tag == 1:  # DT_NEEDED
                    end = strtab.find(b"\x00", val)
                    needed.add(strtab[val:end].decode())
    return needed


def run() -> int:
    if not BUILD_SHIMS.is_dir():
        raise SystemExit("compat: build/shims missing — run `./pbx build` first")
    ensure_dir(COMPAT)

    # wrappers first — fail loudly if a build product is missing
    for w in WRAPPERS:
        src = BUILD_SHIMS / w
        if not src.is_file():
            raise SystemExit(f"compat: shim {w} not built ({src})")
        link_elf_alias(COMPAT / w, src)

    # DT_NEEDED coverage
    warnings = []
    for name in sorted(needed_by_patched()):
        if (COMPAT / name).exists() or name in WRAPPERS:
            continue
        target = resolve_needed(name)
        if target is None:
            warnings.append(name)
            log.warning("no ELF provider for DT_NEEDED %s", name)
            continue
        link_elf_alias(COMPAT / name, target)
        log.debug("%s -> %s", name, target)

    n = sum(1 for p in COMPAT.iterdir())
    log.info("compat dir ready: %d entries -> %s", n, COMPAT)
    if warnings:
        log.error("missing providers: %s", ", ".join(warnings))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(run())
