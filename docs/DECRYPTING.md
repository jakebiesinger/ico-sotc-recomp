# Dumping & Decrypting *The ICO & Shadow of the Colossus Collection* (BCUS98259)

This repository contains **no copyrighted game binaries, assets, PS3 firmware, or decryption keys**. You must supply files from your own legally owned PS3 disc and PS3 firmware.

## 1. Dump Your PS3 Disc (`BCUS98259`)

Dump your disc using either:
- A PS3 running Custom Firmware / HEN (e.g., via multiMAN or FTP from `/dev_bdvd/`), or
- A PC Blu-ray drive compatible with PS3 disc reading (`ps3-disc-dumper`).

Verify that your `PS3_GAME/` folder contains:

```text
PS3_GAME/
├── PARAM.SFO                      # TITLE_ID = BCUS98259
├── ICON0.PNG
├── USRDIR/
│   ├── EBOOT.BIN                  # Disc launcher (replaced by ico_sotc_launcher)
│   ├── ICO.self                   # ICO native PS3 executable
│   ├── SHADOW.self                # Shadow of the Colossus native PS3 executable
│   ├── ICO/
│   │   └── ico.psarc              # ICO game data archive
│   └── SHADOW/
│       └── nico.psarc             # Shadow of the Colossus game data archive
```

You can verify your dump before building:

```bash
python3 pipeline/recomp_pipeline.py inspect --game-dir /path/to/BCUS98259
```

## 2. Install PS3 Firmware in RPCS3

Install official PS3 firmware (4.91 or compatible) inside RPCS3 (`File -> Install Firmware`). RPCS3 provides:
1. Decryption of your disc's `ICO.self` and `SHADOW.self` (`rpcs3 --no-gui --decrypt`).
2. `dev_flash/sys/external/flashATRAC.pic`, which Bluepoint's MultiStream audio SPU mixer loads at local-store address `0x33100` for ATRAC audio decoding.

## 3. Automatic vs. Manual Decryption

### Automatic (recommended)

Pass `--rpcs3` to `pipeline/recomp_pipeline.py build`. The pipeline copies `ICO.self` and `SHADOW.self` into its private `work/input/` directory (never modifying your original disc dump) and runs:

```bash
rpcs3 --no-gui --decrypt work/input/ICO.self
rpcs3 --no-gui --decrypt work/input/SHADOW.self
```

### Manual

If you prefer to decrypt beforehand:
1. Open RPCS3 -> `Utilities -> Decrypt PS3 Binaries`.
2. Select `PS3_GAME/USRDIR/ICO.self` -> produces `ICO.elf`.
3. Select `PS3_GAME/USRDIR/SHADOW.self` -> produces `SHADOW.elf`.
4. Pass `--ico-elf /path/to/ICO.elf --sotc-elf /path/to/SHADOW.elf` to `pipeline/recomp_pipeline.py build`.

## Tested Reference Hashes (USA `BCUS98259`)

| File | SHA-256 |
| --- | --- |
| `USRDIR/ICO.self` | `bef83af9cea5c98ab09f272f47c5af7da9784e771866559f53a7f83ab9971334` |
| Decrypted `ICO.elf` | `ac96e07650b3e3b631c1df2995c904af8a15e6cac09f428c851c99873d9709c8` |
| `dev_flash/sys/external/flashATRAC.pic` (FW 4.91) | `1edf54e1323dd736b71958ca56307d536dedc7c05ccb0dd3b2a3be1af5b50e30` |

For `SHADOW.elf` (or other disc revisions such as PAL `BCES01097`), `pipeline/elf_inspect.py` automatically detects `--code-end` from the ELF's `.lib.stub` trampoline table and classifies the embedded SPU programs. Pass `--allow-unknown` if testing a non-USA revision.
