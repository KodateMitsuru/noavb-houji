# Porting and build notes

## Build prerequisites

The repository is self-contained for UEFI/Stage2 building:

- Vendored Tianocore `edk2-stable202611` (`556dcfb466e9f05affeaff881d738807f8156d3c`) core packages under `edk2/` (`CLANGDWARF` toolchain) paired with CLO `QcomModulePkg` (`c63d5920b04d93c182adeb764d8befa796406ae6`).
- Host tools: `bash`, `rsync`, `make`, `gcc`, `python3`, `clang`, `llvm-ar`, `llvm-objcopy`.
- BaseTools is built locally from `edk2/BaseTools` with GCC 23 compatibility flags; no prebuilt BaseTools or Python venv is required.
- For `noavb_partition_redirect.ko` only: Android DDK at `/opt/ddk` (kernel tree `/opt/ddk/kdir/android14-6.1` and clang `clang-r487747c`).
- OTA/device images remain external (official 4.0.2 package extraction).

## Source layout after refactoring

- `edk2/`: vendored CLO EDK2 + `QcomModulePkg` (with `TrailingBoot.[ch]`, `HoujiOemRot.h`, `fdtcompat.h`, and all NoAVB/KeyMint/LKM-handoff changes directly in-tree; `NoAvbLkmBlob.h` is auto-generated into `build/clo_work/`).
- `Platforms/HoujiPkg/`:
  - `HoujiNoSb.dsc`, `Houji.fdf`, `HoujiPkg.dec`, `HoujiPlatform.dsc.inc`
  - Custom drivers: `NoAvbClockStub`, `NoAvbSpmiLiteDxe`, `NoAvbUfsLiteDxe`
  - 27 in-use DXE binaries + 6 `RawFiles` (`BDS_Menu.cfg`, `SecParti.cfg`, `XBLCore.te`, `logo1.bmp`, `uefipil.cfg`, `uefiplat.cfg`)

## Build & pack

```bash
# Incremental build (use CLEAN_BUILD=1 after changing upstream baselines)
CLANG_BIN=/usr/bin/ CLEAN_BUILD=1 bash scripts/build_houji.sh

# Pack release boot_noavb.img
python3 tools/pack_noavb_boot.py \
  --stage2 output/uefi_houji_nosb_v4.img \
  --stock-boot build/ota_4.0.2_raw/boot.img \
  --stock-abl build/ota_4.0.2_raw/abl_stock_402.img \
  --out output/release_4.0.2_noavb/images/boot_noavb.img
```

## Regenerating device DXEs / OEM RoT

```bash
python3 tools/extract_uefi.py /path/to/uefi.img \
  --out Platforms/HoujiPkg/Device/xiaomi-houji

python3 tools/avb_rot.py /path/to/vbmeta_system.img \
  --header edk2/QcomModulePkg/Library/avb/HoujiOemRot.h
```
