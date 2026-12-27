# Architecture

## Two-stage boot flow

```text
XBL (verifies abl_a/b signature, ARB=1)
  -> Stage 1: stock OS3.0.7.0.WNCCNXM ABL (abl_307.img, SHA-256 43a24508...)
       - LUN4 GPT has vbmeta_a renamed to xbmeta_a
       - Is_VERIFIED_BOOT_2() enters NO_AVB branch (skips AVB on boot front)
       - Loads boot_<slot> front (Android boot image v4 = BootShim + HoujiPkg FV)
       - Hands off FDT, cmdline, bootconfig, and RAM initrd (0xB58AF000..0xB7FFE5CC)
  -> BootShim relocates UEFI FV to 0xA2D00000 (size 0x00400000) and jumps
  -> Stage 2: HoujiPkg (NoSb, minimal headless UEFI)
       - Drivers: NoAvbClockStub, NoAvbSpmiLiteDxe, NoAvbUfsLiteDxe (PRDT DMA)
       - Reads trailing stock boot.img from boot_<slot> @ 0x800000 (PABT @ 0x7FF000)
       - KeyMint/AVB provisioning (reads xbmeta_a -> vbmeta_b, falls back to HoujiOemRot.h)
           * KeyMasterSetRotAndBootState(Color=GREEN, IsUnlocked=FALSE, OS ver/SPL)
           * SetVerifiedBootHash + SPU
           * KeyMasterSendMilestone
       - Normal boot:
           * Reuses Stage 1 FDT & cmdline directly (skips dtbo/vendor_boot/init_boot UFS reads)
           * Copies RAM initrd down to 0xB50AB000 (8 MiB headroom)
           * Scans kernel vermagic, extracts module lists from RAM initrd, appends
             noavb_partition_redirect.ko CPIO overlay and merges bootconfig (+16 qspa lines)
       - Recovery boot:
           * Preserves full vendor_boot + init_boot + dtbo load path
       - Flushes S2.TXT to /dev/logfs, calls ExitBootServices(), jumps to kernel
  -> Linux kernel (GKI 6.1.157)
       - Loads noavb_partition_redirect.ko early from initrd CPIO
       - Virtualizes LUN4 GPT (xbmeta_a -> vbmeta_a), boot trailing layout, and
         abl baseline view before Android userspace mounts / verifies partitions
```

## Key design principles

- **Minimal Stage 2 footprint**: Fastboot UI, `FastbootLib`, `DrawUI`,
  `FastbootMenu`, `MenuKeysDetection`, `RmVmDxe`, `AcpiRgrt`, unused DXE
  binaries, unused panel configs, ACPI tables, and `RegulatoryLogos.png` are
  all removed. On boot failure, Stage 2 flushes `S2.TXT` and cold-resets.
- **No userspace hacks**: No symlinks in `/dev/block/by-name` and no userspace
  OTA bridge daemon; virtualization lives inside `noavb_partition_redirect.ko`.
- **Hardware-safe SPMI & UFS**:
  - `NoAvbSpmiLiteDxe` avoids re-initializing the SPMI arbiter (EE0-only XPU on
    real silicon triggers an instant TZ reset on unauthorized writes).
  - `NoAvbUfsLiteDxe` wakes UFS cleanly and performs 1 MiB zero-copy PRDT DMA
    without hot re-init hangs.
- **Fuse-safe KeyMint**:
  - `Color` is always forced to `GREEN` (`SetFuse` is never triggered).
  - `READ_KM_DEVICE_STATE` / `WRITE_KM_DEVICE_STATE` are absent.
  - `VBSendRot` in `VerifiedBootDxe` is skipped to avoid tamper fuses.

## `boot_<slot>` partition layout (96 MiB)

```text
0x000000 .. 0x5FFFFF  Stage 2 UEFI boot image v4 (~1.3 MiB, BootShim + FVMAIN_COMPACT)
0x600000 .. 0x7FEFFF  HBL1 archive (stock abl baseline + CRC32, seeded via --stock-abl)
0x7FF000 .. 0x7FFFFF  PABT trailing boot metadata (payload offset/size/CRC32)
0x800000 .. 0x5FFFFFF Compacted trailing stock boot.img (AVB metadata kept)
```

## Repository boundary

- Single repository, upstream Tianocore `edk2-stable202611` (`556dcfb4...`) core
  packages + CLO `QcomModulePkg` (`c63d5920...`); no Project Mu / WOA SDK.
- `edk2/` holds the trimmed `edk2-stable202611` core packages (`ArmPkg`,
  `ArmPlatformPkg`, `BaseTools`, `EmbeddedPkg`, `FatPkg`, `MdeModulePkg`,
  `MdePkg`, `UefiCpuPkg`) and `QcomModulePkg` with all NoAVB / trailing-boot /
  KeyMint / LKM-handoff modifications applied directly in-tree.
- `Platforms/HoujiPkg/`, `Silicon/QC/Sm8650/QcomPkg/`, `BootShim/`, `kernel/`,
  and `tools/` are project-owned / Qualcomm-AOSP platform code.
- External-only: `/opt/ddk` for the LKM and OTA/device images for packing; QEMU
  test helpers are local and not tracked.
