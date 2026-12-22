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
    """DT_NEEDED names of the patched libs, read via PT_DYNAMIC.

    The patcher zeroes the section-header table on purpose (see
    patch_elf.unpack_android_rela), so a section-based scan finds nothing
    and compat silently skips aliases the loader needs at dlopen time —
    e.g. libGLESv2.so, which Roblox 2.750 links directly. Program headers
    survive patching, so walk those instead.
    """
    import struct

    needed: set[str] = set()
    for d in PATCHED_ABI_DIRS:
        for so in sorted(d.glob("*.so")):
            data = so.read_bytes()
            if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
                continue  # not ELF64
            e_phoff = struct.unpack_from("<Q", data, 32)[0]
            e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
            loads = []  # (vaddr, offset, filesz) for vaddr -> file offset
            dynamic = None  # (offset, filesz)
            for i in range(e_phnum):
                off = e_phoff + i * e_phentsize
                p_type = struct.unpack_from("<I", data, off)[0]
                p_offset, p_vaddr, _p_paddr, p_filesz = struct.unpack_from(
                    "<QQQQ", data, off + 8
                )
                if p_type == 1:  # PT_LOAD
                    loads.append((p_vaddr, p_offset, p_filesz))
                elif p_type == 2:  # PT_DYNAMIC
                    dynamic = (p_offset, p_filesz)
            if not dynamic:
                continue

            def v2o(vaddr: int) -> int | None:
                for v, o, sz in loads:
                    if v <= vaddr < v + sz:
                        return o + (vaddr - v)
                return None

            entries = []
            strtab_vaddr = None
            off, size = dynamic
            pos = off
            while pos < off + size:
                tag, val = struct.unpack_from("<QQ", data, pos)
                pos += 16
                if tag == 0:  # DT_NULL
                    break
                entries.append((tag, val))
                if tag == 5:  # DT_STRTAB
                    strtab_vaddr = val
            if strtab_vaddr is None:
                continue
            strtab_off = v2o(strtab_vaddr)
            if strtab_off is None:
                continue
            for tag, val in entries:
                if tag == 1:  # DT_NEEDED
                    start = strtab_off + val
                    end = data.find(b"\x00", start)
                    needed.add(data[start:end].decode())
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
