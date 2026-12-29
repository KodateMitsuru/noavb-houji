# noavb-houji14

Xiaomi 14 (`houji` / SM8650) two-stage NO_AVB boot chain and kernel-level OTA
protection, tested on **OS4.0.2.0.XNCCNXM** (GKI
`6.1.157-android14-11-g14047afecd8b-ab16012876`).

## Overview

- **Stage 1**: Signed `OS3.0.7.0.WNCCNXM` ABL (`abl_307.img`, ARB=1, SHA-256
  `43a24508...`) with LUN4 GPT `vbmeta_a` renamed to `xbmeta_a`. Missing
  `vbmeta_a` puts Stage 1 into its `NO_AVB` branch, skipping signature
  verification on the `boot` partition front.
- **Stage 2**: Source-built EDK2 UEFI payload (`BootShim` + upstream
  `ArmPlatformPkg/PeilessSec` + `HoujiPkg`, Android boot image v4, ~252 KB in
  `RELEASE`) stored in the front of `boot_a`/`boot_b` (`0x000000..0x5FFFFF`),
  with `HBL1` baseline `abl` at `0x600000`, `PABT` metadata at `0x7FF000`, and
  the stock kernel image at `0x800000`.
  - `GblBootApp` consumes standard EDK2 `GblEfi*.h`, `EFI_DT_FIXUP_PROTOCOL`,
    `EFI_RNG_PROTOCOL`, and `BaseFdtLib` without board-specific dependencies.
  - `GblPlatformDxe` handles SM8650/houji services: `PartitionDxe` GPT
    (LUN0/LUN4), `PABT` trailing `boot_<slot>`, StockABL RAM `initrd`
    passthrough + `noavb_partition_redirect.ko` CPIO overlay, recursive AVB2
    chain-partition VBH tree (`13504B`) + KeyMint `GREEN` provisioning, RPMH
    DRV2 + GICD SPI 5 handoff restore, SPMI `0x8252` (`batt_capa_pro`), QSPA
    bootconfig merge, A/B slot fallback, and appending Stage 2 `ConOut` logs to
    `/dev/logfs/UefiLog0.txt`.
  - Platform DXE drivers (`UfsDxe`, `SpmiDxe`, `SmciDxe`, `RngDxe`) are built
    from source in-tree; `RngDxe` uses `BaseRngLib` with SM8650 `qrng@10c3000`
    fallback.
- **Kernel module (`noavb_partition_redirect.ko`)**: Intercepts block I/O
  in-kernel for LUN4 GPT virtualization (`xbmeta_a -> vbmeta_a`), trailing
  96 MiB `boot` reconstruction, `HBL1` stock `abl` view, and fail-closed OTA
  finalization.

## Observed status on OS4.0.2.0.XNCCNXM

- Boots with unmodified `super` and `vbmeta` (`ro.boot.veritymode=enforcing`,
  `ro.boot.verifiedbootstate=green`, `ro.boot.vbmeta.device_state=locked`,
  `ro.boot.vbmeta.size=13504`, `ro.boot.batt_capa_pro=1`).
- Stage 2 `RELEASE` takes ~130 ms from `GblBootApp` entry to kernel jump; logs
  append into `/dev/logfs/UefiLog0.txt` (`=== Stage2 (GBL) ===`).
- `RngDxe` refreshes `/chosen/kaslr-seed` and `/chosen/rng-seed` via
  `qrng@10c3000`.
- StrongBox RKP (`NXP SN220`) and Widevine L1 work; virtualized `abl_a` reads
  back as OS4.0.2 SHA-256 (`24ed4595...`).

## Repository layout

| Path | Purpose |
| --- | --- |
| `BootShim/` | ARM64 Linux-header shim: saves StockABL FDT (`x0`) at `UEFI RESV + 0x10080`, relocates FV to `0xA2D00000`, jumps to `PeilessSec` |
| `Platforms/HoujiPkg/Application/GblBootApp/` | Board-agnostic C GBL (`GblBootApp.c`, `GblBootImg.c`, `GblAvb.c`, `GblDisk.c`) |
| `Platforms/HoujiPkg/Driver/GblPlatformDxe/` | Houji/SM8650 GBL EFI protocol HAL (`GptStorage.c`, `BootMemory.c`, `BootControl.c`, `OsConfigDt.c`, `AvbKeyMint.c`, `FastbootDebugAvf.c`, `LkmOverlay.c`, `LogPersist.c`) |
| `Platforms/HoujiPkg/Driver/{UfsDxe,SpmiDxe,SmciDxe,RngDxe}/` | Source-built SM8650 DXE drivers (UFS PRDT DMA, EE0-safe SPMI, QTEE SMCInvoke/SHMBridge, QRNG) |
| `Platforms/HoujiPkg/` | DSC/FDF (`HoujiNoSb.dsc`, `Houji.fdf`, `HoujiPkg.dec`, `HoujiPlatform.dsc.inc`), memory map, `PlatformBootManagerLib`, `QcomGeniSerialPortLib`, `ArmPlatformLib`, `MemoryInitPei`, `PlatformPeiLib` |
| `edk2/` | Vendored Tianocore `edk2-stable202611` core packages (`ArmPkg`, `ArmPlatformPkg`, `BaseTools`, `EmbeddedPkg`, `FatPkg`, `MdeModulePkg`, `MdePkg`, `UefiCpuPkg`) |
| `kernel/` | Standalone LKM (`noavb_partition_redirect.ko`) |
| `scripts/build_houji.sh` | Builds LKM, `BootShim`, and `output/uefi_houji_nosb_v4.img` (`BUILD_TARGET=RELEASE\|DEBUG`, default `RELEASE`) |
| `scripts/pack_release.sh` | Builds Stage 2, runs `pack_noavb_boot.py --stock-abl`, updates `SHA256SUMS` |
| `scripts/build_kernel_module.sh` | Builds `noavb_partition_redirect.ko` against `/opt/ddk` `android14-6.1` |
| `tools/` | `pack_noavb_boot.py`, `gpt_patch.py`, `houji_abl.py`, `avb_rot.py`, `extract_uefi.py`, `mkbootimg.py`, `patch_module_vermagic.py` |
| `docs/` | Architecture, firmware analysis, kernel module, OTA flow, and build notes |

## Common commands

```bash
# Default RELEASE build + pack boot_noavb.img + update SHA256SUMS
bash scripts/pack_release.sh

# DEBUG build (adds framebuffer scrolling log in QcomGeniSerialPortLib)
BUILD_TARGET=DEBUG bash scripts/pack_release.sh

# Stage 2 UEFI image only
CLANG_BIN=/usr/bin/ CLEAN_BUILD=1 BUILD_TARGET=RELEASE bash scripts/build_houji.sh

# Temporary boot test without flashing
fastboot boot output/uefi_houji_nosb_v4.img
```

## Safety

- Do not lock the bootloader (`fastboot oem lock`) with modified `boot` or GPT.
- Do not run `fastboot flash partition-erase:4`.
- Always pass `--stock-abl` when packing `boot_noavb.img` so the `HBL1` baseline
  archive is seeded for `abl` virtualization.
- Keep Stage 2 KeyMint provisioning at `Color=GREEN` to avoid `SetFuse`.

## Licensing and credits

- Project-owned code: **GPL-3.0-or-later** (see [LICENSE](LICENSE)).
- Vendored `edk2/` and `tools/mkbootimg.py` retain their original
  BSD/Apache-2.0 licenses.
- **[pabl-fb (post-abl-fastboot)](https://github.com/WASDDestroy/post-abl-fastboot)**
  for early Qualcomm Stage 2 UEFI bring-up reference.
- Tianocore EDK2 and AOSP GBL EFI protocol definitions.
