# Kernel module: `noavb_partition_redirect`

Source: [kernel/](../kernel/) (`main.c`, `blk_io.c`, `boot_trailing.c`, `bl_baseline.c`, `lun4_gpt.c`, `hooks.c`, `sim_ota.c`, `noavb_houji_internal.h`)
Build target: Xiaomi 14 (`houji`), Android 14-6.1 KMI, built against
`/opt/ddk/kdir/android14-6.1` with `/opt/ddk/clang/clang-r487747c`.

## Build

```bash
bash scripts/build_kernel_module.sh
# Output: build/ko/noavb_partition_redirect_android14-6.1.ko
```

`scripts/build_houji.sh` automatically rebuilds the module when `kernel/` or
`tools/patch_module_vermagic.py` changes, embeds it into the auto-generated
`NoAvbLkmBlob.h`, and Stage 2 injects it into the RAM `initrd` CPIO overlay at
boot time (patching `vermagic` to match the trailing kernel).

## Responsibilities

### 1. Whole-disk LUN4 GPT virtualization

Instead of creating `/dev/block/by-name/vbmeta_a -> xbmeta_a` symlinks, the
module intercepts reads/writes to the renamed partition so userspace and OTA
tools see an unmodified stock LUN4 GPT layout (`vbmeta_a` present, backed by
physical `xbmeta_a`).

### 2. `boot_a` / `boot_b` trailing layout & `HBL1` baseline

```text
0x000000 .. 0x5FFFFF  Stage 2 UEFI front (protected from OTA overwrites)
0x600000 .. 0x7FEFFF  HBL1 archive (stock abl baseline + CRC32)
0x7FF000 .. 0x7FFFFF  PABT metadata (trailing payload offset/size/CRC32)
0x800000 .. end       Trailing stock boot.img (logical 0..88 MiB)
```

- Logical reads of the active `boot_<slot>` reconstruct the full 96 MiB stock
  `boot.img` (trailing payload + zero padding + saved 64-byte `AVBf` footer).
- Active `abl_<slot>` reads return the stock baseline stored in `HBL1` (on
  OS4.0.2, SHA-256 `24ed4595...`), while physical `abl_a`/`abl_b` stays on
  pinned `abl_307.img` (`43a24508...`).
- OTA writes to `boot_<target>` redirect 0..88 MiB to `0x800000+` and buffer
  88..96 MiB in a temporary 8 MiB `vmalloc` region.

### 3. Fail-closed finalization before slot switch / reboot

Before `misc` slot-switch writes or `__arm64_sys_reboot` proceed:

1. Parses the new stock boot header at `0x800000` and verifies
   `payload_end <= 88 MiB`.
2. Checks the temporary 8 MiB overflow (must be zero / trailing AVB metadata).
3. Saves the new stock `abl` into the target slot's `HBL1` baseline
   archive, then restores pinned `abl_307` onto the physical target slot.
4. Copies the Stage 2 front from the active slot to the target slot, updates
   `PABT` metadata + CRC32 at `0x7FF000`, and verifies readback.
5. Rejects slot switch / reboot with `-EIO` if any check fails.

## Notes

- Loaded early from `initrd` via Stage 2's CPIO injection (no KernelSU
  dependency required for loading).
- `init_boot_ksu.img` is independent of `noavb_partition_redirect.ko`.
