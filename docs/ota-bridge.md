# OTA handling on houji

OTA compatibility is handled entirely inside the kernel by
`noavb_partition_redirect.ko`—there is no userspace `update_engine` shim, no
`LD_PRELOAD` hook, and no `/dev/block/by-name` symlink hack.

## How A/B OTA works

1. **`vbmeta_a` <-> `xbmeta_a`**:
   Physical LUN4 GPT keeps `vbmeta_a` renamed to `xbmeta_a` so Stage 1 stays in
   `NO_AVB`. `noavb_partition_redirect.ko` exposes the stock `vbmeta_a` view transparently
   for both source reads and OTA target writes.
2. **`boot_<target>`**:
   - `update_engine` writes a normal 96 MiB stock `boot.img`.
   - The module redirects 0..88 MiB to physical `0x800000+` and buffers
     88..96 MiB in RAM, leaving the front Stage 2 untouched.
   - Before slot switch, it validates `payload_end <= 88 MiB`, copies the
     Stage 2 front from the active slot, writes `PABT` + CRC32 at `0x7FF000`,
     and verifies readback.
3. **`abl`**:
   - New stock `abl` written by OTA is archived into the target slot's `HBL1`
     baseline (`0x600000..0x7FEFFF`) so incremental OTA source verification
     always sees the matching stock version (e.g. OS4.0.2 `24ed4595...`).
   - Before slot switch, physical `abl_<target>` is restored to pinned
     `abl_307.img` (`43a24508...`) so Stage 1 keeps entering `NO_AVB`.
4. **Fail-closed guard**:
   - Writes to `misc` (slot switch) and `__arm64_sys_reboot` trigger
     finalization first and return `-EIO` if the target slot is dirty or
     unsafe.

## First-time / manual release packing

Always pass `--stock-abl` when packing `boot_noavb.img` so the `HBL1` archive
is pre-seeded:

```bash
python3 tools/pack_noavb_boot.py \
  --stage2 output/uefi_houji_nosb_v4.img \
  --stock-boot build/ota_4.0.2_raw/boot.img \
  --stock-abl build/ota_4.0.2_raw/abl_stock_402.img \
  --out output/release_4.0.2_noavb/images/boot_noavb.img
```

After flashing a new `boot_a`/`boot_b`, the first boot may run a one-time
`vold` checkpoint/GC pass (`checkpoint=disable:10%`, ~6s). Once
`vold.checkpoint_committed=1`, subsequent normal boots skip it.
