# Build and porting notes

## Build prerequisites

The repository is self-contained for Stage 2 UEFI building:

- Vendored upstream Tianocore `edk2-stable202611` (`ArmPkg`, `ArmPlatformPkg`, `BaseTools`, `EmbeddedPkg`, `FatPkg`, `MdeModulePkg`, `MdePkg`, `UefiCpuPkg`) under `edk2/` (`CLANGDWARF` toolchain).
- Host tools: `bash`, `rsync`, `make`, `gcc`, `python3`, `clang`, `llvm-ar`, `llvm-objcopy`.
- `BaseTools` is built locally from `edk2/BaseTools`; no prebuilt tools or Python venv required.
- For `noavb_partition_redirect.ko` only: Android DDK at `/opt/ddk` (`/opt/ddk/kdir/android14-6.1` and `clang-r487747c`).
- Stock OTA images (`boot.img`, `abl_stock_402.img`) remain external under `build/ota_4.0.2_raw/`.

## Source layout

- `BootShim/`: ARM64 Linux-header shim (`BootShim.S`) that captures StockABL's `x0` FDT pointer at `0xA7EE9080` (`'HFDT'`), relocates the 4 MiB FV to `0xA2D00000`, and enters upstream `ArmPlatformPkg/PeilessSec`.
- `Platforms/HoujiPkg/`:
  - `HoujiNoSb.dsc`, `Houji.fdf`, `HoujiPkg.dec`, `HoujiPlatform.dsc.inc`
  - `Application/GblBootApp/`: board-agnostic pure-C Android GBL (`GblBootApp.inf`, `GblBootApp.c`, `GblBootImg.c`, `GblAvb.c`, `GblDisk.c`)
  - `Driver/GblPlatformDxe/`: Xiaomi 14 / SM8650 GBL EFI protocol provider (`NoAvbLkmBlob.h` is auto-generated into `build/clo_work/` during build)
  - `Driver/{UfsDxe,SpmiDxe,SmciDxe,RngDxe}/`: clean-room SM8650 hardware DXE drivers
  - `Device/xiaomi-houji/`: `APRIORI.inc`, `DXE.inc`, `DXE.dsc.inc`, `PcdsFixedAtBuild.dsc.inc`, `Library/PlatformMemoryMapLib/`
  - `Library/{ArmPlatformLib,MemoryMapHelperSecLib,PlatformBootManagerLib,PlatformPeiLib,QcomGeniSerialPortLib}/` & `MemoryInitPei/`

## Build & pack

```bash
# Default RELEASE build (silent, -DMDEPKG_NDEBUG, ~252 KB) + pack boot_noavb.img
bash scripts/pack_release.sh

# Fast incremental RELEASE rebuild
CLEAN_BUILD=0 bash scripts/pack_release.sh

# DEBUG audit build (enables live green scrolling framebuffer log)
BUILD_TARGET=DEBUG bash scripts/pack_release.sh

# Stage 2 UEFI image only
CLANG_BIN=/usr/bin/ CLEAN_BUILD=1 BUILD_TARGET=RELEASE bash scripts/build_houji.sh
```

## Adapting to another SM8650 device

1. Update `Platforms/HoujiPkg/Device/xiaomi-houji/Library/PlatformMemoryMapLib/PlatformMemoryMapLib.c` and `PcdsFixedAtBuild.dsc.inc` if the target device's DDR/DXE Heap/Display Reserved ranges differ.
2. Verify the target device's hardware QRNG address in `Platforms/HoujiPkg/Driver/RngDxe/RngDxe.c` (`0x010C3000` on SM8650) and PMIC battery-protection SDAM register (`0x8252`) in `GblPlatformDxe/OsConfigDt.c`.
3. `GblBootApp` requires no device-specific edits.
