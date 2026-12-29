# Architecture

## Two-stage boot flow

```text
XBL (verifies abl_a/b signature, ARB=1)
  -> Stage 1: stock OS3.0.7.0.WNCCNXM ABL (abl_307.img, SHA-256 43a24508...)
       - LUN4 GPT has vbmeta_a renamed to xbmeta_a
       - Is_VERIFIED_BOOT_2() enters NO_AVB branch (skips AVB on boot front)
       - Loads boot_<slot> front (Android boot image v4 = BootShim + HoujiPkg FV, ~252 KB)
       - Hands off x0 = StockABL FDT (with cmdline, bootconfig, and RAM initrd)
  -> BootShim (BootShim/BootShim.S)
       - Saves x0 (StockABL FDT) to UEFI RESV + 0x10080 (0xA7EE9080, magic 'HFDT')
       - Relocates FV to 0xA2D00000 (4 MiB), clears x0..x3, jumps to PeilessSec
  -> Stage 2: Upstream EDK2 ArmPlatformPkg/PeilessSec + HoujiPkg (100% source-built)
       - PeilessSec places stack/UEFI region inside DXE Heap (0xC20C0000..0xD4E00000),
         initializes MMU via MemoryInitPeiLib + PlatformMemoryMapLib, decompresses
         FVMAIN_COMPACT, and launches DxeCore.
       - Clean-room platform DXE drivers:
           * UfsDxe  : SM8650 UFS controller wake + 1 MiB PRDT DMA (LUN0/LUN4)
           * SpmiDxe : EE0-safe read/write access to PMIC SDAM (e.g. 0x8252 batt_capa_pro)
           * SmciDxe : ARM64 QTEE SMCInvoke + SHMBridge over MdePkg ArmSmcLib
                       (with NS virtual timer IMASK protection around SMC)
           * RngDxe  : EFI_RNG_PROTOCOL backed by BaseRngLib (FEAT_RNG) + SM8650
                       hardware QRNG (qrng@10c3000)
           * GblPlatformDxe : installs all 8 GBL/DT EFI protocols
       - PlatformBootManagerLib routes non-GOP SimpleTextInOutSerial into ConOut
         and launches GblBootApp.
       - GblBootApp (board-agnostic pure-C GBL):
           * Enumerates A/B slots via GBL_EFI_BOOT_CONTROL_PROTOCOL (with automatic
             fallback to bootable alternate slot on load/AVB failure)
           * Loads boot_<slot> (PABT trailing @ 0x800000) + vendor_boot_<slot>
             (normal boot: zero-UFS-read StockABL RAM initrd passthrough + early-exit
             LZ4 LKM CPIO overlay for noavb_partition_redirect.ko; cross-slot/recovery:
             full UFS vendor_boot + init_boot load)
           * Runs GBL_EFI_AVB_PROTOCOL: walks recursive AVB2 chain-partition VBH tree
             (xbmeta_a -> boot + vbmeta_system + chains = 13504B) and provisions QTEE
             KeyMint GREEN (RoT, BootState, VBH, Milestone; never SetFuse)
           * Applies EFI_DT_FIXUP_PROTOCOL (StockABL FDT), FixupBootConfig (StockABL +
             16 androidboot.vendor.qspa.* + GREEN vbmeta.* + SPMI batt_capa_pro),
             and refreshes /chosen/{kaslr-seed,rng-seed} via EFI_RNG_PROTOCOL
           * HandleLoadedOs appends Stage 2 ConOut ring log into Stage 1's fixed-64KiB
             /dev/logfs/UefiLog0.txt (via FatDxe bound only to logfs)
           * ExitBootServices() triggers GblPlatformExitBootServices to restore SM8650
             RPMH DRV2 AMC IRQ enable & clear stale GICD SPI 5 pending/active state
           * Flushes caches and executes noinline JumpToLinuxArm64 (MMU/cache off, x0=FDT)
  -> Linux kernel (GKI 6.1.157)
       - Loads noavb_partition_redirect.ko early from initrd CPIO
       - Virtualizes LUN4 GPT (xbmeta_a -> vbmeta_a), boot trailing layout, and
         abl baseline view before Android first_stage_init verifies dm-verity
```

## Key design notes

- **Source-built Stage 2**: Stage 2 builds entirely from vendored `edk2-stable202611` and in-tree C sources (`~252 KB` in `RELEASE`, `~130 ms` in `GblBootApp`), without `QcomModulePkg`, `Silicon/`, or binary DXE/RawFiles.
- **GBL / platform separation**: `GblBootApp` depends only on `MdePkg`, `MdeModulePkg`, `ArmPkg`, and `EmbeddedPkg` (`GblEfi*.h`, `EFI_DT_FIXUP_PROTOCOL`, `EFI_RNG_PROTOCOL`, `BaseFdtLib`); houji/SM8650/NoAVB logic lives in `GblPlatformDxe`.
- **Logging**: `GblBootApp` writes to `EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL` (`ConOut`). `GblPlatformDxe` appends the Stage 2 ring log into the trailing unused bytes of Stage 1's 64 KiB `UefiLog0.txt` in `logfs`, preserving `UefiLog0..4` rotation. `DEBUG` builds also mirror output to `Display Reserved` (`QcomGeniSerialPortLib.c`, disabled in `RELEASE` via `-DMDEPKG_NDEBUG`).
- **Hardware constraints**:
  - `SpmiDxe` does not re-initialize the SPMI arbiter (EE0-only XPU).
  - `UfsDxe` uses 1 MiB PRDT DMA; `PartitionDxe` binds only to LUN0 and LUN4 (skipping Boot LUN1/2).
  - `GblPlatformExitBootServices` restores RPMH DRV2 IRQ enable and clears stale GICD SPI 5 state (`PcdGicDistributorBase` + `APSS HM` offsets) so Linux `qcom_rpmh` receives TCS IRQs.
- **KeyMint**: `Color` is fixed to `GREEN` (`0`), `IsUnlocked` is `0`, `SetFuse` is never called, and `READ_KM_DEVICE_STATE` / `WRITE_KM_DEVICE_STATE` are omitted.

## `boot_<slot>` partition layout (96 MiB)

```text
0x000000 .. 0x5FFFFF  Stage 2 UEFI boot image v4 (~252 KB RELEASE, BootShim + FVMAIN_COMPACT)
0x600000 .. 0x7FEFFF  HBL1 archive (stock abl baseline + CRC32, seeded via --stock-abl)
0x7FF000 .. 0x7FFFFF  PABT trailing boot metadata (payload offset/size/CRC32, AVBf @ +0x80)
0x800000 .. 0x5FFFFFF Compacted trailing stock boot.img (AVB metadata kept)
```

## Memory layout (Stage 2 -> Linux)

```text
0xA2D00000 .. 0xA30FFFFF  Stage 2 UEFI FD (4 MiB, relocated by BootShim)
0xA7ED9000 .. 0xA7FFFFFF  UEFI RESV (64 KiB ring log @ +0x0, FB cursor @ +0x10000, 'HFDT' @ +0x10080)
0xA8000000 .. 0xAFFFFFFF  Linux Kernel buffer (128 MiB)
0xB4C00000 .. 0xB4DFFFFF  Linux FDT buffer (2 MiB)
0xB4E00000 .. 0xB7FFFFFF  Linux Ramdisk + LKM CPIO + Bootconfig buffer (50 MiB)
0xC20C0000 .. 0xD4DFFFFF  DXE Heap / PeilessSec UEFI memory & stack (301 MiB)
```
