"""Symbol-compatibility audit: can every undefined symbol of the patched libs resolve?

Availability sources:
  * glibc & co (libc/libm/libdl/libpthread/librt/libz) probed via ctypes
  * Mesa (libEGL.so.1, libGLESv2.so.2) probed via ctypes
  * built shims (build/lib/*.so) parsed with the ELF reader from patch_elf

Exit code 1 if any non-weak symbol stays unresolved -> this is the gate before run.
Writes logs/compat-report.json.
"""

from __future__ import annotations

import ctypes
import ctypes.util
import json
import sys
from pathlib import Path

from common import REPO_ROOT, ensure_dir, get_logger, load_config, resolve
from patch_elf import ELF64_SYM_SIZE, Elf64

log = get_logger("check")

SYS_LIBS = [
    "libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1",
    "libz.so.1", "libgcc_s.so.1", "libEGL.so.1", "libGLESv2.so.2",
    "libwayland-client.so.0", "libX11.so.6",
]

STB_LOCAL, STB_GLOBAL, STB_WEAK = 0, 1, 2


def read_dynsym(path: Path) -> list[dict]:
    elf = Elf64(path, writable=False)
    dynsym = elf.sections.get(".dynsym")
    dynstr = elf.sections.get(".dynstr")
    if not dynsym or not dynstr:
        # The patcher zeroes the section-header table on purpose (see
        # patch_elf.unpack_android_rela), so the patched engine has no readable
        # sections. Read its symbols through PT_DYNAMIC instead.
        out = elf.dynsyms()
        elf.close()
        return out
    elf.fh.seek(dynstr["offset"])
    strs = elf.fh.read(dynstr["size"])
    elf.fh.seek(dynsym["offset"])
    data = elf.fh.read(dynsym["size"])
    elf.close()

    out = []
    for i in range(dynsym["size"] // ELF64_SYM_SIZE):
        off = i * ELF64_SYM_SIZE
        st_name, st_info, _st_other, st_shndx, _val, _sz = (
            int.from_bytes(data[off:off + 4], "little"),
            data[off + 4],
            data[off + 5],
            int.from_bytes(data[off + 6:off + 8], "little"),
            0, 0,
        )
        if st_name == 0:
            continue
        end = strs.find(b"\x00", st_name)
        name = strs[st_name:end].decode("ascii", "replace")
        out.append({
            "name": name,
            "bind": st_info >> 4,
            "type": st_info & 0xF,
            "shndx": st_shndx,
        })
    return out


def probe_syslibs() -> tuple[set[str], dict]:
    """dlopen+getattr probe. Returns (available symbol names, load errors)."""
    available: set[str] = set()
    errors: dict[str, str] = {}
    for lib in SYS_LIBS:
        try:
            handle = ctypes.CDLL(lib)
        except OSError as exc:
            errors[lib] = str(exc)
            continue
        # ctypes getattr already falls back through dlsym(RTLD_DEFAULT) semantics
        # for the specific handle; we can't enumerate, so callers getattr per symbol.
        available.add(lib) if False else None
        setattr(probe_syslibs, lib, handle)
    return available, errors


def symbol_in_syslibs(name: str) -> bool:
    for lib in SYS_LIBS:
        handle = getattr(probe_syslibs, lib, None)
        if handle is None:
            continue
        try:
            getattr(handle, name)
            return True
        except AttributeError:
            continue
    return False


def defined_by_shims() -> tuple[set[str], dict[str, str]]:
    """Parse built shims' AND the loader exe's dynsym for global symbols.
    The loader is linked with ENABLE_EXPORTS (-rdynamic): its bionic_compat
    symbols are resolvable by dlopen()ed libs at runtime, so they count."""
    defined: set[str] = set()
    owner: dict[str, str] = {}
    files: list[Path] = []
    for d in [resolve("build/shims"), resolve("workspace/compat")]:
        if d.is_dir():
            for so in sorted(d.glob("*.so*")):
                if so.is_symlink() and not so.exists():
                    continue
                if so.is_symlink() or so.suffix == ".so":
                    target = so.resolve()
                    if not target.is_file() or target.suffix.startswith(".so."):
                        # system alias symlinks (libc.so -> libc.so.6): skip
                        continue
                files.append(so)
    exe = resolve("workspace/bin/loader")
    if exe.is_file():
        files.append(exe)

    for so in files:
        try:
            syms = read_dynsym(so)
        except Exception as exc:  # noqa: BLE001
            log.debug("cannot parse %s: %s", so, exc)
            continue
        for s in syms:
            if s["shndx"] != 0 and s["bind"] in (STB_GLOBAL, STB_WEAK) and s["name"]:
                defined.add(s["name"])
                owner[s["name"]] = so.name
    return defined, owner


def run_check() -> int:
    cfg = load_config()
    abi = cfg["runtime"]["abis"][0]
    patched = resolve(cfg["paths"]["patched_dir"]) / "lib" / abi
    if not patched.is_dir():
        raise SystemExit("check: no patched libs; run `./pbx patch` first")

    probe_syslibs()  # populate handles
    shim_defined, shim_owner = defined_by_shims()

    unresolved: dict[str, list[str]] = {}
    weak_unresolved: dict[str, list[str]] = {}
    total_und = 0
    per_lib = {}

    for so in sorted(patched.glob("*.so")):
        syms = read_dynsym(so)
        und = [s for s in syms if s["shndx"] == 0 and s["name"]]
        total_und += len(und)
        missing_here = []
        for s in und:
            name = s["name"]
            if name in shim_defined or symbol_in_syslibs(name):
                continue
            if s["bind"] == STB_WEAK:
                weak_unresolved.setdefault(name, []).append(so.name)
                continue
            unresolved.setdefault(name, []).append(so.name)
            missing_here.append(name)
        per_lib[so.name] = {
            "undefined": len(und),
            "unresolved": len(missing_here),
        }

    report = {
        "libs": per_lib,
        "total_undefined": total_und,
        "unresolved_count": len(unresolved),
        "unresolved": {k: sorted(set(v)) for k, v in sorted(unresolved.items())},
        "weak_unresolved": sorted(weak_unresolved),
    }
    out = ensure_dir(resolve("logs")) / "compat-report.json"
    out.write_text(json.dumps(report, indent=2))

    log.info("scanned %d libs, %d undefined symbols", len(per_lib), total_und)
    for name, so_names in sorted(unresolved.items()):
        log.error("UNRESOLVED %-40s (needed by %s)", name, ",".join(sorted(set(so_names))))
    if weak_unresolved:
        log.warning("%d weak symbols unresolved (ok): %s…",
                    len(weak_unresolved), ", ".join(sorted(weak_unresolved)[:8]))
    if unresolved:
        log.error("audit FAILED: %d unresolved -> add to a shim, then rebuild. Report: %s",
                  len(unresolved), out)
        return 1
    log.info("audit PASSED — every required symbol resolves. Report: %s", out)
    return 0


if __name__ == "__main__":
    raise SystemExit(run_check())
