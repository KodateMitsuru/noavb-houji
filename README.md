# noavb-houji

Xiaomi 14 (`houji` / SM8650) two-stage NO_AVB boot chain and kernel-level OTA
protection, verified on real silicon with **OS4.0.2.0.XNCCNXM** (Android 17,
GKI `6.1.157-android14-11-g14047afecd8b-ab16012876`).

## Overview

- **Stage 1**: Signed official `OS3.0.7.0.WNCCNXM` ABL (`abl_307.img`, ARB=1,
  SHA-256 `43a24508...`) with a single LUN4 GPT rename (`vbmeta_a` -> `xbmeta_a`).
  Missing `vbmeta_a` forces Stage 1's `Is_VERIFIED_BOOT_2()` into its `NO_AVB`
  branch, bypassing signature verification of the `boot` partition front.
- **Stage 2**: Minimal custom UEFI payload (`BootShim` + `HoujiPkg` FV at
  `0xA2D00000`, Android boot image v4, ~1.3 MiB) stored in the front of
  `boot_a`/`boot_b` (`0x000000..0x7FEFFF`), with `PABT` metadata at `0x7FF000`
  and the unmodified stock kernel image at `0x800000`.
  - Reuses Stage 1's FDT, cmdline, bootconfig, and RAM `initrd` on normal boot
    (copies `initrd` down to `0xB50AB000` for headroom), preserving full
    Recovery boot (`vendor_boot` + `init_boot` + `dtbo`).
  - Injects `noavb_partition_redirect.ko` into the RAM `initrd` CPIO overlay and merges
    the 16 `androidboot.vendor.qspa.*` bootconfig entries.
  - Provisions TZ/KeyMint (`KeyMasterSetRotAndBootState` with `Color=GREEN` /
    `IsUnlocked=FALSE`, `SetVerifiedBootHash` + SPU, `KeyMasterSendMilestone`).
    Never passes non-`GREEN` (avoids `SetFuse` tamper fuses) and does not call
    `READ_KM_DEVICE_STATE` / `WRITE_KM_DEVICE_STATE`.
- **Kernel module (`noavb_partition_redirect.ko`)**: Intercepts block I/O in-kernel for
  transparent OTA compatibility and partition virtualization (whole-disk LUN4
  GPT view presenting `vbmeta_a`, trailing `boot` reconstructed to 96 MiB, and
  `HBL1` baseline `abl` image view). No userspace symlink hacks or OTA daemon
  required.

## Verified real-silicon status

- OS4.0.2.0.XNCCNXM boots cleanly with unmodified official `super`/`super_ext`
  and `vbmeta` (`flags=0`, `ro.boot.veritymode=enforcing`).
- StrongBox RKP (`NXP SN220`, `APPROVED` / `locked` / `green` / `20261101`).
- Widevine L1 (`system_id=30923`, `HDCP-2.3`).
- Virtualized `abl_a` reads back as official OS4.0.2 SHA-256 (`24ed4595...`).
- Stage 2 logs to `/dev/logfs/S2.TXT` (`UefiLog0.txt` holds Stage 1 logs).

## Repository layout

| Path | Purpose |
| --- | --- |
| `Platforms/HoujiPkg/` | Device package (`HoujiNoSb.dsc`, `Houji.fdf`), 3 custom DXEs (`NoAvbClockStub`, `NoAvbSpmiLiteDxe`, `NoAvbUfsLiteDxe`), and in-use DXE/RawFiles |
| `edk2/` | Vendored Tianocore `edk2-stable202611` core (`CLANGDWARF`) + CLO `QcomModulePkg` (`KERNEL.PLATFORM.4.0.r1-15000-kernel.0`) with NoAVB / trailing-boot / KeyMint / LKM-handoff changes in-tree |
| `kernel/` | Standalone LKM (`noavb_partition_redirect.ko`) for LUN4/boot/abl virtualization and OTA protection |
| `scripts/build_houji.sh` | Self-contained build (`BUILD_TARGET=DEBUG\|RELEASE`): builds `noavb_partition_redirect.ko`, embeds blob into work tree, builds `uefi_houji_nosb_v4.img` |
| `scripts/pack_release.sh` | One-shot build + `pack_noavb_boot.py --stock-abl` + `SHA256SUMS` update |
| `scripts/build_kernel_module.sh` | Builds LKM against `/opt/ddk` `android14-6.1` |
| `tools/pack_noavb_boot.py` | Packs Stage 2 front + `HBL1` stock ABL baseline + trailing stock `boot.img` + `PABT` metadata |
| `tools/gpt_patch.py` | Parses/patches LUN4 GPT (`vbmeta_a=xbmeta_a`) |
| `tools/avb_rot.py` | Extracts AVB0 OEM public key and generates `HoujiOemRot.h` |
| `tools/houji_abl.py` | Inspects ABL HASH segment, ARB, and UTF-16 `vbmeta_a` lookup |
| `tools/extract_uefi.py` | Extracts DXE drivers/configs from stock `uefi.img` |
| `docs/` | Architecture, firmware analysis, kernel module, OTA flow, and build notes |

## Common commands

```bash
# One-shot clean build + pack boot_noavb.img + update SHA256SUMS
bash scripts/pack_release.sh

# Build Stage 2 UEFI image only (supports BUILD_TARGET=DEBUG or RELEASE)
CLANG_BIN=/usr/bin/ CLEAN_BUILD=1 BUILD_TARGET=DEBUG bash scripts/build_houji.sh

# Pack boot_noavb.img (always pass --stock-abl)
python3 tools/pack_noavb_boot.py \
  --stage2 output/uefi_houji_nosb_v4.img \
  --stock-boot build/ota_4.0.2_raw/boot.img \
  --stock-abl build/ota_4.0.2_raw/abl_stock_402.img \
  --out output/release_4.0.2_noavb/images/boot_noavb.img
```

## Safety

- Never lock the bootloader (`fastboot oem lock`) with modified `boot` or GPT.
- Never run `fastboot flash partition-erase:4`.
- Always pass `--stock-abl` when packing `boot_noavb.img` so the `HBL1` baseline
  archive is seeded for `abl` virtualization.
- Keep Stage 2 KeyMint calls locked to `Color=GREEN` to avoid blowing tamper
  fuses via `SetFuse`.

## Credits and licensing

- Project-owned code is released under **GPL-3.0-or-later** (see `LICENSE`).
- Vendored `edk2/` (CLO/AOSP EDK2 and `QcomModulePkg`) and `tools/mkbootimg.py`
  retain their original BSD/Apache-2.0 licenses.
- **[pabl-fb (post-abl-fastboot)](https://github.com/WASDDestroy/post-abl-fastboot)**
  for early Qualcomm Stage 2 UEFI bring-up inspiration and reference.
- CLO `QcomModulePkg` and Tianocore EDK2 for the UEFI/ABL baseline.
