#!/usr/bin/env python3
"""List the engine's FLog (DFLog) categories and where their levels live.

Every DFLog category the engine can emit is registered through a .bss
descriptor that a constructor fills in with

    adrp x8, <bss page>;  add x8, x8, #<desc off>    ; descriptor
    adrp x9, <rodata>;   add x9, x9, #<name off>     ; "CategoryName"
    strh w<default>, [x8]                            ; packed level word
    str  x9, [x8, #8]                                ; descriptor->name
    bl   <FLog register>

and every log site re-reads that word and skips the message unless its low
byte is >= 6 (see `implementation.md` → *Engine diagnostics*).  The default is 0x0300
(off) for the categories the engine ships quiet and 0x0406 (on) for the ones
it ships verbose, so a quiet category can be flipped on at runtime with

    PBX_POKE=<offset>:406 ./pbx run

This tool recovers the offsets so the loader's `PBX_POKE` does not need to be
hand-derived per engine version.  Usage: `python3 tools/dflog_names.py [lib]`.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import load_config, resolve  # noqa: E402

STR_X9_X8_8 = 0xF9000509


def segments(d: bytes) -> list[tuple[int, int, int, int]]:
    phoff = struct.unpack_from("<Q", d, 0x20)[0]
    phentsize = struct.unpack_from("<H", d, 0x36)[0]
    phnum = struct.unpack_from("<H", d, 0x38)[0]
    out = []
    for i in range(phnum):
        o = phoff + i * phentsize
        if struct.unpack_from("<I", d, o)[0] != 1:  # PT_LOAD
            continue
        flags = struct.unpack_from("<I", d, o + 4)[0]
        off = struct.unpack_from("<Q", d, o + 8)[0]
        va = struct.unpack_from("<Q", d, o + 16)[0]
        filesz = struct.unpack_from("<Q", d, o + 32)[0]
        out.append((flags, off, va, filesz))
    return out


def vaddr_to_off(segs, va: int):
    for _flags, off, v, filesz in segs:
        if v <= va < v + filesz:
            return off + (va - v)
    return None


def decode_adrp(w: int, pc: int):
    if (w & 0x9F000000) != 0x90000000:
        return None
    imm = (((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3)
    if imm & (1 << 20):
        imm -= 1 << 21
    return (w & 31), (pc & ~0xFFF) + (imm << 12)


def scan(path: Path) -> list[tuple[int, int | None, str]]:
    d = path.read_bytes()
    segs = segments(d)
    found = []
    for flags, off, va, size in segs:
        if not flags & 1:  # PF_X
            continue
        base = off - va
        for i in range(2, size // 4):
            pc = va + i * 4
            if struct.unpack_from("<I", d, base + pc)[0] != STR_X9_X8_8:
                continue
            desc = name = None
            default = None
            for j in range(1, 17):
                wj = struct.unpack_from("<I", d, base + pc - j * 4)[0]
                if (wj & 0x7F400000) == 0x11000000 and (wj & 31) == 8 and ((wj >> 5) & 31) == 8:
                    a = decode_adrp(struct.unpack_from("<I", d, base + pc - (j + 1) * 4)[0],
                                    pc - (j + 1) * 4)
                    if a and a[0] == 8:
                        desc = a[1] + ((wj >> 10) & 0xFFF)
                        break
            for j in range(1, 25):
                wj = struct.unpack_from("<I", d, base + pc - j * 4)[0]
                if (wj & 0xFFC0FFE0) == 0x79000100:  # strh w<Rt>, [x8]
                    rt = wj & 31
                    for k in range(1, 25):
                        wk = struct.unpack_from("<I", d, base + pc - (j + k) * 4)[0]
                        if (wk & 0xFFE00000) == 0x52800000 and (wk & 31) == rt:
                            default = (wk >> 5) & 0xFFFF
                            break
                    break
            for j in range(1, 17):
                wj = struct.unpack_from("<I", d, base + pc - j * 4)[0]
                if (wj & 0x7F400000) == 0x11000000 and (wj & 31) == 9:
                    a = decode_adrp(struct.unpack_from("<I", d, base + pc - (j + 1) * 4)[0],
                                    pc - (j + 1) * 4)
                    if a and a[0] == 9:
                        name = a[1] + ((wj >> 10) & 0xFFF)
                        break
                if (wj & 0x9F000000) == 0x10000000 and (wj & 31) == 9:  # adr x9
                    imm = (((wj >> 5) & 0x7FFFF) << 2) | ((wj >> 29) & 3)
                    if imm & (1 << 20):
                        imm -= 1 << 21
                    name = pc - j * 4 + imm
                    break
            if desc is None or name is None:
                continue
            no = vaddr_to_off(segs, name)
            if no is None:
                continue
            text = d[no:no + 48].split(b"\0")[0]
            try:
                text = text.decode()
            except UnicodeDecodeError:
                continue
            if not text or len(text) > 40 or " " in text:
                continue
            found.append((desc, default, text))
    dedup: dict[tuple[int, str], tuple[int, int | None, str]] = {}
    for desc, default, text in found:
        dedup.setdefault((desc, text), (desc, default, text))
    return sorted(dedup.values())


def main() -> int:
    abi = load_config()["runtime"]["abis"][0]
    lib = Path(sys.argv[1]) if len(sys.argv) > 1 else \
        resolve(f"workspace/apk/lib/{abi}/libroblox.so")
    if not lib.is_file():
        print(f"no such library: {lib}", file=sys.stderr)
        return 2
    for desc, default, text in scan(lib):
        d = f"0x{default:04x}" if default is not None else "?"
        print(f"{desc:#010x}  default={d:8s} poke={desc:#x}:406  {text}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
