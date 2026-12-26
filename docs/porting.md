# Porting and build notes

## Build prerequisites

`scripts/build_houji.sh` expects external SDK repositories in
`~/edkii_houji_work/`:

- `mu_aloha_platforms` pinned at commit
  `14ef986c8dd29dd82ef3067a1ebaa9cdd02450c1`
- `clo_abl_edk2` pinned at tag `KERNEL.PLATFORM.4.0.r1-15000-kernel.0` /
  commit `c63d5920b04d93c182adeb764d8befa796406ae6`
- Android DDK Clang at `/opt/ddk/clang/clang-r487747c/bin/` (and DDK kernel
  tree at `/opt/ddk/kdir/android14-6.1` for `noavb_houji_ota.ko`)
- Python venv with `edk2-pytool` dependencies in `~/edkii_houji_work/venv`

## Source layout after refactoring

- `src_overlay/Platforms/HoujiPkg/`:
  - `HoujiNoSb.dsc`, `Houji.fdf`, `HoujiPkg.dec`, `PlatformBuildNoSb.py`
  - Custom drivers: `NoAvbClockStub`, `NoAvbSpmiLiteDxe`, `NoAvbUfsLiteDxe`
  - 27 in-use DXE binaries + 6 `RawFiles` (`BDS_Menu.cfg`, `SecParti.cfg`,
    `XBLCore.te`, `logo1.bmp`, `uefipil.cfg`, `uefiplat.cfg`)
- `src_overlay/Platforms/QcomModulePkg/`:
  - Only 5 pure project files (`TrailingBoot.[ch]`, `HoujiOemRot.h`,
    `fdtcompat.h`, auto-generated `NoAvbLkmBlob.h`).
- `src_overlay/patches/`:
  - 6 focused patches (`0001-edk2-clang-compat` through
    `0006-linuxloader-minimal`) applied idempotently onto clean CLO
    `QcomModulePkg` (verified by combined SHA-256 stamp). `FastbootLib` and
    UI/menu sources are decoupled and excluded.

## Build & pack

```bash
# Incremental build (use CLEAN_BUILD=1 after changing upstream baselines)
CLANG_BIN=/opt/ddk/clang/clang-r487747c/bin/ CLEAN_BUILD=0 bash scripts/build_houji.sh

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
  --out src_overlay/Platforms/HoujiPkg/Device/xiaomi-houji

python3 tools/avb_rot.py /path/to/vbmeta_system.img \
  --header src_overlay/Platforms/QcomModulePkg/Library/avb/HoujiOemRot.h
```
