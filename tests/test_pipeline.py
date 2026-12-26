#!/usr/bin/env python3
"""Unit tests for pipeline/elf_inspect.py, pipeline/recomp_pipeline.py,
profiles/collection_bcus98259.json, and ico_sotc_launcher CLI."""

from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from pipeline.elf_inspect import (  # noqa: E402
    EM_PPC64,
    EM_SPU,
    PF_X,
    PT_LOAD,
    PT_PROC_PRX_PARAM,
    SHF_EXECINSTR,
    analyze_ppu_elf,
    classify_spu_elf,
    inspect_disc_dump,
    parse_param_sfo,
)
from pipeline.recomp_pipeline import (  # noqa: E402
    generate_overlay_glue,
    merge_and_write_ini,
    stage_vfs,
)


def make_param_sfo(entries: dict[str, str | int]) -> bytes:
    """Build a valid minimal PS3 PARAM.SFO binary."""
    keys = sorted(entries.keys())
    key_table = bytearray()
    data_table = bytearray()
    index = bytearray()

    for k in keys:
        v = entries[k]
        k_off = len(key_table)
        key_table.extend(k.encode("utf-8") + b"\x00")
        d_off = len(data_table)
        if isinstance(v, int):
            raw = struct.pack("<I", v)
            fmt = 0x0404
            max_len = 4
        else:
            raw = v.encode("utf-8") + b"\x00"
            fmt = 0x0204
            max_len = (len(raw) + 3) & ~3
            raw = raw.ljust(max_len, b"\x00")
        data_table.extend(raw)
        index.extend(struct.pack("<HHIII", k_off, fmt, len(raw), max_len, d_off))

    while len(key_table) % 4 != 0:
        key_table.append(0)
    key_table_off = 20 + len(index)
    data_table_off = key_table_off + len(key_table)
    header = struct.pack("<4sIIII", b"\x00PSF", 0x00000101, key_table_off, data_table_off, len(keys))
    return bytes(header + index + key_table + data_table)


def make_synthetic_ppc64_elf(
    code_bytes: bytes,
    rodata_bytes: bytes = b"MINO_A_WEAPON_ATK_FIX\x00/smallfishparam.sidb\x00",
    with_sections: bool = False,
    with_prx_param: bool = False,
) -> bytes:
    """Create a valid 64-bit big-endian EM_PPC64 ELF for testing code_end detection."""
    vaddr_base = 0x10000
    seg_off = 0x200
    payload = bytearray(code_bytes)
    code_end_va = vaddr_base + len(payload)

    phdrs: list[bytes] = []
    prx_vaddr = 0
    if with_prx_param:
        # Place 1 stub module record + fstub table + sys_process_prx_info_t in rodata
        while len(payload) % 16 != 0:
            payload.append(0)
        fstub_va = vaddr_base + len(payload)
        # Point stub trampoline at code_end_va - 0x20 (32-byte stub)
        payload.extend(struct.pack(">I", code_end_va - 0x20))

        mod_va = vaddr_base + len(payload)
        mod = bytearray(0x2C)
        mod[0] = 0x2C
        struct.pack_into(">H", mod, 0x06, 1)  # 1 imported function
        struct.pack_into(">I", mod, 0x24, fstub_va)
        payload.extend(mod)

        prx_vaddr = vaddr_base + len(payload)
        prx_info = struct.pack(
            ">IIIIIIII",
            0x3C,
            0x1B434CEC,
            1,
            0,
            0,
            0,
            mod_va,
            mod_va + 0x2C,
        )
        payload.extend(prx_info)

    payload.extend(rodata_bytes)
    filesz = len(payload)

    phdrs.append(
        struct.pack(">IIQQQQQQ", PT_LOAD, PF_X | 4, seg_off, vaddr_base, vaddr_base, filesz, filesz, 0x10000)
    )
    if with_prx_param:
        phdrs.append(
            struct.pack(">IIQQQQQQ", PT_PROC_PRX_PARAM, 4, seg_off + (prx_vaddr - vaddr_base), prx_vaddr, prx_vaddr, 0x3C, 0x3C, 4)
        )

    shoff = 0
    shnum = 0
    shdrs = b""
    if with_sections:
        shoff = seg_off + len(payload)
        shnum = 2
        null_sh = bytes(64)
        text_sh = struct.pack(
            ">IIQQQQIIQQ",
            1,
            1,  # SHT_PROGBITS
            SHF_EXECINSTR | 2,
            vaddr_base,
            seg_off,
            len(code_bytes),
            0,
            0,
            4,
            0,
        )
        shdrs = null_sh + text_sh

    ehdr = bytearray(64)
    ehdr[0:4] = b"\x7fELF"
    ehdr[4] = 2  # ELFCLASS64
    ehdr[5] = 2  # ELFDATA2MSB
    ehdr[6] = 1
    struct.pack_into(">HH", ehdr, 16, 2, EM_PPC64)
    struct.pack_into(">IQQQ", ehdr, 20, 1, 0x10000, 64, shoff)
    struct.pack_into(">IHHHHHH", ehdr, 48, 0, 64, 56, len(phdrs), 64, shnum, 0)

    blob = bytearray(ehdr)
    for p in phdrs:
        blob.extend(p)
    assert len(blob) <= seg_off
    blob.extend(bytes(seg_off - len(blob)))
    blob.extend(payload)
    blob.extend(shdrs)
    return bytes(blob)


def make_synthetic_spu_elf(entry: int, tag_bytes: bytes, text_size: int = 0x400) -> bytes:
    """Create a valid 32-bit big-endian EM_SPU ELF."""
    seg_off = 0x100
    body = bytearray(max(text_size, len(tag_bytes) + 64))
    body[0x40 : 0x40 + len(tag_bytes)] = tag_bytes

    ehdr = bytearray(52)
    ehdr[0:4] = b"\x7fELF"
    ehdr[4] = 1  # ELFCLASS32
    ehdr[5] = 2  # ELFDATA2MSB
    ehdr[6] = 1
    struct.pack_into(">HH", ehdr, 16, 2, EM_SPU)
    struct.pack_into(">IIII", ehdr, 20, 1, entry, 52, 0)
    struct.pack_into(">IHHHHHH", ehdr, 36, 0, 52, 32, 1, 40, 0, 0)

    phdr = struct.pack(">IIIIIIII", PT_LOAD, seg_off, entry & ~0xFF, entry & ~0xFF, text_size, text_size, PF_X | 4, 16)
    blob = bytearray(ehdr) + bytearray(phdr)
    blob.extend(bytes(seg_off - len(blob)))
    blob.extend(body)
    return bytes(blob)


class TestCollectionPipeline(unittest.TestCase):
    def setUp(self) -> None:
        self.profile = json.loads((REPO_ROOT / "profiles" / "collection_bcus98259.json").read_text(encoding="utf-8"))

    def test_profile_schema(self) -> None:
        self.assertEqual(self.profile["collection"]["title_id"], "BCUS98259")
        self.assertIn("ico", self.profile["games"])
        self.assertIn("sotc", self.profile["games"])
        self.assertEqual(self.profile["games"]["ico"]["ppu"]["code_end"], "0x3BC7B4")
        self.assertEqual(self.profile["games"]["sotc"]["ppu"]["code_end"], "auto")
        self.assertEqual(len(self.profile["games"]["ico"]["spu_images"]), 6)

    def test_param_sfo_parser(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "PARAM.SFO"
            p.write_bytes(make_param_sfo({"TITLE_ID": "BCUS98259", "TITLE": "ICO & Shadow of the Colossus", "BOOTABLE": 1}))
            parsed = parse_param_sfo(p)
            self.assertEqual(parsed["TITLE_ID"], "BCUS98259")
            self.assertEqual(parsed["TITLE"], "ICO & Shadow of the Colossus")
            self.assertEqual(parsed["BOOTABLE"], 1)

    def test_ppu_elf_code_end_detection_strategies(self) -> None:
        # 64 bytes of code ending in classic PS3 stub epilogue: mtctr r12; bctr
        code = b"\x60\x00\x00\x00" * 14 + struct.pack(">II", 0x7D8903A6, 0x4E800420)
        with tempfile.TemporaryDirectory() as td:
            # Strategy 1: section headers
            p1 = Path(td) / "sec.elf"
            p1.write_bytes(make_synthetic_ppc64_elf(code, with_sections=True))
            r1 = analyze_ppu_elf(p1)
            self.assertEqual(r1.code_end_method, "section_headers")
            self.assertEqual(r1.detected_code_end, 0x10000 + len(code))

            # Strategy 2: PT_PROC_PRX_PARAM libstub trampolines
            p2 = Path(td) / "prx.elf"
            p2.write_bytes(make_synthetic_ppc64_elf(code, with_sections=False, with_prx_param=True))
            r2 = analyze_ppu_elf(p2)
            self.assertEqual(r2.code_end_method, "prx_libstub_trampolines")
            self.assertEqual(r2.detected_code_end, 0x10000 + len(code))

            # Strategy 3: Fallback stub pattern scan
            p3 = Path(td) / "pat.elf"
            p3.write_bytes(make_synthetic_ppc64_elf(code, with_sections=False, with_prx_param=False))
            r3 = analyze_ppu_elf(p3)
            self.assertEqual(r3.code_end_method, "stub_pattern_scan")
            self.assertEqual(r3.detected_code_end, 0x10000 + len(code))

    def test_spu_classifier(self) -> None:
        cases = [
            ("dsp.elf", 0x98, b"mstream_dsp_reverb.pic", 0x2000, "multistream_dsp"),
            ("mix.elf", 0x3050, b"MultiStream audio engine", 0x10000, "multistream_mixer"),
            ("zlib.elf", 0x3050, b"edgeZlibFetchAndInflateLargeRawData", 0x8000, "edge_zlib"),
            ("geom.elf", 0x10, b"JOBCRT Ver13 edgeGeom", 0xA000, "edge_geometry"),
            ("ren.elf", 0x3050, b"Renderer_SPU ProcessCommand: %d", 0x5000, "renderer_spu"),
        ]
        with tempfile.TemporaryDirectory() as td:
            for name, entry, sig, sz, expected_role in cases:
                p = Path(td) / name
                p.write_bytes(make_synthetic_spu_elf(entry, sig, sz))
                rep = classify_spu_elf(p)
                self.assertEqual(rep.role, expected_role, f"failed classifying {name}")
                self.assertIsNotNone(rep.detected_code_end)

    def test_disc_inspection_and_vfs_staging(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ps3_game = root / "dump" / "PS3_GAME"
            (ps3_game / "USRDIR" / "ICO").mkdir(parents=True)
            (ps3_game / "USRDIR" / "SHADOW").mkdir(parents=True)
            (ps3_game / "PARAM.SFO").write_bytes(make_param_sfo({"TITLE_ID": "BCUS98259"}))
            (ps3_game / "USRDIR" / "ICO.self").write_bytes(b"SCE\x00dummy-ico")
            (ps3_game / "USRDIR" / "SHADOW.self").write_bytes(b"SCE\x00dummy-sotc")
            (ps3_game / "USRDIR" / "ICO" / "ico.psarc").write_bytes(b"PSARdummy")
            (ps3_game / "USRDIR" / "SHADOW" / "nico.psarc").write_bytes(b"PSARdummy")

            rep = inspect_disc_dump(root / "dump", self.profile, compute_hashes=False)
            self.assertTrue(rep["exists"])
            self.assertTrue(rep["region_match"])
            self.assertTrue(rep["games"]["ico"]["ready"])
            self.assertTrue(rep["games"]["sotc"]["ready"])

            inst = root / "install"
            stage_vfs(ps3_game, inst, ["ico", "sotc"], self.profile, "link")
            self.assertTrue((inst / "vfs" / "PS3_GAME" / "USRDIR" / "SHADOW" / "nico.psarc").exists())

    def test_ini_merge_preserves_user_edits(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ini = Path(td) / "ico.ini"
            meta = Path(td) / "install.json"
            merge_and_write_ini(
                ini, meta, "ico",
                {"PS3_VFS_ROOT": "/a", "ICO_60FPS": "1", "ICO_QUIET": "1"},
                {"PS3_VFS_ROOT"},
                "; header",
            )
            # User changes ICO_60FPS to 0, leaves ICO_QUIET untouched
            txt = ini.read_text(encoding="utf-8").replace("ICO_60FPS=1", "ICO_60FPS=0")
            ini.write_text(txt, encoding="utf-8")

            # Pipeline updates defaults (ICO_QUIET default -> 0, VFS -> /b)
            merge_and_write_ini(
                ini, meta, "ico",
                {"PS3_VFS_ROOT": "/b", "ICO_60FPS": "1", "ICO_QUIET": "0"},
                {"PS3_VFS_ROOT"},
                "; header",
            )
            merged = dict(
                line.split("=", 1) for line in ini.read_text(encoding="utf-8").splitlines() if "=" in line
            )
            self.assertEqual(merged["PS3_VFS_ROOT"], "/b")  # managed key updated
            self.assertEqual(merged["ICO_60FPS"], "0")      # user edit preserved
            self.assertEqual(merged["ICO_QUIET"], "0")      # untouched default updated

    def test_overlay_glue_generation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            generate_overlay_glue(d, [(4, "flashatrac_spu_recomp_register"), (4, "msdsp30000_spu_recomp_register")], "ico_register_spu_overlays")
            txt = (d / "spu_overlays_register.c").read_text(encoding="utf-8")
            self.assertIn("void ico_register_spu_overlays(void)", txt)
            self.assertIn("spu_begin_image(4);", txt)
            self.assertIn("flashatrac_spu_recomp_register();", txt)

    def test_launcher_cli_if_built(self) -> None:
        launcher = REPO_ROOT / "build" / "launcher" / "ico_sotc_launcher"
        if not launcher.exists():
            self.skipTest("launcher binary not built at build/launcher/ico_sotc_launcher")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "data").mkdir()
            (root / "vfs" / "PS3_GAME" / "USRDIR" / "ICO").mkdir(parents=True)
            (root / "ico").write_bytes(b"#!/bin/sh\n")
            os.chmod(root / "ico", 0o755)
            (root / "data" / "ICO.elf").write_bytes(b"\x7fELF")
            (root / "vfs" / "PS3_GAME" / "USRDIR" / "ICO" / "ico.psarc").write_bytes(b"PSAR")

            res = subprocess.run([str(launcher), "--status", "--install-dir", str(root)], capture_output=True, text=True, check=True)
            data = json.loads(res.stdout)
            self.assertTrue(data["games"]["ico"]["ready"])
            self.assertFalse(data["games"]["sotc"]["ready"])

            dry = subprocess.run(
                [str(launcher), "--ico", "--dry-run", "--install-dir", str(root), "--fps60=1", "--renderer=vulkan"],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("Launching ICO", dry.stdout)


if __name__ == "__main__":
    unittest.main()
