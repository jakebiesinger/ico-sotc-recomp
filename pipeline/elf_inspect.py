#!/usr/bin/env python3
"""elf_inspect.py -- Pure-Python inspector for PS3 Collection disc dumps, PARAM.SFO,
PPC64 PPU ELFs, and embedded SPU ELFs.

Works on both Windows and Linux with zero third-party dependencies. Used by
recomp_pipeline.py to:
  - Validate a user's PS3_GAME dump (BCUS98259 USA Collection or standalone PSN)
  - Parse PARAM.SFO for title ID, version, and title string
  - Auto-detect the exact executable --code-end of a decrypted PPC64 ELF
    (preventing ppu_lifter.py from disassembling .rodata string tables)
  - Classify embedded Bluepoint SPU ELF images (Edge Geometry, Edge Zlib,
    Renderer_SPU, MultiStream Mixer, MultiStream DSP PIC overlay) and find
    each SPU image's executable code end.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

ELF_MAGIC = b"\x7fELF"
SFO_MAGIC = b"\x00PSF"
EM_PPC64 = 21
EM_SPU = 23
PT_LOAD = 1
PT_PROC_PARAM = 0x60000001
PT_PROC_PRX_PARAM = 0x60000002
PF_X = 0x1
SHF_EXECINSTR = 0x4


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# ---------------------------------------------------------------------------
# PARAM.SFO parser
# ---------------------------------------------------------------------------

def parse_param_sfo(path: Path) -> dict[str, Any]:
    """Parse a PS3 PARAM.SFO file into a dict of key -> value."""
    data = path.read_bytes()
    if len(data) < 20 or data[:4] != SFO_MAGIC:
        raise ValueError(f"{path}: not a valid PARAM.SFO (missing \\x00PSF magic)")

    _version, key_table_off, data_table_off, entry_count = struct.unpack_from("<IIII", data, 4)
    result: dict[str, Any] = {}
    for i in range(entry_count):
        base = 20 + i * 16
        if base + 16 > len(data):
            break
        key_off, data_fmt, data_len, _data_max_len, data_off = struct.unpack_from("<HHIII", data, base)
        kstart = key_table_off + key_off
        kend = data.find(b"\x00", kstart)
        if kend < 0:
            continue
        key = data[kstart:kend].decode("utf-8", errors="replace")

        vstart = data_table_off + data_off
        vend = vstart + data_len
        if vend > len(data):
            continue
        raw = data[vstart:vend]
        if data_fmt == 0x0404 and len(raw) >= 4:
            result[key] = struct.unpack_from("<I", raw, 0)[0]
        elif data_fmt in (0x0204, 0x0004):
            result[key] = raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        else:
            result[key] = raw.hex()
    return result


# ---------------------------------------------------------------------------
# PPC64 PPU ELF inspection & --code-end detection
# ---------------------------------------------------------------------------

@dataclass
class PpuSegment:
    index: int
    p_type: int
    p_flags: int
    p_offset: int
    p_vaddr: int
    p_filesz: int
    p_memsz: int


@dataclass
class PpuElfReport:
    path: str
    size: int
    entry_opd: int
    segments: list[PpuSegment] = field(default_factory=list)
    prx_param_vaddr: int | None = None
    libstub_range: tuple[int, int] | None = None
    detected_code_end: int | None = None
    code_end_method: str = "unknown"
    text_vaddr_start: int | None = None
    text_vaddr_end: int | None = None


def _vaddr_to_offset(segments: list[PpuSegment], vaddr: int) -> int | None:
    for seg in segments:
        if seg.p_type == PT_LOAD and seg.p_vaddr <= vaddr < seg.p_vaddr + seg.p_filesz:
            return seg.p_offset + (vaddr - seg.p_vaddr)
    return None


def _read_be32(data: bytes, off: int) -> int | None:
    if off < 0 or off + 4 > len(data):
        return None
    return struct.unpack_from(">I", data, off)[0]


def _detect_code_end_from_sections(data: bytes, shoff: int, shentsize: int, shnum: int) -> int | None:
    if not shoff or not shnum or shentsize < 64:
        return None
    max_exec_end = 0
    for i in range(shnum):
        off = shoff + i * shentsize
        if off + 64 > len(data):
            break
        _name, sh_type, sh_flags, sh_addr, _sh_off, sh_size = struct.unpack_from(">IIQQQQ", data, off)
        if sh_type != 0 and (sh_flags & SHF_EXECINSTR) and sh_size > 0:
            end = sh_addr + sh_size
            if end > max_exec_end:
                max_exec_end = end
    return max_exec_end if max_exec_end > 0 else None


def _detect_code_end_from_prx_param(data: bytes, segments: list[PpuSegment], prx_vaddr: int) -> tuple[int | None, tuple[int, int] | None]:
    """Read sys_process_prx_info_t (PT_PROC_PRX_PARAM = 0x60000002).

    Layout (all big-endian u32):
      +0x00 size (0x3C)
      +0x04 magic (0x1B434CEC)
      +0x08 version
      +0x0C pad0
      +0x10 libent_start
      +0x14 libent_end
      +0x18 libstub_start
      +0x1C libstub_end
    Each sys_prx_stub_module_info entry (0x2C bytes, size field at +0x00) points
    to its import stub trampolines at +0x24 (fstub_table) with function count
    at +0x06 (u16). Each PS3 PPU import stub is 0x20 bytes (8 instructions).
    """
    off = _vaddr_to_offset(segments, prx_vaddr)
    if off is None or off + 0x20 > len(data):
        return None, None
    size, magic, _ver, _pad, _ent_s, _ent_e, stub_s, stub_e = struct.unpack_from(">IIIIIIII", data, off)
    if magic != 0x1B434CEC or stub_s == 0 or stub_e <= stub_s:
        return None, None

    # Walk sys_prx_stub_module_info records to find the highest import trampoline address.
    max_trampoline_end = 0
    cur_va = stub_s
    guard = 0
    while cur_va < stub_e and guard < 256:
        guard += 1
        rec_off = _vaddr_to_offset(segments, cur_va)
        if rec_off is None or rec_off + 0x2C > len(data):
            break
        rec_size = data[rec_off]
        if rec_size < 0x2C:
            rec_size = 0x2C
        func_count = struct.unpack_from(">H", data, rec_off + 0x06)[0]
        fstub_table_va = struct.unpack_from(">I", data, rec_off + 0x24)[0]
        # Walk each u32 pointer in fstub_table to find the actual stub trampoline addresses
        fstub_off = _vaddr_to_offset(segments, fstub_table_va) if fstub_table_va else None
        if fstub_off is not None and func_count > 0:
            for idx in range(func_count):
                tramp_va = _read_be32(data, fstub_off + idx * 4)
                if tramp_va is not None and tramp_va >= 0x10000:
                    # Each standard Sony SDK PPU stub trampoline is 32 bytes (0x20)
                    tramp_end = tramp_va + 0x20
                    if tramp_end > max_trampoline_end:
                        max_trampoline_end = tramp_end
        cur_va += rec_size

    if max_trampoline_end > 0:
        return max_trampoline_end, (stub_s, stub_e)
    return None, (stub_s, stub_e)


def _detect_code_end_by_stub_pattern(data: bytes, seg: PpuSegment) -> int | None:
    """Fallback scanner: find the last PS3 PPU import stub trampoline in PT_LOAD[0].

    Standard PS3 .lib.stub trampolines are 8-word (0x20 byte) blocks ending in
    `mtctr r12; bctr` (0x7D8903A6, 0x4E800420) or `bctrl` preceded by
    `std r2, 0x28(r1)` (0xF8410028) / `lwz r12, ...` / `lwz r2, 4(r11)`.
    """
    start = seg.p_offset
    end = min(len(data), seg.p_offset + seg.p_filesz)
    # Search for the classic Sony SDK stub epilogue: lwz r2, 4(r11); mtctr r12; bctr
    #   0x804B0004 (lwz r2, 4(r11)), 0x7D8903A6 (mtctr r12), 0x4E800420 (bctr)
    # Also accept: mtctr r12 (0x7D8903A6) followed immediately by bctr (0x4E800420)
    sig = struct.pack(">II", 0x7D8903A6, 0x4E800420)
    pos = data.rfind(sig, start, end)
    if pos < 0:
        return None
    # Align to end of the 4-byte bctr instruction (pos + 8)
    rel = (pos + 8) - start
    return seg.p_vaddr + rel


def analyze_ppu_elf(elf_path: Path) -> PpuElfReport:
    """Inspect a decrypted PS3 PPC64 ELF and determine its executable code_end."""
    data = elf_path.read_bytes()
    if len(data) < 64 or data[:4] != ELF_MAGIC:
        raise ValueError(f"{elf_path}: not a valid ELF file (is it still an encrypted SELF?)")
    ei_class, ei_data = data[4], data[5]
    if ei_class != 2 or ei_data != 2:
        raise ValueError(f"{elf_path}: expected 64-bit big-endian ELF (class={ei_class}, data={ei_data})")
    _e_type, e_machine = struct.unpack_from(">HH", data, 16)
    if e_machine != EM_PPC64:
        raise ValueError(f"{elf_path}: expected EM_PPC64 (21), got {e_machine}")

    e_entry, e_phoff, e_shoff = struct.unpack_from(">QQQ", data, 24)
    _e_flags, _e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from(">IHHHHH", data, 48)

    segments: list[PpuSegment] = []
    prx_param_vaddr: int | None = None
    exec_seg: PpuSegment | None = None

    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 56 > len(data):
            break
        p_type, p_flags, p_offset, p_vaddr, _p_paddr, p_filesz, p_memsz, _p_align = struct.unpack_from(
            ">IIQQQQQQ", data, off
        )
        seg = PpuSegment(i, p_type, p_flags, p_offset, p_vaddr, p_filesz, p_memsz)
        segments.append(seg)
        if p_type == PT_PROC_PRX_PARAM:
            prx_param_vaddr = p_vaddr
        if p_type == PT_LOAD and (p_flags & PF_X) and exec_seg is None:
            exec_seg = seg

    report = PpuElfReport(
        path=str(elf_path),
        size=len(data),
        entry_opd=e_entry,
        segments=segments,
        prx_param_vaddr=prx_param_vaddr,
        text_vaddr_start=exec_seg.p_vaddr if exec_seg else None,
        text_vaddr_end=(exec_seg.p_vaddr + exec_seg.p_filesz) if exec_seg else None,
    )

    # Strategy 1: ELF section headers (when not stripped)
    sec_end = _detect_code_end_from_sections(data, e_shoff, e_shentsize, e_shnum)
    if sec_end is not None:
        report.detected_code_end = sec_end
        report.code_end_method = "section_headers"
        return report

    # Strategy 2: PT_PROC_PRX_PARAM -> sys_prx_stub_module_info trampolines
    if prx_param_vaddr is not None:
        prx_end, libstub_range = _detect_code_end_from_prx_param(data, segments, prx_param_vaddr)
        report.libstub_range = libstub_range
        if prx_end is not None:
            report.detected_code_end = prx_end
            report.code_end_method = "prx_libstub_trampolines"
            return report

    # Strategy 3: Pattern scan for last Sony SDK stub trampoline in executable PT_LOAD
    if exec_seg is not None:
        pat_end = _detect_code_end_by_stub_pattern(data, exec_seg)
        if pat_end is not None:
            report.detected_code_end = pat_end
            report.code_end_method = "stub_pattern_scan"
            return report
        report.detected_code_end = exec_seg.p_vaddr + exec_seg.p_filesz
        report.code_end_method = "pt_load_exec_end"

    return report


# ---------------------------------------------------------------------------
# Embedded SPU ELF classification & code-end detection
# ---------------------------------------------------------------------------

@dataclass
class SpuElfReport:
    name: str
    path: str
    size: int
    sha256: str
    entry: int
    role: str
    detected_code_end: int | None


def classify_spu_elf(spu_path: Path) -> SpuElfReport:
    """Inspect a 32-bit big-endian EM_SPU ELF and classify its Bluepoint engine role."""
    data = spu_path.read_bytes()
    if len(data) < 52 or data[:4] != ELF_MAGIC or data[4] != 1 or data[5] != 2:
        raise ValueError(f"{spu_path}: not a 32-bit big-endian ELF")
    _e_type, e_machine = struct.unpack_from(">HH", data, 16)
    if e_machine != EM_SPU:
        raise ValueError(f"{spu_path}: expected EM_SPU (23), got {e_machine}")

    e_entry, e_phoff, e_shoff = struct.unpack_from(">III", data, 24)
    _e_flags, _e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from(">IHHHHH", data, 36)

    # Determine executable code end from section headers first, else executable PT_LOAD
    code_end: int | None = None
    if e_shoff and e_shnum and e_shentsize >= 40:
        max_end = 0
        for i in range(e_shnum):
            off = e_shoff + i * e_shentsize
            if off + 40 > len(data):
                break
            _name, sh_type, sh_flags, sh_addr, _sh_off, sh_size = struct.unpack_from(">IIIIII", data, off)
            if sh_type != 0 and (sh_flags & SHF_EXECINSTR) and sh_size > 0:
                max_end = max(max_end, sh_addr + sh_size)
        if max_end > 0:
            code_end = max_end

    if code_end is None and e_phoff and e_phnum and e_phentsize >= 32:
        max_end = 0
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            if off + 32 > len(data):
                break
            p_type, _p_off, p_vaddr, _p_paddr, p_filesz, _p_memsz, p_flags, _p_align = struct.unpack_from(
                ">IIIIIIII", data, off
            )
            if p_type == PT_LOAD and (p_flags & PF_X) and p_filesz > 0:
                max_end = max(max_end, p_vaddr + p_filesz)
        if max_end > 0:
            code_end = max_end

    # Classify Bluepoint engine SPU module role by embedded signatures & layout
    role = "generic_spu"
    if b"mstream_dsp" in data or (e_entry == 0x98 and len(data) < 20000):
        role = "multistream_dsp"
    elif b"MultiStream" in data or b"mstream" in data or (e_entry == 0x3050 and len(data) > 55000):
        role = "multistream_mixer"
    elif b"edgeZlib" in data or b"InflateLargeRawData" in data:
        role = "edge_zlib"
    elif b"JOBCRT" in data or b"edgeGeom" in data:
        role = "edge_geometry"
    elif b"Renderer_SPU" in data or b"ProcessCommand:" in data:
        role = "renderer_spu"

    return SpuElfReport(
        name=spu_path.stem,
        path=str(spu_path),
        size=len(data),
        sha256=sha256_file(spu_path),
        entry=e_entry,
        role=role,
        detected_code_end=code_end,
    )


# ---------------------------------------------------------------------------
# Disc dump inspection
# ---------------------------------------------------------------------------

def resolve_ps3_game_dir(path: Path) -> Path:
    if (path / "PS3_GAME").is_dir():
        return path / "PS3_GAME"
    return path


def find_first_existing(base: Path, candidates: list[str]) -> Path | None:
    for rel in candidates:
        p = base / rel
        if p.exists():
            return p
    return None


def inspect_disc_dump(game_dir: Path, profile: dict[str, Any], compute_hashes: bool = True) -> dict[str, Any]:
    """Validate a PS3_GAME folder against collection_bcus98259.json."""
    gd = resolve_ps3_game_dir(game_dir)
    report: dict[str, Any] = {
        "ps3_game_dir": str(gd),
        "exists": gd.is_dir(),
        "param_sfo": {},
        "title_id": None,
        "region_match": False,
        "games": {},
    }
    if not gd.is_dir():
        return report

    sfo_path = gd / "PARAM.SFO"
    if sfo_path.exists():
        sfo = parse_param_sfo(sfo_path)
        report["param_sfo"] = sfo
        tid = sfo.get("TITLE_ID")
        report["title_id"] = tid
        report["region_match"] = (tid == profile["collection"]["title_id"])

    for key, gprof in profile["games"].items():
        found_self = find_first_existing(gd, gprof["self_candidates"])
        missing_req = [r for r in gprof["required_files"] if not (gd / r).exists()]
        entry: dict[str, Any] = {
            "title": gprof["title"],
            "ready": found_self is not None and not missing_req,
            "self_path": str(found_self) if found_self else None,
            "missing_required": missing_req,
            "self_sha256": None,
            "self_hash_match": None,
        }
        if found_self and compute_hashes:
            h = sha256_file(found_self)
            entry["self_sha256"] = h
            expected = gprof.get("self_sha256")
            if expected:
                entry["self_hash_match"] = (h == expected)
        report["games"][key] = entry
    return report


def main() -> int:
    ap = argparse.ArgumentParser(description="Inspect a PS3 Collection disc dump or decrypted PPU/SPU ELF.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_disc = sub.add_parser("disc", help="Inspect a PS3_GAME disc dump directory")
    p_disc.add_argument("game_dir", type=Path)
    p_disc.add_argument("--profile", type=Path,
                        default=Path(__file__).resolve().parent.parent / "profiles" / "collection_bcus98259.json")
    p_disc.add_argument("--no-hash", action="store_true")

    p_elf = sub.add_parser("ppu-elf", help="Inspect a decrypted PPC64 PPU ELF and detect --code-end")
    p_elf.add_argument("elf", type=Path)

    p_spu = sub.add_parser("spu-elf", help="Inspect an extracted SPU ELF and classify its role")
    p_spu.add_argument("elf", type=Path)

    args = ap.parse_args()
    if args.cmd == "disc":
        prof = json.loads(args.profile.read_text(encoding="utf-8"))
        rep = inspect_disc_dump(args.game_dir, prof, compute_hashes=not args.no_hash)
        print(json.dumps(rep, indent=2))
        return 0
    if args.cmd == "ppu-elf":
        rep = analyze_ppu_elf(args.elf)
        d = asdict(rep)
        if rep.detected_code_end is not None:
            d["detected_code_end_hex"] = hex(rep.detected_code_end)
        print(json.dumps(d, indent=2))
        return 0
    if args.cmd == "spu-elf":
        rep = classify_spu_elf(args.elf)
        d = asdict(rep)
        d["entry_hex"] = hex(rep.entry)
        if rep.detected_code_end is not None:
            d["detected_code_end_hex"] = hex(rep.detected_code_end)
        print(json.dumps(d, indent=2))
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
