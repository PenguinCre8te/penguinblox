"""Neutralize bionic symbol versions in libroblox.so.

The APK's .so references glibc-incompatible versioned symbols (`pthread_create@LIBC`
etc. from bionic's version nodes). Loading it on glibc fails with
"version `LIBC' not found". This tool copies the library to workspace/patched/ and
rewrites `.gnu.version` entries for SHN_UNDEF symbols to VER_NDX_GLOBAL (1), making
them unversioned so they bind to glibc's default versions. VERDEF/exports
(`JNI_OnLoad@@LIBROBLOX`, `Java_*`) are left untouched.

Pure-Python ELF64 surgery; the original APK is never modified.
"""

from __future__ import annotations

import json
import shutil
import struct
import sys
from pathlib import Path

import cache
from common import ensure_dir, get_logger, load_config, resolve, sha256_file

log = get_logger("patch")

SHT_DYNSYM = 11
SHT_GNU_VERSYM = 0x6FFFFFFF
SHN_UNDEF = 0
VER_NDX_GLOBAL = 1
ELF64_SYM_SIZE = 24
ELF64_SHDR_SIZE = 64

META_NAME = "patch-manifest.json"


class Elf64:
    def __init__(self, path: Path, writable: bool = True):
        self.path = path
        # The patcher rewrites the file, so it needs write access.  Read-only
        # callers (symbol audits, inspection) must ask for it explicitly: Linux
        # refuses to open-for-write a binary that is currently executing
        # (ETXTBSY), which would otherwise make `./pbx check` fail while a
        # loader is running.
        self.fh = open(path, "r+b" if writable else "rb")
        hdr = self.fh.read(64)
        if hdr[:4] != b"\x7fELF" or hdr[4] != 2 or hdr[5] != 1:
            raise ValueError(f"not a little-endian ELF64 file: {path}")
        (self.e_type, self.e_machine) = struct.unpack_from("<HH", hdr, 16)
        self.e_phoff = struct.unpack_from("<Q", hdr, 32)[0]
        self.e_shoff, self.e_flags, self.e_ehsize, self.e_phentsize, self.e_phnum, \
            self.e_shentsize, self.e_shnum, self.e_shstrndx = struct.unpack_from(
                "<QIHHHHHH", hdr, 40)
        self.sections = self._read_sections()

    def _read_sections(self) -> dict[str, dict]:
        if self.e_shnum == 0:
            return {}
        self.fh.seek(self.e_shoff)
        raw = self.fh.read(self.e_shentsize * self.e_shnum)
        shdrs = []
        for i in range(self.e_shnum):
            off = i * self.e_shentsize
            (name, typ, flags, addr, offset, size, link, info, addralign,
             entsize) = struct.unpack_from("<IIQQQQIIQQ", raw, off)
            shdrs.append({"name_off": name, "type": typ, "offset": offset,
                          "size": size, "entsize": entsize, "link": link})
        # section name string table
        strtab = shdrs[self.e_shstrndx]
        self.fh.seek(strtab["offset"])
        strdata = self.fh.read(strtab["size"])
        out = {}
        for sh in shdrs:
            end = strdata.find(b"\x00", sh["name_off"])
            name = strdata[sh["name_off"]:end].decode("ascii", "replace")
            sh["name"] = name
            if name:
                out[name] = sh
        return out

    def patch_und_versions(self) -> tuple[int, int]:
        """Set versym=GLOBAL for every SHN_UNDEF dynsym entry. Returns (changed, total_und)."""
        dynsym = self.sections.get(".dynsym")
        versym = self.sections.get(".gnu.version")
        if not dynsym or not versym:
            raise RuntimeError("missing .dynsym/.gnu.version — is this an Android .so?")
        count = dynsym["size"] // ELF64_SYM_SIZE
        if versym["size"] < count * 2:
            raise RuntimeError(".gnu.version smaller than .dynsym")

        self.fh.seek(dynsym["offset"])
        syms = self.fh.read(dynsym["size"])
        self.fh.seek(versym["offset"])
        vers = self.fh.read(count * 2)

        changed = 0
        total_und = 0
        new = bytearray(vers)
        for i in range(count):
            st_shndx = struct.unpack_from("<H", syms, i * ELF64_SYM_SIZE + 6)[0]
            if st_shndx != SHN_UNDEF:
                continue
            total_und += 1
            old = struct.unpack_from("<H", vers, i * 2)[0]
            if old != VER_NDX_GLOBAL:
                struct.pack_into("<H", new, i * 2, VER_NDX_GLOBAL)
                changed += 1

        if changed:
            self.fh.seek(versym["offset"])
            self.fh.write(new)
            self.fh.flush()
        return changed, total_und

    def _find_dynamic(self) -> tuple[int, int] | None:
        """(file offset, file size) of PT_DYNAMIC."""
        for i in range(self.e_phnum):
            self.fh.seek(self.e_phoff + i * self.e_phentsize)
            ph = self.fh.read(self.e_phentsize)
            p_type = struct.unpack_from("<I", ph, 0)[0]
            if p_type == 2:  # PT_DYNAMIC
                p_offset = struct.unpack_from("<Q", ph, 8)[0]
                p_filesz = struct.unpack_from("<Q", ph, 32)[0]
                return p_offset, p_filesz
        return None

    def _rw_dynamic(self, mutate) -> bool:
        """Read PT_DYNAMIC entries, let mutate(list) edit them, write back."""
        loc = self._find_dynamic()
        if not loc:
            return False
        off, size = loc
        self.fh.seek(off)
        raw = self.fh.read(size)
        entries: list[tuple[int, int]] = []
        for i in range(0, size, 16):
            tag, val = struct.unpack_from("<QQ", raw, i)
            entries.append((tag, val))
            if tag == 0:  # DT_NULL terminates
                break
        before = list(entries)
        mutate(entries)
        if entries == before:
            return False
        out = bytearray()
        for tag, val in entries:
            out += struct.pack("<QQ", tag, val)
        used = len(before) * 16
        while len(out) < used:
            out += struct.pack("<QQ", 0, 0)
        self.fh.seek(off)
        self.fh.write(out[:used])
        self.fh.flush()
        return True

    def _find_dynamic(self) -> tuple[int, int] | None:
        """Return (file_offset, filesz) of PT_DYNAMIC, or None."""
        self.fh.seek(self.e_phoff)
        raw = self.fh.read(self.e_phentsize * self.e_phnum)
        for i in range(self.e_phnum):
            off = i * self.e_phentsize
            p_type = struct.unpack_from("<I", raw, off)[0]
            if p_type == 2:  # PT_DYNAMIC
                p_offset = struct.unpack_from("<Q", raw, off + 8)[0]
                p_filesz = struct.unpack_from("<Q", raw, off + 32)[0]
                return p_offset, p_filesz
        return None

    def _vaddr_to_off(self, vaddr: int) -> int | None:
        """Convert a virtual address to a file offset using PT_LOAD."""
        self.fh.seek(self.e_phoff)
        raw = self.fh.read(self.e_phentsize * self.e_phnum)
        for i in range(self.e_phnum):
            off = i * self.e_phentsize
            p_type = struct.unpack_from("<I", raw, off)[0]
            if p_type != 1:  # PT_LOAD
                continue
            p_offset = struct.unpack_from("<Q", raw, off + 8)[0]
            p_vaddr = struct.unpack_from("<Q", raw, off + 16)[0]
            p_filesz = struct.unpack_from("<Q", raw, off + 32)[0]
            if p_vaddr <= vaddr < p_vaddr + p_filesz:
                return p_offset + (vaddr - p_vaddr)
        return None

    def _off_to_vaddr(self, file_off: int) -> int | None:
        """Convert a file offset to a virtual address using PT_LOAD."""
        self.fh.seek(self.e_phoff)
        raw = self.fh.read(self.e_phentsize * self.e_phnum)
        for i in range(self.e_phnum):
            off = i * self.e_phentsize
            p_type = struct.unpack_from("<I", raw, off)[0]
            if p_type != 1:
                continue
            p_offset = struct.unpack_from("<Q", raw, off + 8)[0]
            p_vaddr = struct.unpack_from("<Q", raw, off + 16)[0]
            p_filesz = struct.unpack_from("<Q", raw, off + 32)[0]
            if p_offset <= file_off < p_offset + p_filesz:
                return p_vaddr + (file_off - p_offset)
        return None

    def dynsyms(self) -> list[dict]:
        """Dynamic symbols read through PT_DYNAMIC, not the section table.

        The patcher zeroes the section-header table on purpose (see
        unpack_android_rela: it lies in the .bss gap that must stay zero), so a
        section-based reader sees an empty .dynsym even though the dynamic
        linker resolves this file fine. Resolve DT_SYMTAB / DT_STRTAB and count
        the symbols through DT_HASH (nchain) or DT_GNU_HASH (walk the chains).

        Undefined symbols live below DT_GNU_HASH's symoffset, but the hash walk
        yields the full table length, so they are covered. Returns the same
        dicts as the section reader: {name, bind, type, shndx}.
        """
        DT_HASH, DT_STRTAB, DT_SYMTAB, DT_STRSZ = 4, 5, 6, 10
        DT_GNU_HASH = 0x6FFFFEF5
        loc = self._find_dynamic()
        if not loc:
            return []
        d_off, d_size = loc
        self.fh.seek(d_off)
        raw = self.fh.read(d_size)
        ent: dict[int, int] = {}
        for i in range(0, d_size, 16):
            tag, val = struct.unpack_from("<QQ", raw, i)
            ent[tag] = val
            if tag == 0:
                break
        if not ent.get(DT_SYMTAB) or not ent.get(DT_STRTAB):
            return []
        symtab_off = self._vaddr_to_off(ent[DT_SYMTAB])
        strtab_off = self._vaddr_to_off(ent[DT_STRTAB])
        if symtab_off is None or strtab_off is None:
            return []

        count = 0
        if ent.get(DT_HASH):
            h_off = self._vaddr_to_off(ent[DT_HASH])
            if h_off is not None:
                self.fh.seek(h_off)
                count = struct.unpack_from("<I", self.fh.read(8), 4)[0]  # nchain
        if not count and ent.get(DT_GNU_HASH):
            g_off = self._vaddr_to_off(ent[DT_GNU_HASH])
            if g_off is not None:
                self.fh.seek(g_off)
                nbuckets, symoffset, bloom_size, _shift = struct.unpack(
                    "<IIII", self.fh.read(16))
                buckets_off = g_off + 16 + bloom_size * 8
                self.fh.seek(buckets_off)
                buckets = struct.unpack(f"<{nbuckets}I",
                                        self.fh.read(nbuckets * 4))
                chains_off = buckets_off + nbuckets * 4
                top = 0
                for b in buckets:
                    if b < symoffset:
                        continue
                    self.fh.seek(chains_off + (b - symoffset) * 4)
                    idx = b
                    while True:
                        val = struct.unpack("<I", self.fh.read(4))[0]
                        idx += 1
                        if val & 1:
                            break
                    top = max(top, idx)
                count = top
        if not count:
            return []

        strsz = ent.get(DT_STRSZ, 0)
        self.fh.seek(strtab_off)
        strs = self.fh.read(strsz) if strsz else self.fh.read(1 << 20)
        self.fh.seek(symtab_off)
        data = self.fh.read(count * ELF64_SYM_SIZE)

        out: list[dict] = []
        for i in range(count):
            off = i * ELF64_SYM_SIZE
            if off + ELF64_SYM_SIZE > len(data):
                break
            st_name = int.from_bytes(data[off:off + 4], "little")
            st_info = data[off + 4]
            st_shndx = int.from_bytes(data[off + 6:off + 8], "little")
            if st_name == 0 or st_name >= len(strs):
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

    @staticmethod
    def _sleb128(data: bytes, off: int) -> tuple[int, int]:
        result = 0
        shift = 0
        while True:
            b = data[off]
            off += 1
            result |= (b & 0x7F) << shift
            shift += 7
            if not (b & 0x80):
                break
        if shift < 64 and (b & 0x40):
            result |= -(1 << shift)
        return result, off

    @classmethod
    def _decode_android_rela(cls, blob: bytes) -> list[tuple[int, int, int]]:
        """Decode an APS2 packed RELA blob into (r_offset, r_info, r_addend) tuples.

        Format per AOSP linker_reloc_iterators.h for_all_packed_relocs():
          [optional 4-byte 'APS2' magic]
          sleb128 num_relocs
          sleb128 initial r_offset
          then groups:
            sleb128 group_size
            sleb128 group_flags
            [sleb128 group_r_offset_delta   if GROUPED_BY_OFFSET_DELTA (2)]
            [sleb128 group_r_info           if GROUPED_BY_INFO (1)]
            [sleb128 group_addend_delta     if HAS_ADDEND|GROUPED_BY_ADDEND (12)]
            per reloc in group:
              [sleb128 offset_delta         if not GROUPED_BY_OFFSET_DELTA]
              [sleb128 r_info               if not GROUPED_BY_INFO]
              [sleb128 addend_delta         if HAS_ADDEND only (8)]
        Offsets and addends are cumulative across the whole stream.
        """
        pos = 4 if blob[:4] == b"APS2" else 0
        num_relocs, pos = cls._sleb128(blob, pos)
        r_offset, pos = cls._sleb128(blob, pos)
        r_addend = 0
        relas: list[tuple[int, int, int]] = []
        idx = 0
        while idx < num_relocs:
            group_size, pos = cls._sleb128(blob, pos)
            group_flags, pos = cls._sleb128(blob, pos)
            group_r_offset_delta = 0
            if group_flags & 2:
                group_r_offset_delta, pos = cls._sleb128(blob, pos)
            group_r_info = 0
            if group_flags & 1:
                group_r_info, pos = cls._sleb128(blob, pos)
            flags_reloc = group_flags & 12  # HAS_ADDEND(8) | GROUPED_BY_ADDEND(4)
            if flags_reloc == 12:
                delta, pos = cls._sleb128(blob, pos)
                r_addend += delta
            elif flags_reloc != 8:
                r_addend = 0  # neither or grouped-by-addend-without-has-addend
            for _ in range(group_size):
                if group_flags & 2:
                    r_offset += group_r_offset_delta
                else:
                    delta, pos = cls._sleb128(blob, pos)
                    r_offset += delta
                if group_flags & 1:
                    r_info = group_r_info
                else:
                    r_info, pos = cls._sleb128(blob, pos)
                if flags_reloc == 8:
                    delta, pos = cls._sleb128(blob, pos)
                    r_addend += delta
                relas.append((r_offset & ((1 << 64) - 1),
                              r_info & ((1 << 64) - 1),
                              r_addend))
                idx += 1
        if pos != len(blob):
            raise RuntimeError(
                f"android_rela decode consumed {pos} of {len(blob)} bytes")
        return relas

    def unpack_android_rela(self) -> bool:
        """Convert DT_ANDROID_RELA packed relocations to a standard .rela.dyn.

        glibc's ld.so only understands DT_RELA/DT_RELASZ; DT_ANDROID_RELA is
        an Android-OS extension. Decode the APS2 blob, append a standard
        Elf64_Rela array at end-of-file, extend the covering PT_LOAD, and
        retag DT_ANDROID_RELA/DT_ANDROID_RELASZ → DT_RELA/DT_RELASZ.
        Returns True if conversion happened (False if no android rela present).
        """
        loc = self._find_dynamic()
        if not loc:
            return False
        d_off, d_size = loc
        self.fh.seek(d_off)
        raw = self.fh.read(d_size)
        entries: list[tuple[int, int]] = []
        for i in range(0, d_size, 16):
            tag, val = struct.unpack_from("<QQ", raw, i)
            entries.append((tag, val))
            if tag == 0:
                break

        DT_ANDROID_RELA = 0x60000011
        DT_ANDROID_RELASZ = 0x60000012
        idx_rel = idx_sz = None
        for i, (tag, val) in enumerate(entries):
            if tag == DT_ANDROID_RELA:
                idx_rel = i
            elif tag == DT_ANDROID_RELASZ:
                idx_sz = i
        if idx_rel is None or idx_sz is None:
            return False  # nothing to convert

        packed_vaddr = entries[idx_rel][1]
        packed_size = entries[idx_sz][1]
        packed_off = self._vaddr_to_off(packed_vaddr)
        if packed_off is None:
            raise RuntimeError(
                f"DT_ANDROID_RELA vaddr {packed_vaddr:#x} not in any PT_LOAD")

        self.fh.seek(packed_off)
        blob = self.fh.read(packed_size)
        relas = self._decode_android_rela(blob)
        if not relas:
            return False

        # Build standard Elf64_Rela array: {r_offset, r_info, r_addend}.
        rela_data = bytearray()
        for r_offset, r_info, r_addend in relas:
            rela_data += struct.pack("<QQq", r_offset, r_info, r_addend)

        # Find the last PT_LOAD and compute where the rela blob must sit
        # in the file so its vaddr falls AFTER the segment's memsz end
        # (i.e. past the .bss zero-fill region). Extending p_filesz over
        # the .bss gap would expose build-metadata garbage as .bss contents.
        self.fh.seek(self.e_phoff)
        phraw = self.fh.read(self.e_phentsize * self.e_phnum)
        last_load = None
        for i in range(self.e_phnum):
            off = i * self.e_phentsize
            if struct.unpack_from("<I", phraw, off)[0] == 1:
                last_load = off
        if last_load is None:
            raise RuntimeError("no PT_LOAD found")
        p_offset = struct.unpack_from("<Q", phraw, last_load + 8)[0]
        p_vaddr = struct.unpack_from("<Q", phraw, last_load + 16)[0]
        p_filesz = struct.unpack_from("<Q", phraw, last_load + 32)[0]
        p_memsz = struct.unpack_from("<Q", phraw, last_load + 40)[0]

        # vaddr for a given file offset in this segment:
        #   vaddr = p_vaddr + (file_off - p_offset)
        # We want the rela blob's vaddr >= p_vaddr + p_memsz (past .bss).
        # Solve for the minimum file offset:
        min_vaddr = p_vaddr + p_memsz
        min_off = p_offset + (min_vaddr - p_vaddr)  # = p_offset + p_memsz
        # Page-align the vaddr (kernel requires vaddr ≡ offset mod page).
        page = 0x1000
        min_vaddr = (min_vaddr + page - 1) & ~(page - 1)
        min_off = p_offset + (min_vaddr - p_vaddr)

        self.fh.seek(0, 2)
        file_end = self.fh.tell()
        new_off = max(file_end, min_off)
        new_off = (new_off + 7) & ~7
        # Zero the gap between the original p_filesz end and the new data.
        # That region contains build-metadata garbage (and section headers,
        # which the dynamic linker doesn't read). Extending p_filesz would
        # expose it as .bss contents; zeroing preserves .bss semantics.
        orig_filesz_end = p_offset + p_filesz
        if new_off > orig_filesz_end:
            self.fh.seek(orig_filesz_end)
            self.fh.write(b"\x00" * (new_off - orig_filesz_end))
        pad = new_off - file_end
        if pad > 0:
            self.fh.seek(file_end)
            self.fh.write(b"\x00" * pad)
        self.fh.write(rela_data)
        self.fh.flush()
        new_file_end = new_off + len(rela_data)

        # Extend the last PT_LOAD's p_filesz/p_memsz to cover the new data.
        # Because we placed the data past the original memsz, the former
        # .bss gap stays zero-filled (the kernel zeroes p_memsz-p_filesz).
        phdr = bytearray(phraw[last_load:last_load + self.e_phentsize])
        struct.pack_into("<Q", phdr, 32, new_file_end - p_offset)  # p_filesz
        struct.pack_into("<Q", phdr, 40, max(p_memsz, new_file_end - p_offset))  # p_memsz
        self.fh.seek(self.e_phoff + last_load)
        self.fh.write(phdr)
        self.fh.flush()

        new_vaddr = self._off_to_vaddr(new_off)
        if new_vaddr is None:
            raise RuntimeError(
                f"appended rela at off {new_off:#x} not covered by any PT_LOAD")

        # Retag dynamic entries in place (same 16-byte slot).
        entries[idx_rel] = (7, new_vaddr)    # DT_RELA
        entries[idx_sz] = (8, len(rela_data))  # DT_RELASZ
        out = bytearray()
        for tag, val in entries:
            out += struct.pack("<QQ", tag, val)
        self.fh.seek(d_off)
        self.fh.write(out[:d_size])
        self.fh.flush()

        # Close virtual-address gaps between consecutive PT_LOAD segments that
        # contain relocations. Bionic's linker maps the whole span contiguously;
        # glibc's relies on the kernel's per-PT_LOAD mapping which leaves gaps
        # unmapped → SIGSEGV when a RELATIVE reloc writes into one.
        self._close_load_gaps(relas)
        return True

    def _close_load_gaps(self, relas: list[tuple[int, int, int]]) -> None:
        """Extend earlier PT_LOAD memsz so no relocation target falls in a gap."""
        self.fh.seek(self.e_phoff)
        phraw = self.fh.read(self.e_phentsize * self.e_phnum)
        loads: list[tuple[int, int, int, int]] = []  # (phdr_off, vaddr, filesz, memsz)
        for i in range(self.e_phnum):
            off = i * self.e_phentsize
            p_type = struct.unpack_from("<I", phraw, off)[0]
            if p_type != 1:
                continue
            p_offset = struct.unpack_from("<Q", phraw, off + 8)[0]
            p_vaddr = struct.unpack_from("<Q", phraw, off + 16)[0]
            p_filesz = struct.unpack_from("<Q", phraw, off + 32)[0]
            p_memsz = struct.unpack_from("<Q", phraw, off + 40)[0]
            loads.append((off, p_vaddr, p_filesz, p_memsz))
        if len(loads) < 2:
            return
        # Find reloc offsets that fall in a gap between segment i and i+1.
        rela_offs = sorted(o for o, _, _ in relas)
        changed = False
        for i in range(len(loads) - 1):
            _, v0, _, mem0 = loads[i]
            _, v1, _, _ = loads[i + 1]
            seg0_end = v0 + mem0
            if seg0_end >= v1:
                continue  # no gap
            # Any reloc in [seg0_end, v1)?
            import bisect
            lo = bisect.bisect_left(rela_offs, seg0_end)
            hi = bisect.bisect_left(rela_offs, v1)
            if lo == hi:
                continue  # gap is clean
            # Extend segment i's memsz to reach segment i+1's vaddr.
            phdr_off = loads[i][0]
            new_memsz = v1 - v0
            phdr = bytearray(phraw[phdr_off:phdr_off + self.e_phentsize])
            struct.pack_into("<Q", phdr, 40, new_memsz)  # p_memsz
            self.fh.seek(self.e_phoff + phdr_off)
            self.fh.write(phdr)
            self.fh.flush()
            loads[i] = (phdr_off, v0, loads[i][2], new_memsz)
            changed = True
            log.info("  extended PT_LOAD memsz %x -> %x to close gap before %x",
                     mem0, new_memsz, v1)
        return changed

    def strip_verneed(self) -> bool:
        """Drop DT_VERNEED/DT_VERNEEDNUM, DT_VERSYM, and DT_VERDEF/DT_VERDEFNUM.

        Three-stage glibc incompatibility:
        1. glibc validates *every* verneed entry at load time ("version `LIBC'
           not found") even after all UND versyms were neutralized — so the
           verneed dynamic tags must go.
        2. With verneed stripped, l->l_versions stays NULL, but do-rel.h still
           computes &l->l_versions[ndx] whenever DT_VERSYM is present and
           dereferences it in resolve_map() -> SIGSEGV. Removing DT_VERSYM
           makes the relocator take the version=NULL path (fully unversioned).
        3. If VERDEF remains, _dl_check_map_versions still walks the VERDEF
           section, finds ndx_high > 0, allocates l_versions, then does
           D_PTR(map, l_info[VERSYMIDX(DT_VERSYM)]) on the now-NULL tag and
           SIGSEGVs. So VERDEF/VERDEFNUM must go too.
        The sections themselves stay; ld.so only reads them via the tags."""
        DT_VERNEED = 0x6FFFFFFE
        DT_VERNEEDNUM = 0x6FFFFFFF
        DT_VERSYM = 0x6FFFFFF0
        DT_VERDEF = 0x6FFFFFFC
        DT_VERDEFNUM = 0x6FFFFFFD
        _strip = (DT_VERNEED, DT_VERNEEDNUM, DT_VERSYM, DT_VERDEF, DT_VERDEFNUM)

        def mutate(entries):
            entries[:] = [(t, v) for (t, v) in entries if t not in _strip]
            entries.append((0, 0))

        return self._rw_dynamic(mutate)

    def clear_df1_pie(self) -> bool:
        """Clear DF_1_PIE in DT_FLAGS_1 so libtrampoline.so (built as a PIE
        executable) can be dlopen()ed."""
        DT_FLAGS_1 = 0x6FFFFFFB
        DF_1_PIE = 0x08000000

        def mutate(entries):
            for i, (t, v) in enumerate(entries):
                if t == DT_FLAGS_1 and (v & DF_1_PIE):
                    entries[i] = (t, v & ~DF_1_PIE)

        return self._rw_dynamic(mutate)

    def verneed_names(self) -> list[str]:
        """Names of version nodes the file requires (for reporting)."""
        sec = self.sections.get(".gnu.version_r")
        if not sec:
            return []
        self.fh.seek(sec["offset"])
        data = self.fh.read(sec["size"])
        # section links into .dynstr
        dynstr = self.sections.get(".dynstr")
        if not dynstr:
            return []
        self.fh.seek(dynstr["offset"])
        strs = self.fh.read(dynstr["size"])
        names: list[str] = []
        off = 0
        while off + 16 <= len(data):
            vn_version, vn_cnt, vn_file, vn_aux, vn_next = struct.unpack_from(
                "<HHIII", data, off)
            end = strs.find(b"\x00", vn_file)
            fname = strs[vn_file:end].decode("ascii", "replace")
            aoff = off + vn_aux
            for _ in range(vn_cnt):
                if aoff + 16 > len(data):
                    break
                vna_hash, vna_flags, vna_other, vna_name, vna_next = struct.unpack_from(
                    "<IHHII", data, aoff)
                end = strs.find(b"\x00", vna_name)
                vname = strs[vna_name:end].decode("ascii", "replace")
                names.append(f"{fname}:{vname}")
                if vna_next == 0:
                    break
                aoff += vna_next
            if vn_next == 0:
                break
            off += vn_next
        return names

    def close(self):
        self.fh.close()


def patch(force: bool = False) -> Path:
    """Patch libroblox.so and every other native lib of the primary ABI.

    Returns the patched primary library path. Runtime libs keep their relative
    layout under workspace/patched/lib/<abi>/ so they can share one LD_LIBRARY_PATH
    (some are dlopen()ed by the engine at runtime and need the same treatment).
    """
    cfg = load_config()
    abis = cfg["runtime"]["abis"]
    apk_lib = resolve(cfg["paths"]["apk_dir"]) / "lib"
    primary = apk_lib / abis[0] / "libroblox.so"
    if not primary.exists():
        raise SystemExit("patch: extracted libroblox.so missing; run `./pbx extract` first")

    outdir = ensure_dir(resolve(cfg["paths"]["patched_dir"]))
    meta_path = outdir / META_NAME
    src_sha = sha256_file(primary)
    if meta_path.exists() and not force:
        meta = json.loads(meta_path.read_text())
        if meta.get("source_sha256") == src_sha and (outdir / "libroblox.so").exists():
            log.info("patch cache hit: %s", outdir / "libroblox.so")
            return outdir / "libroblox.so"

    # Fresh output tree.
    import shutil

    for child in outdir.iterdir():
        if child.is_dir():
            shutil.rmtree(child)
        else:
            child.unlink()

    patched_manifest = []
    for abi in abis:
        srcdir = apk_lib / abi
        if not srcdir.is_dir():
            continue
        dstdir = ensure_dir(outdir / "lib" / abi)
        for src in sorted(srcdir.glob("*.so*")):
            dst = dstdir / src.name
            shutil.copy2(src, dst)
            try:
                elf = Elf64(dst)
                needed = elf.verneed_names()
                changed, total_und = elf.patch_und_versions()
                stripped = elf.strip_verneed()
                pie_cleared = elf.clear_df1_pie()
                unpacked = elf.unpack_android_rela()
                elf.close()
            except (ValueError, RuntimeError, struct.error) as exc:
                log.warning("skip %s: %s", src.name, exc)
                dst.unlink(missing_ok=True)
                continue
            dst.chmod(0o755)
            patched_manifest.append({
                "file": f"lib/{abi}/{src.name}",
                "und_versions_neutralized": changed,
                "und_total": total_und,
                "verneed_stripped": stripped,
                "pie_flag_cleared": pie_cleared,
                "android_rela_unpacked": unpacked,
                "version_nodes": needed,
            })
            if changed or stripped or pie_cleared or unpacked:
                log.info("  %-32s neutralized %d/%d refs, verneed=%s pie=%s android_rela=%s",
                         src.name, changed, total_und, stripped, pie_cleared, unpacked)

    # Convenience copy at <patched>/libroblox.so for the loader.
    import shutil as _shutil

    _shutil.copy2(outdir / "lib" / abis[0] / "libroblox.so", outdir / "libroblox.so")
    log.info("patched %d libraries -> %s", len(patched_manifest), outdir)

    meta_path.write_text(json.dumps({
        "source": str(primary),
        "source_sha256": src_sha,
        "patched_sha256": sha256_file(outdir / "libroblox.so"),
        "libraries": patched_manifest,
    }, indent=2))
    return outdir / "libroblox.so"


def main(argv: list[str]) -> int:
    path = patch(force="--force" in argv)
    print(path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
