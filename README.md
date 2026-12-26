# The ICO & Shadow of the Colossus Collection — PS3 Static Recompilation

A unified, cross-platform (**Windows x64** and **Linux x64**) static recompilation project for **The ICO & Shadow of the Colossus Collection** (PS3 USA disc, **`BCUS98259`**), built on **[ps3recomp](https://github.com/sp00nznet/ps3recomp)** v0.20.0.

It compiles both **ICO** (`USRDIR/ICO.self`) and **Shadow of the Colossus** (`USRDIR/SHADOW.self`, or standalone PSN `NPUA80677`) ahead of time from PowerPC (PPU) + SPU machine code into native C/C++ executables—paired with a native SDL2/CLI Collection launcher—with no emulator at runtime.

> **Legal Notice:** This repository contains **zero** copyrighted game code, executables, assets, PS3 firmware, or decryption keys. You must provide your own legally dumped `BCUS98259` `PS3_GAME` folder and RPCS3 `dev_flash` firmware.

---

## What Is Included

| Component | Description |
| --- | --- |
| `external/ps3recomp` | `sp00nznet/ps3recomp` v0.20.0 submodule (PPU/SPU lifters, SPURS 2.0, `cellGcmSys`, D3D12 + Vulkan RSX backends, SDL2 audio/input). |
| `runtime/bluepoint_hle/` | Shared cross-platform HLE layer for Bluepoint's PS3 SDK 3.5.0 engine: Win32 Fibers + Linux `ucontext_t` `cellFiberPpuContext*`, atomic `_cellSpursLFQueuePushBody` synced with SPU lock-line coherence, Shadow of the Colossus's SPURS JobQueue 2.0 / Port2 extended NIDs, `cellSysutilAvconfExt`, INI config loader, and a 60 Hz monotonic frame clock runner. |
| `ports/ico/` | ICO port harness with verified `BCUS98259` hashes/cutpoints (`0x3BC7B4`), 60 FPS gameplay (`ICO_60FPS=1`, 30 FPS cinematics), SPU Edge MLAA skip (`ICO_SKIP_MLAA=1`), and MultiStream DSP + `flashATRAC.pic` overlays. |
| `ports/sotc/` | Shadow of the Colossus port harness wired to the shared SPURS 2.0 + Fiber + LFQueue + JobQueue Port2 HLE layer, with automatic `.lib.stub` `--code-end` detection and SPU role classification for `SHADOW.elf`. |
| `launcher/` | Unified native Collection launcher (`ico_sotc_launcher`) with a self-contained SDL2 graphical UI (keyboard, mouse, DualSense/DualShock/XInput controller) and headless CLI (`--status`, `--ico`, `--sotc`, `--dry-run`). |
| `pipeline/` | Cross-platform Python tooling (`elf_inspect.py` + `recomp_pipeline.py`) that validates `PARAM.SFO`, decrypts `ICO.self` / `SHADOW.self` via your RPCS3, stages VFS, lifts PPU + SPU + overlays, builds, and installs. |
| `profiles/collection_bcus98259.json` | Unified `BCUS98259` release profile with verified ICO hashes/SPU cutpoints and SotC auto-detection rules. |
| `tests/` | Native C++ unit tests (`test_bluepoint_hle`), synthetic PPU smoke-link targets (`ico_smoke_link` + `sotc_smoke_link`), and Python pipeline tests (`test_pipeline.py`). |

---

## Quick Start

1. **Install prerequisites & Python deps** — see [docs/BUILDING.md](docs/BUILDING.md).
2. **Dump your `BCUS98259` disc & install firmware in RPCS3** — see [docs/DECRYPTING.md](docs/DECRYPTING.md).
3. **Inspect your dump:**
   ```bash
   python3 pipeline/recomp_pipeline.py inspect --game-dir /path/to/BCUS98259
   ```
4. **Recompile both titles and install:**
   ```bash
   .venv/bin/python pipeline/recomp_pipeline.py build \
       --game all \
       --game-dir /path/to/BCUS98259/PS3_GAME \
       --rpcs3 /path/to/rpcs3 \
       --dev-flash /path/to/rpcs3/dev_flash \
       --install ./install \
       --python .venv/bin/python
   ```
5. **Play:**
   ```bash
   ./install/ico_sotc_launcher
   ```

---

## Documentation & Attribution

- [docs/BUILDING.md](docs/BUILDING.md) — Windows (`clang-cl` + Ninja) and Linux (`clang` + Ninja + Vulkan/SDL2) build instructions
- [docs/DECRYPTING.md](docs/DECRYPTING.md) — Disc dumping and RPCS3 decryption guide
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Technical notes on Bluepoint's engine, SPURS 2.0, Fibers, and MultiStream overlays

Built on the MIT-licensed [sp00nznet/ps3recomp](https://github.com/sp00nznet/ps3recomp) toolkit and informed by the MIT-licensed [feanor-noldorin/ico-recomp](https://github.com/feanor-noldorin/ico-recomp) and [sp00nznet/shadowofthecolossus](https://github.com/sp00nznet/shadowofthecolossus) ports. Licensed under MIT (see [LICENSE](LICENSE)).
