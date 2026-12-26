# Building *The ICO & Shadow of the Colossus Collection* Recomp

## Prerequisites

### Linux (Ubuntu 24.04 / Debian)

```bash
sudo apt-get update
sudo apt-get install -y \
    clang cmake ninja-build python3 python3-venv \
    libsdl2-dev libvulkan-dev glslang-dev glslang-tools spirv-tools
```

> **Note:** On Ubuntu 24.04, `glslang-tools` is required alongside `glslang-dev` so CMake's `glslang::glslang-standalone` target resolves `/usr/bin/glslang`.

### Windows 10 / 11 (x64)

- **Visual Studio 2022 Build Tools** with:
  - Desktop development with C++ (`Microsoft.VisualStudio.Component.VC.Tools.x86.x64`)
  - C++ Clang Compiler for Windows (`Microsoft.VisualStudio.Component.VC.Llvm.Clang`)
  - C++ CMake tools for Windows (`Microsoft.VisualStudio.Component.VC.CMake.Project`)
- **Ninja** (bundled with Visual Studio CMake tools or via `winget install Ninja-build.Ninja`)
- **Python 3.10+**
- **Optional:** LunarG Vulkan SDK if you also want `-DPS3RECOMP_RSX_VULKAN=ON` alongside the default D3D12 backend.

---

## 1. Clone & Install Python Dependencies

```bash
git clone --recursive https://github.com/jakebiesinger/ico-sotc-recomp.git
cd ico-sotc-recomp

python3 -m venv .venv
# Linux:
.venv/bin/pip install -r external/ps3recomp/requirements.txt -c profiles/constraints.txt
# Windows PowerShell:
# .venv\Scripts\pip install -r external\ps3recomp\requirements.txt -c profiles\constraints.txt
```

## 2. Inspect Your Disc Dump

```bash
.venv/bin/python pipeline/recomp_pipeline.py inspect --game-dir /path/to/BCUS98259
```

## 3. Recompile Both Games + Unified Launcher

### Linux

```bash
.venv/bin/python pipeline/recomp_pipeline.py build \
    --game all \
    --game-dir /path/to/BCUS98259/PS3_GAME \
    --rpcs3 /path/to/rpcs3 \
    --dev-flash /path/to/rpcs3/dev_flash \
    --install ./install \
    --python .venv/bin/python
```

### Windows (PowerShell)

```powershell
.venv\Scripts\python pipeline\recomp_pipeline.py build `
    --game all `
    --game-dir D:\dumps\BCUS98259\PS3_GAME `
    --rpcs3 C:\RPCS3\rpcs3.exe `
    --dev-flash C:\RPCS3\dev_flash `
    --install C:\Games\ICO_SOTC `
    --python .venv\Scripts\python.exe
```

You can also build a single title with `--game ico` or `--game sotc`, or supply pre-decrypted ELFs with `--ico-elf` and `--sotc-elf`.

## 4. Launch

Run the unified native launcher from your install directory:

```bash
./install/ico_sotc_launcher
```

Or launch directly via CLI:

```bash
./install/ico_sotc_launcher --status
./install/ico_sotc_launcher --ico --fps60=1 --renderer=vulkan
./install/ico_sotc_launcher --sotc --renderer=vulkan
```

## 5. Building the Runtime, Launcher, and Tests Without a Disc Dump

Developers can build and verify `ps3recomp_runtime`, `bluepoint_hle`, `ico_sotc_launcher`, the C++ HLE unit tests, and the synthetic PPU smoke-link targets for both `ico` and `sotc` without any game files:

```bash
cmake -S . -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DPS3RECOMP_RSX_VULKAN=ON \
    -DBUILD_LAUNCHER=ON -DBUILD_TESTS=ON
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
python3 -m unittest discover -s tests -v
```
