# Architecture

*The ICO & Shadow of the Colossus Collection* (PS3, `BCUS98259`) is a native PlayStation 3 HD remaster built by Bluepoint Games on PS3 SDK 3.5.0—not a PS2 emulator wrapper. Both games share the same core Bluepoint Cell architecture:

- **PPU:** Native PPC64 big-endian executables (`USRDIR/ICO.self` and `USRDIR/SHADOW.self`) with merged `.text` + `.lib.stub` + `.rodata` in `PT_LOAD[0]`.
- **SPU:** Embedded SPU ELF programs for `Renderer_SPU`, Edge Geometry, Edge Zlib decompression (`ico.psarc` / `nico.psarc`), and Sony MultiStream audio (plus dynamic local-store overlays for `mstream_dsp_reverb.pic` at `+0x30000` and PS3 firmware `flashATRAC.pic` at `+0x33100`).
- **Concurrency:** Low-level cooperative PPU fibers (`cellFiberPpuContext*`), SPURS 2.0 tasksets/tasks, atomic PPU->SPU `CellSpursLFQueue` ring buffers, and (in Shadow of the Colossus) `cellSpursJq` Port2 job queues.
- **Graphics:** Native `cellGcmSys` RSX command buffers rendered via `ps3recomp`'s D3D12 (Windows) and Vulkan (Linux / optional Windows) backends.

## Layer Overview

```text
                    +-------------------------------------+
                    |  ico_sotc_launcher (SDL2 GUI / CLI) |
                    +------------------+------------------+
                                       |
                      +----------------+----------------+
                      v                                 v
         +------------------------+        +-------------------------+
         |   ports/ico (ico)      |        |   ports/sotc (sotc)     |
         |  - 60 FPS gameplay     |        |  - SotC hooks/watchdog  |
         |  - MLAA skip           |        |  - Auto SPU overlays    |
         |  - BCUS98259 overlays  |        |  - nico.psarc VFS       |
         +-----------+------------+        +------------+------------+
                     |                                  |
                     +----------------+-----------------+
                                      v
                 +----------------------------------------+
                 |      runtime/bluepoint_hle (shared)    |
                 |  - Cross-platform cellFiberPpuContext* |
                 |    (Win32 Fibers / Linux ucontext_t)   |
                 |  - _cellSpursLFQueuePushBody (atomic)  |
                 |  - SPURS JobQueue 2.0 / Port2 NIDs     |
                 |  - cellSysutilAvconfExt stub           |
                 |  - 60 Hz monotonic frame clock runner  |
                 +--------------------+-------------------+
                                      v
                 +----------------------------------------+
                 |     external/ps3recomp (v0.20.0)       |
                 |  - PPU/SPU lifters & workload registry |
                 |  - SPURS 2.0, cellGcmSys, cellFs, lv2  |
                 |  - D3D12 / Vulkan RSX + SDL2 pad/audio |
                 +----------------------------------------+
```

## Key Technical Choices

1. **Cross-Platform PPU Fiber Contexts (`runtime/bluepoint_hle/bluepoint_fiber.cpp`)**
   Upstream `ps3recomp` implements only the scheduler-level `cellFiberPpuRunFibers` API, whereas Bluepoint's engine drives its own fiber scheduler using `cellFiberPpuContextInitialize` / `Run` / `Switch` / `Finalize`. Our implementation backs each guest fiber with a Win32 Fiber on Windows and a `ucontext_t` + 8 MB `mmap` stack with a `PROT_NONE` guard page on Linux, saving and restoring `g_active_ctx`, `g_trampoline_fn`, indirect-call depth, and vcall stack pointer across every switch.

2. **Atomic SPURS LFQueue Push (`runtime/bluepoint_hle/bluepoint_spurs.cpp`)**
   Coordinates directly with `ps3recomp`'s `spu_lockline_lock()` and `spu_coh_notify_write()` so PPU pushes are atomic against SPU `GETLLAR`/`PUTLLC` consumers (Edge Zlib and `Renderer_SPU`), and binds `SPURS | 1` queues to their owning taskset so wakeups never spuriously trigger the MultiStream audio mixer.

3. **Unblocking Shadow of the Colossus's SPURS 2.0 + JobQueue Port2 Surface**
   Combining `ps3recomp` v0.20.0's native `cellSpursInitializeWithAttribute2` / `cellSpursCreateTaskset2` / `cellSpursCreateTask2` with `bluepoint_spurs.cpp`'s `_cellSpursCreateJobQueue`, `_cellSpursJobQueuePort2PushJobBody`, `_cellSpursJobQueuePort2Sync`, the six `cellSpursJobQueueAttributeSet*` NIDs, and `cellSysutilAvconfExt` (`0xFAA275A4`) resolves the SPURS 2.0 NID wall documented in `sp00nznet/shadowofthecolossus`.

4. **Automatic `--code-end` and SPU Classification (`pipeline/elf_inspect.py`)**
   Because Bluepoint merges `.text`, `.lib.stub`, and `.rodata` into one `PT_LOAD` segment, lifting past `.lib.stub` turns Shift-JIS dialogue and asset paths into thousands of bogus functions. `elf_inspect.py` locates the exact end of executable code via ELF section headers, `PT_PROC_PRX_PARAM` (`0x60000002`) `.lib.stub` trampoline tables, or Sony SDK stub epilogue scanning, and classifies embedded SPU ELFs to automatically wire MultiStream DSP + `flashATRAC.pic` overlays for both ICO and SotC.
