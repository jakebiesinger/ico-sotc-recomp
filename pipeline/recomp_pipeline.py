#!/usr/bin/env python3
"""recomp_pipeline.py -- Unified cross-platform (Windows & Linux) static
recompilation pipeline for The ICO & Shadow of the Colossus Collection (PS3, BCUS98259).

No copyrighted game data, executables, firmware, or keys are shipped or
downloaded. Every input comes from the user's own legally dumped PS3 disc
(`PS3_GAME`) and PS3 firmware (`dev_flash`).

Subcommands:
  inspect   Check a PS3_GAME dump and report status for ICO and Shadow of the Colossus
  build     Decrypt (if needed), stage VFS, lift PPU+SPU, configure, compile, and install
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
import stat
import subprocess
import sys
import time
import urllib.request
import zipfile
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parent
DEFAULT_PROFILE = REPO_ROOT / "profiles" / "collection_bcus98259.json"

sys.path.insert(0, str(REPO_ROOT))
from pipeline.elf_inspect import (  # noqa: E402
    analyze_ppu_elf,
    classify_spu_elf,
    find_first_existing,
    inspect_disc_dump,
    resolve_ps3_game_dir,
    sha256_file,
)

IS_WINDOWS = platform.system() == "Windows"
_SPU_INC_RE = re.compile(r'#include\s+"(?:\.\./)+runtime/spu/([A-Za-z0-9_]+\.h)"')


class PipelineError(Exception):
    pass


def log(msg: str) -> None:
    print(msg, flush=True)


def warn(msg: str) -> None:
    print(f"[WARN] {msg}", flush=True)


def step(idx: int, total: int, label: str) -> None:
    print(f"\n==> [{idx}/{total}] {label}", flush=True)


def rmtree_safe(path: Path) -> None:
    def onerr(func, p, *_):
        try:
            os.chmod(p, stat.S_IWRITE)
            func(p)
        except OSError:
            pass

    for attempt in range(5):
        if not path.exists():
            return
        shutil.rmtree(path, onerror=onerr)
        if not path.exists():
            return
        time.sleep(0.4 * (attempt + 1))
    raise PipelineError(f"Could not remove directory {path}; close any program using it and retry.")


def run_cmd(cmd: list[Any], cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    str_cmd = [str(c) for c in cmd]
    log("  $ " + " ".join(f'"{c}"' if " " in c else c for c in str_cmd))
    kwargs: dict[str, Any] = {
        "cwd": cwd,
        "env": env,
        "stdout": subprocess.PIPE,
        "stderr": subprocess.STDOUT,
        "text": True,
        "encoding": "utf-8",
        "errors": "replace",
    }
    if IS_WINDOWS:
        kwargs["creationflags"] = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    proc = subprocess.Popen(str_cmd, **kwargs)
    assert proc.stdout is not None
    for line in proc.stdout:
        print(line.rstrip(), flush=True)
    rc = proc.wait()
    if rc != 0:
        raise PipelineError(f"Command failed (exit {rc}): {Path(str_cmd[0]).name}")


# ---------------------------------------------------------------------------
# Host toolchain setup (Windows clang-cl / Linux clang)
# ---------------------------------------------------------------------------

def find_vs_windows(explicit: str | None) -> Path:
    if explicit:
        return Path(explicit)
    vswhere = (
        Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
        / "Microsoft Visual Studio"
        / "Installer"
        / "vswhere.exe"
    )
    if not vswhere.exists():
        raise PipelineError("Visual Studio Build Tools not found (vswhere.exe missing).")
    out = subprocess.run(
        [
            str(vswhere),
            "-latest",
            "-products",
            "*",
            "-requires",
            "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "Microsoft.VisualStudio.Component.VC.Llvm.Clang",
            "Microsoft.VisualStudio.Component.VC.CMake.Project",
            "-property",
            "installationPath",
        ],
        capture_output=True,
        text=True,
        check=False,
    ).stdout.strip().splitlines()
    if not out:
        raise PipelineError("Visual Studio with C++ Build Tools + Clang component not found.")
    return Path(out[0])


def build_env_for_host(vs_path: str | None) -> dict[str, str]:
    if not IS_WINDOWS:
        return dict(os.environ)
    vs = find_vs_windows(vs_path)
    vcvars = vs / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not vcvars.exists():
        raise PipelineError(f"{vcvars} is missing.")
    out = subprocess.run(
        f'cmd /s /c ""{vcvars}" >nul && set"',
        capture_output=True,
        text=True,
        shell=True,
        check=False,
    ).stdout
    env: dict[str, str] = {}
    for line in out.splitlines():
        k, sep, v = line.partition("=")
        if sep:
            env[k] = v
    if "VCToolsInstallDir" not in env:
        raise PipelineError("vcvars64.bat failed to initialize VC environment.")
    llvm_bin = vs / "VC" / "Tools" / "Llvm" / "x64" / "bin"
    env["PATH"] = f"{llvm_bin};{env.get('PATH', env.get('Path', ''))}"
    return env


def fetch_sdl2_windows(profile: dict[str, Any], work_dir: Path, explicit_zip: Path | None) -> Path | None:
    if not IS_WINDOWS:
        return None
    meta = profile.get("sdl2_windows")
    if not meta:
        return None
    deps = work_dir / "deps"
    deps.mkdir(parents=True, exist_ok=True)
    zp = explicit_zip or (deps / meta["file"])
    try:
        if not zp.exists() or sha256_file(zp) != meta["sha256"]:
            if explicit_zip:
                raise PipelineError(f"{zp} SHA-256 does not match {meta['file']}.")
            log(f"Downloading {meta['file']} ({meta['size_mb']} MB)...")
            tmp = zp.with_suffix(".part")
            with urllib.request.urlopen(meta["url"], timeout=120) as resp, open(tmp, "wb") as f:
                shutil.copyfileobj(resp, f)
            if sha256_file(tmp) != meta["sha256"]:
                tmp.unlink()
                raise PipelineError(f"Downloaded {meta['file']} failed SHA-256 verification.")
            tmp.replace(zp)
        out_dir = deps / meta["dir"]
        if not (out_dir / "cmake").exists():
            with zipfile.ZipFile(zp) as zf:
                zf.extractall(deps)
        return out_dir / "cmake"
    except Exception as exc:  # noqa: BLE001
        warn(f"SDL2 Windows download unavailable ({exc}); falling back to XInput-only build.")
        return None


# ---------------------------------------------------------------------------
# VFS staging (symlink / NTFS junction / copy)
# ---------------------------------------------------------------------------

def is_link_path(p: Path) -> bool:
    if p.is_symlink():
        return True
    try:
        return bool(os.lstat(p).st_file_attributes & 0x400)
    except (OSError, AttributeError):
        return False


def stage_vfs(game_dir: Path, install_dir: Path, games: list[str], profile: dict[str, Any], link_mode: str) -> None:
    dst = install_dir / "vfs" / "PS3_GAME"
    dst.parent.mkdir(parents=True, exist_ok=True)
    if is_link_path(dst):
        if dst.is_symlink():
            dst.unlink()
        else:
            os.rmdir(dst)

    if link_mode == "link":
        if dst.exists():
            raise PipelineError(
                f"{dst} already contains copied files; pass --link-mode copy or remove it first."
            )
        if IS_WINDOWS:
            subprocess.run(["cmd", "/c", "mklink", "/J", str(dst), str(game_dir)], check=True, capture_output=True)
        else:
            dst.symlink_to(game_dir, target_is_directory=True)
        log(f"Linked {dst} -> {game_dir}")
        return

    rel_entries: list[str] = list(profile["collection"].get("shared_files", []))
    for gkey in games:
        for item in profile["games"][gkey].get("copy_entries", []):
            if item not in rel_entries:
                rel_entries.append(item)

    files: list[Path] = []
    for rel in rel_entries:
        src = game_dir / rel
        if src.is_dir():
            files.extend(p for p in src.rglob("*") if p.is_file())
        elif src.exists():
            files.append(src)

    total_bytes = 0
    for src in files:
        out = dst / src.relative_to(game_dir)
        out.parent.mkdir(parents=True, exist_ok=True)
        if not (out.exists() and out.stat().st_size == src.stat().st_size):
            shutil.copyfile(src, out)
        total_bytes += src.stat().st_size
    log(f"Staged {len(files)} files ({total_bytes / (1 << 30):.2f} GiB) into {dst}")


# ---------------------------------------------------------------------------
# Decryption & PPU/SPU lifting
# ---------------------------------------------------------------------------

def obtain_elf(
    gkey: str,
    gprof: dict[str, Any],
    game_dir: Path,
    work_dir: Path,
    explicit_elf: Path | None,
    rpcs3: Path | None,
    allow_unknown: bool,
) -> Path:
    work_elf = work_dir / "input" / gprof["elf_name"]
    work_elf.parent.mkdir(parents=True, exist_ok=True)
    if work_elf.exists():
        work_elf.unlink()

    if explicit_elf is not None:
        if not explicit_elf.exists():
            raise PipelineError(f"--{gkey}-elf not found: {explicit_elf}")
        shutil.copyfile(explicit_elf, work_elf)
    else:
        if rpcs3 is None:
            raise PipelineError(
                f"Provide --{gkey}-elf (decrypted ELF) or --rpcs3 to decrypt {gprof['title']}'s SELF."
            )
        self_src = find_first_existing(game_dir, gprof["self_candidates"])
        if self_src is None:
            raise PipelineError(
                f"Could not locate {gprof['title']} SELF in {game_dir} (checked {gprof['self_candidates']})."
            )
        expected_self = gprof.get("self_sha256")
        if expected_self and sha256_file(self_src) != expected_self:
            msg = f"{self_src.name} SHA-256 differs from tested BCUS98259 release."
            if not allow_unknown:
                raise PipelineError(msg + " Pass --allow-unknown to continue anyway.")
            warn(msg)
        staged_self = work_dir / "input" / self_src.name
        shutil.copyfile(self_src, staged_self)
        log(f"Decrypting {self_src.name} via user's RPCS3...")
        run_cmd([rpcs3, "--no-gui", "--decrypt", staged_self])
        # RPCS3 writes <stem>.elf beside the input .self/.BIN
        produced = staged_self.with_suffix(".elf")
        if not produced.exists():
            produced_upper = staged_self.with_suffix(".ELF")
            if produced_upper.exists():
                produced = produced_upper
        if not produced.exists():
            raise PipelineError(
                f"RPCS3 did not create {produced.name}. See docs/DECRYPTING.md to decrypt manually."
            )
        if produced != work_elf:
            shutil.move(str(produced), str(work_elf))

    expected_elf = gprof.get("elf_sha256")
    if expected_elf:
        got = sha256_file(work_elf)
        if got != expected_elf:
            msg = f"{work_elf.name} SHA-256 ({got[:16]}...) differs from tested BCUS98259 release."
            if not allow_unknown:
                raise PipelineError(msg + " Pass --allow-unknown to continue with auto code-end detection.")
            warn(msg)

    return work_elf


def debase_spu_includes(directory: Path) -> None:
    for src in directory.glob("*.[ch]"):
        txt = src.read_text(encoding="utf-8", errors="ignore")
        updated = _SPU_INC_RE.sub(r'#include "\1"', txt)
        if updated != txt:
            src.write_text(updated, encoding="utf-8", newline="\n")


def lift_single_spu(
    py: Path,
    tools_dir: Path,
    spu_elf: Path,
    out_dir: Path,
    prefix: str,
    code_end: str | None,
    extra_funcs: str | None,
) -> None:
    if out_dir.exists():
        rmtree_safe(out_dir)
    out_dir.mkdir(parents=True)
    cmd: list[Any] = [
        py,
        tools_dir / "spu_lifter.py",
        spu_elf,
        "--auto-functions",
        spu_elf,
        "--symbol-prefix",
        prefix,
        "-o",
        out_dir,
        "--report",
        out_dir / "lift.json",
    ]
    if code_end:
        cmd.extend(["--code-end", code_end])
    if extra_funcs:
        cmd.extend(["--extra-funcs", extra_funcs])
    run_cmd(cmd)
    debase_spu_includes(out_dir)


def generate_overlay_glue(spu_out_dir: Path, registrations: list[tuple[int, str]], fn_name: str) -> None:
    """Emit spu_overlays_register.c so the port registers rebased SPU overlays
    (MultiStream DSP + flashATRAC) under the exact runtime SPU image id."""
    lines = [
        "/* Auto-generated by pipeline/recomp_pipeline.py -- do not edit. */",
        "#include <stdint.h>",
        "extern void spu_begin_image(int image_id);",
    ]
    for _img_id, sym in registrations:
        lines.append(f"extern void {sym}(void);")
    lines.append("")
    lines.append(f"void {fn_name}(void)")
    lines.append("{")
    for img_id, sym in registrations:
        lines.append(f"    spu_begin_image({img_id});")
        lines.append(f"    {sym}();")
    lines.append("    spu_begin_image(0);")
    lines.append("}")
    lines.append("")
    (spu_out_dir / "spu_overlays_register.c").write_text("\n".join(lines), encoding="utf-8", newline="\n")


def lift_game(
    gkey: str,
    gprof: dict[str, Any],
    elf_path: Path,
    dev_flash: Path | None,
    ps3recomp_dir: Path,
    py: Path,
    work_dir: Path,
    title_id: str | None,
    jobs: int,
) -> tuple[Path, Path]:
    tools = ps3recomp_dir / "tools"
    analysis_dir = work_dir / "analysis" / gkey
    recomp_dir = work_dir / "recompiled" / gkey
    spu_out_dir = work_dir / "spu" / gkey
    spu_raw_dir = work_dir / "spu_images" / gkey
    spu_reb_dir = work_dir / "spu_rebased" / gkey

    for d in (analysis_dir, recomp_dir, spu_out_dir, spu_raw_dir, spu_reb_dir):
        if d.exists():
            rmtree_safe(d)
        d.mkdir(parents=True)

    # 1. Inspect ELF & determine --code-end
    elf_rep = analyze_ppu_elf(elf_path)
    ppu_cfg = gprof["ppu"]
    code_end_spec = ppu_cfg.get("code_end")
    code_end: str | None = None
    if code_end_spec and code_end_spec != "auto":
        # Only trust hardcoded code_end if hash matched or no hash specified; else prefer auto-detection
        expected_elf = gprof.get("elf_sha256")
        if not expected_elf or sha256_file(elf_path) == expected_elf:
            code_end = code_end_spec
    if code_end is None and title_id and title_id in ppu_cfg.get("known_code_ends", {}):
        code_end = ppu_cfg["known_code_ends"][title_id]
    if code_end is None and elf_rep.detected_code_end is not None:
        code_end = hex(elf_rep.detected_code_end)
        log(f"[{gkey}] Auto-detected PPU --code-end={code_end} via {elf_rep.code_end_method}")
    else:
        log(f"[{gkey}] Using PPU --code-end={code_end}")

    # 2. PPU loader + lifter + HLE NID table
    run_cmd([py, tools / "ppu_loader.py", elf_path, "-o", analysis_dir])
    stem = elf_path.stem
    funcs_json = analysis_dir / f"{stem}.functions.json"
    imports_json = analysis_dir / f"{stem}.imports.json"

    ppu_cmd: list[Any] = [
        py,
        tools / "ppu_lifter.py",
        elf_path,
        "--functions",
        funcs_json,
        "--hle-stubs",
        imports_json,
        "--jobs",
        str(jobs),
        "-o",
        recomp_dir,
    ]
    if code_end:
        ppu_cmd.extend(["--code-end", code_end])
    run_cmd(ppu_cmd)

    run_cmd([py, tools / "gen_hle_nids.py", "--all", "--out", recomp_dir / "ppu_hle_nids.cpp"])

    # 3. Extract and lift embedded SPU images
    run_cmd([py, tools / "extract_spu_images.py", elf_path, "--output", spu_raw_dir])
    extracted_elfs = sorted(spu_raw_dir.glob("*.elf"))
    profile_images = {img["name"]: img for img in gprof.get("spu_images", [])}

    classified_by_role: dict[str, tuple[int, Path]] = {}
    for idx, spu_elf in enumerate(extracted_elfs, start=1):
        rep = classify_spu_elf(spu_elf)
        log(f"[{gkey}] SPU image #{idx} {spu_elf.stem}: role={rep.role}, entry={hex(rep.entry)}, size={rep.size}")
        if rep.role not in classified_by_role:
            classified_by_role[rep.role] = (idx, spu_elf)

        pimg = profile_images.get(spu_elf.stem)
        spu_code_end: str | None = None
        if pimg:
            if pimg.get("sha256") and rep.sha256 != pimg["sha256"]:
                warn(f"[{gkey}] SPU image {spu_elf.stem} differs from tested hash; using auto code_end.")
                spu_code_end = hex(rep.detected_code_end) if rep.detected_code_end else None
            else:
                spu_code_end = pimg.get("code_end")
        elif rep.detected_code_end is not None:
            spu_code_end = hex(rep.detected_code_end)

        lift_single_spu(py, tools, spu_elf, spu_out_dir / spu_elf.stem, spu_elf.stem + "_", spu_code_end, None)

    # 4. Lift SPU overlays (MultiStream DSP + flashATRAC)
    overlay_regs: list[tuple[int, str]] = []
    for ov in gprof.get("spu_overlays", []):
        kind, ref = ov["source"].split(":", 1)
        src_elf: Path | None = None
        if kind == "spu_image":
            cand = spu_raw_dir / f"{ref}.elf"
            if cand.exists():
                src_elf = cand
        elif kind == "spu_auto":
            match = classified_by_role.get(ref)
            if match:
                src_elf = match[1]
        elif kind == "dev_flash":
            if dev_flash is not None:
                cand = dev_flash / ref
                if cand.exists():
                    if ov.get("sha256") and sha256_file(cand) != ov["sha256"]:
                        warn(f"[{gkey}] {cand.name} differs from firmware {ov.get('firmware')}; audio may vary.")
                    src_elf = cand
                else:
                    warn(f"[{gkey}] Firmware overlay {cand} not found; ATRAC SPU audio will be unavailable.")
            else:
                warn(f"[{gkey}] --dev-flash not supplied; skipping {ref} overlay.")

        if src_elf is None:
            continue

        target_id: int | None = ov.get("target_image_id")
        if target_id is None and ov.get("target_image_role"):
            role_match = classified_by_role.get(ov["target_image_role"])
            if role_match:
                target_id = role_match[0]
        if target_id is None:
            warn(f"[{gkey}] Could not resolve target SPU image id for overlay {ov['dir']}; skipping.")
            continue

        rebased = spu_reb_dir / f"{ov['dir']}.elf"
        run_cmd([py, tools / "rebase_spu_elf.py", src_elf, rebased, ov["rebase"]])
        lift_single_spu(
            py,
            tools,
            rebased,
            spu_out_dir / ov["dir"],
            ov["prefix"],
            ov.get("code_end"),
            ov.get("extra_funcs"),
        )
        overlay_regs.append((target_id, f"{ov['prefix']}spu_recomp_register"))

    generate_overlay_glue(spu_out_dir, overlay_regs, f"{gkey}_register_spu_overlays")

    # 5. Generate SPU workload registration TU
    if extracted_elfs:
        run_cmd(
            [
                py,
                tools / "build_spu_workloads.py",
                "--images",
                spu_raw_dir,
                "--lifted",
                spu_out_dir,
                "--skip-lift",
                "--out",
                spu_out_dir / "spu_workloads.c",
                "--register-fn",
                f"{gkey}_spu_register_all",
                "--constructor",
                "--title",
                gprof["title"],
            ]
        )

    return recomp_dir, spu_out_dir


# ---------------------------------------------------------------------------
# INI writer (preserves user edits on re-install)
# ---------------------------------------------------------------------------

def merge_and_write_ini(
    ini_path: Path,
    meta_path: Path,
    meta_key: str,
    defaults: dict[str, str],
    managed_keys: set[str],
    header_comment: str,
) -> None:
    meta: dict[str, Any] = {}
    if meta_path.exists():
        try:
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            meta = {}
    old_defaults: dict[str, str] = meta.get("ini_defaults", {}).get(meta_key, {})

    values = dict(defaults)
    if ini_path.exists():
        for line in ini_path.read_text(encoding="utf-8").splitlines():
            stripped = line.strip()
            if not stripped or stripped.startswith(";") or stripped.startswith("#"):
                continue
            k, sep, v = line.partition("=")
            if not sep:
                continue
            k, v = k.strip(), v.strip()
            if k in managed_keys:
                continue
            if k in old_defaults and v == old_defaults[k] and k in defaults:
                continue
            values[k] = v

    ini_path.parent.mkdir(parents=True, exist_ok=True)
    body = header_comment.rstrip() + "\n" + "".join(f"{k}={v}\n" for k, v in values.items())
    ini_path.write_text(body, encoding="utf-8", newline="\n")

    meta.setdefault("ini_defaults", {})[meta_key] = {
        k: v for k, v in defaults.items() if k not in managed_keys
    }
    meta["updated"] = time.strftime("%Y-%m-%d %H:%M:%S")
    meta_path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")


# ---------------------------------------------------------------------------
# CMake configure, build, and install
# ---------------------------------------------------------------------------

def configure_and_build(
    build_dir: Path,
    ps3recomp_dir: Path,
    py: Path,
    env: dict[str, str],
    recomp_dirs: dict[str, Path],
    spu_dirs: dict[str, Path],
    simd: str,
    jobs: int,
    sdl2_cmake: Path | None,
    enable_vulkan: bool,
) -> None:
    cmake_args: list[Any] = [
        "cmake",
        "-S",
        REPO_ROOT,
        "-B",
        build_dir,
        "-G",
        "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DPS3RECOMP_DIR={ps3recomp_dir}",
        f"-DPython3_EXECUTABLE={py}",
    ]

    if IS_WINDOWS:
        flags = "/O2 /Ob2 /DNDEBUG /clang:-msse4.1"
        if simd == "avx2":
            flags += " /clang:-mfma /clang:-mavx2"
        cmake_args += [
            "-DCMAKE_C_COMPILER=clang-cl",
            "-DCMAKE_CXX_COMPILER=clang-cl",
            f"-DCMAKE_C_FLAGS_RELEASE={flags}",
            f"-DCMAKE_CXX_FLAGS_RELEASE={flags}",
            f"-DPS3RECOMP_RSX_VULKAN={'ON' if enable_vulkan else 'OFF'}",
        ]
        if sdl2_cmake is not None:
            cmake_args += ["-DPS3RECOMP_PAD_SDL2=ON", f"-DSDL2_DIR={sdl2_cmake}"]
        else:
            cmake_args += ["-DPS3RECOMP_PAD_SDL2=OFF"]
    else:
        flags = "-O2 -DNDEBUG -msse4.1"
        if simd == "avx2":
            flags += " -mfma -mavx2"
        cmake_args += [
            "-DCMAKE_C_COMPILER=clang",
            "-DCMAKE_CXX_COMPILER=clang++",
            f"-DCMAKE_C_FLAGS_RELEASE={flags}",
            f"-DCMAKE_CXX_FLAGS_RELEASE={flags}",
            f"-DPS3RECOMP_RSX_VULKAN={'ON' if enable_vulkan else 'OFF'}",
        ]

    if "ico" in recomp_dirs:
        cmake_args += [
            "-DBUILD_ICO_PORT=ON",
            f"-DICO_RECOMP_DIR={recomp_dirs['ico']}",
            f"-DICO_SPU_DIR={spu_dirs['ico']}",
        ]
    if "sotc" in recomp_dirs:
        cmake_args += [
            "-DBUILD_SOTC_PORT=ON",
            f"-DSOTC_RECOMP_DIR={recomp_dirs['sotc']}",
            f"-DSOTC_SPU_DIR={spu_dirs['sotc']}",
        ]

    run_cmd(cmake_args, env=env)
    run_cmd(["cmake", "--build", build_dir, "--parallel", str(jobs)], env=env)


def install_artifacts(
    build_dir: Path,
    install_dir: Path,
    dev_flash: Path | None,
    games: list[str],
    elf_paths: dict[str, Path],
    profile: dict[str, Any],
) -> None:
    install_dir.mkdir(parents=True, exist_ok=True)
    (install_dir / "data").mkdir(exist_ok=True)
    (install_dir / "logs").mkdir(exist_ok=True)
    ext = ".exe" if IS_WINDOWS else ""

    # Copy launcher
    launcher_bin = build_dir / "launcher" / f"ico_sotc_launcher{ext}"
    if launcher_bin.exists():
        shutil.copyfile(launcher_bin, install_dir / launcher_bin.name)
        if not IS_WINDOWS:
            os.chmod(install_dir / launcher_bin.name, 0o755)

    if IS_WINDOWS:
        for dll in build_dir.rglob("SDL2.dll"):
            shutil.copyfile(dll, install_dir / "SDL2.dll")
            break

    meta_path = install_dir / "install.json"
    for gkey in games:
        gprof = profile["games"][gkey]
        bin_name = gprof["binary_name"] + ext
        built_bin = build_dir / "ports" / gkey / bin_name
        if not built_bin.exists():
            raise PipelineError(f"Expected built executable missing: {built_bin}")
        dst_bin = install_dir / bin_name
        shutil.copyfile(built_bin, dst_bin)
        if not IS_WINDOWS:
            os.chmod(dst_bin, 0o755)

        shutil.copyfile(elf_paths[gkey], install_dir / "data" / gprof["elf_name"])

        defaults = {
            "PS3_VFS_ROOT": (install_dir / "vfs").as_posix(),
            f"{gkey.upper()}_LOG_FILE": f"logs/{gkey}.log",
            **gprof["runtime_env"],
        }
        if dev_flash is not None:
            defaults["PS3_DEV_FLASH"] = dev_flash.as_posix()

        merge_and_write_ini(
            install_dir / gprof["ini_name"],
            meta_path,
            gkey,
            defaults,
            {"PS3_VFS_ROOT", "PS3_DEV_FLASH"},
            f"; {gprof['title']} PC port settings (KEY=VALUE -> environment variable).",
        )

    log(f"Installation complete in {install_dir}")


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def cmd_inspect(args: argparse.Namespace) -> int:
    profile = json.loads(args.profile.read_text(encoding="utf-8"))
    rep = inspect_disc_dump(args.game_dir, profile, compute_hashes=not args.no_hash)
    print(json.dumps(rep, indent=2))
    return 0 if rep["exists"] else 1


def cmd_build(args: argparse.Namespace) -> int:
    profile = json.loads(args.profile.read_text(encoding="utf-8"))
    ps3recomp_dir = args.ps3recomp.resolve()
    if not (ps3recomp_dir / "tools" / "ppu_lifter.py").exists():
        raise PipelineError(
            f"ps3recomp not found at {ps3recomp_dir}. Run: git submodule update --init --recursive"
        )

    game_dir = resolve_ps3_game_dir(args.game_dir.resolve())
    if not game_dir.is_dir():
        raise PipelineError(f"PS3_GAME directory not found: {game_dir}")

    dev_flash: Path | None = None
    if args.dev_flash is not None:
        df = args.dev_flash.resolve()
        if (df / "dev_flash").is_dir():
            df = df / "dev_flash"
        dev_flash = df

    games = ["ico", "sotc"] if args.game == "all" else [args.game]
    install_dir = args.install.resolve()
    work_dir = (args.work or (install_dir / "work")).resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    py = args.python.resolve()

    total_steps = 5 + len(games) * 2
    s = 1

    step(s, total_steps, "Checking host toolchain and disc dump")
    s += 1
    env = build_env_for_host(args.vs)
    disc_rep = inspect_disc_dump(game_dir, profile, compute_hashes=False)
    title_id = disc_rep.get("title_id")
    log(f"Detected PARAM.SFO TITLE_ID: {title_id or '(missing)'}")
    for gkey in games:
        missing = disc_rep["games"][gkey]["missing_required"]
        if missing:
            raise PipelineError(f"{gkey}: required disc file(s) missing in {game_dir}: {', '.join(missing)}")

    step(s, total_steps, "Staging PS3_GAME VFS")
    s += 1
    stage_vfs(game_dir, install_dir, games, profile, args.link_mode)

    elf_paths: dict[str, Path] = {}
    recomp_dirs: dict[str, Path] = {}
    spu_dirs: dict[str, Path] = {}

    for gkey in games:
        gprof = profile["games"][gkey]
        explicit_elf = args.ico_elf if gkey == "ico" else args.sotc_elf
        step(s, total_steps, f"Obtaining decrypted ELF for {gprof['title']}")
        s += 1
        elf_paths[gkey] = obtain_elf(
            gkey, gprof, game_dir, work_dir, explicit_elf, args.rpcs3, args.allow_unknown
        )

        step(s, total_steps, f"Lifting PPU + SPU binaries for {gprof['title']}")
        s += 1
        rdir, sdir = lift_game(
            gkey, gprof, elf_paths[gkey], dev_flash, ps3recomp_dir, py, work_dir, title_id, args.jobs
        )
        recomp_dirs[gkey] = rdir
        spu_dirs[gkey] = sdir

    step(s, total_steps, "Preparing platform dependencies")
    s += 1
    sdl2_cmake = fetch_sdl2_windows(profile, work_dir, args.sdl2_zip)

    step(s, total_steps, "Configuring and compiling native executables")
    s += 1
    build_dir = work_dir / "cmake-build"
    enable_vulkan = args.vulkan or (not IS_WINDOWS)
    configure_and_build(
        build_dir,
        ps3recomp_dir,
        py,
        env,
        recomp_dirs,
        spu_dirs,
        args.simd,
        args.jobs,
        sdl2_cmake,
        enable_vulkan,
    )

    step(s, total_steps, "Installing binaries, data, and INI configuration")
    install_artifacts(build_dir, install_dir, dev_flash, games, elf_paths, profile)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Unified PS3 static recompilation pipeline for The ICO & Shadow of the Colossus Collection (BCUS98259)."
    )
    sub = ap.add_subparsers(dest="command", required=True)

    p_ins = sub.add_parser("inspect", help="Inspect a PS3_GAME disc dump")
    p_ins.add_argument("--game-dir", type=Path, required=True)
    p_ins.add_argument("--profile", type=Path, default=DEFAULT_PROFILE)
    p_ins.add_argument("--no-hash", action="store_true")

    p_bld = sub.add_parser("build", help="Decrypt, lift, compile, and install native PC port(s)")
    p_bld.add_argument("--game", choices=["ico", "sotc", "all"], default="all")
    p_bld.add_argument("--game-dir", type=Path, required=True, help="Path to PS3_GAME or disc dump root")
    p_bld.add_argument("--rpcs3", type=Path, help="Path to rpcs3 binary (used with --no-gui --decrypt)")
    p_bld.add_argument("--ico-elf", type=Path, help="Pre-decrypted ICO.elf")
    p_bld.add_argument("--sotc-elf", type=Path, help="Pre-decrypted SHADOW.elf / EBOOT.elf")
    p_bld.add_argument("--dev-flash", type=Path, help="Path to RPCS3 dev_flash (for flashATRAC.pic audio)")
    p_bld.add_argument("--install", type=Path, required=True, help="Target installation directory")
    p_bld.add_argument("--work", type=Path, help="Working build directory (default: <install>/work)")
    p_bld.add_argument("--ps3recomp", type=Path, default=REPO_ROOT / "external" / "ps3recomp")
    p_bld.add_argument("--profile", type=Path, default=DEFAULT_PROFILE)
    p_bld.add_argument("--python", type=Path, default=Path(sys.executable))
    p_bld.add_argument("--vs", help="Explicit Visual Studio installation path (Windows only)")
    p_bld.add_argument("--sdl2-zip", type=Path, help="Local SDL2-devel-*-VC.zip (Windows only)")
    p_bld.add_argument("--link-mode", choices=["copy", "link"], default="link")
    p_bld.add_argument("--simd", choices=["avx2", "sse41"], default="avx2")
    p_bld.add_argument("--vulkan", action="store_true", help="Enable Vulkan RSX backend (always on for Linux)")
    p_bld.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 1))
    p_bld.add_argument("--allow-unknown", action="store_true", help="Proceed when binary SHA-256 differs")

    args = ap.parse_args()
    try:
        if args.command == "inspect":
            return cmd_inspect(args)
        if args.command == "build":
            return cmd_build(args)
    except PipelineError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    return 1


if __name__ == "__main__":
    sys.exit(main())
