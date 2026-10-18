"""List JNI entry points of the patched libroblox.so: JNI_OnLoad plus all
exported Java_* natives grouped by class, to drive bootstrap construction."""

from __future__ import annotations

import re
import sys
from pathlib import Path

from check_compat import read_dynsym
from common import load_config, resolve

INTEREST = re.compile(
    r"(surface|frame|render|init|create|start|resume|pause|destroy|gl|draw|tick|update|"
    r"directory|files|settings|window|input|touch|key|login|start)", re.I)


def main(argv: list[str]) -> int:
    cfg = load_config()
    abi = cfg["runtime"]["abis"][0]
    lib = resolve(cfg["paths"]["patched_dir"]) / "lib" / abi / "libroblox.so"
    if not lib.exists():
        raise SystemExit("run `./pbx patch` first")

    syms = read_dynsym(lib)
    natives = [s["name"] for s in syms
               if s["shndx"] != 0 and s["name"].startswith("Java_")]
    has_onload = any(s["name"] == "JNI_OnLoad" and s["shndx"] != 0 for s in syms)

    print(f"JNI_OnLoad: {'yes' if has_onload else 'NO'}")
    print(f"exported Java_* natives: {len(natives)}")

    by_class: dict[str, list[str]] = {}
    for n in natives:
        m = re.match(r"Java_([0-9a-zA-Z_]+?)_(\w+)__?(.*)$", n)
        if not m:
            continue
        cls = m.group(1)
        by_class.setdefault(cls, []).append(f"{m.group(2)}{(':' + m.group(3)) if m.group(3) else ''}")

    show_all = "--all" in argv
    print("\n=== classes with bootstrapping-relevant natives ===")
    for cls in sorted(by_class):
        methods = by_class[cls]
        interesting = [x for x in methods if INTEREST.search(x.split(":")[0])]
        if interesting or show_all:
            print(f"\n{cls}  ({len(methods)} natives)")
            for meth in (methods if show_all else interesting)[:40]:
                print(f"    {meth}")

    if "-v" in argv or "--verbose" in argv:
        print("\n=== all classes ===")
        for cls in sorted(by_class):
            print(f"{cls}: {len(by_class[cls])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
