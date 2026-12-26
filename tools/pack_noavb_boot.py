#!/usr/bin/env python3
"""Pack a 96 MiB NoAVB complete boot image:
  0x000000..stage2_pure : Stage 2 UEFI boot image (Android v4)
  0x600000..0x7FF000    : reserved for LKM HBL1 baseline archive
  0x7FF000..0x7FF040    : PABT v1 metadata header
  0x7FF080..0x7FF0C0    : authoritative 64-byte AVBf footer from stock boot
  0x800000..            : trailing stock boot payload (0..vb_off+vb_size)
  tail 4 KiB            : zeroed
"""
import argparse
import hashlib
import struct
import zlib
from pathlib import Path

S = 4096
BOOT_PART_SIZE = 96 * 1024 * 1024
BASELINE_OFF = 0x600000
META_OFF = 0x7FF000
BASELINE_MAX_SIZE = META_OFF - BASELINE_OFF
BASELINE_MAGIC = 0x314C4248  # 'HBL1'
BASELINE_VERSION = 3
PAYLOAD_OFF = 0x800000
MAX_TRAILING = 88 * 1024 * 1024


def boot_payload_end(img: bytes) -> tuple[int, int]:
    assert img[:8] == b"ANDROID!", f"bad ANDROID! magic: {img[:8]!r}"
    hdr_ver = struct.unpack_from("<I", img, 40)[0]
    kernel_size = struct.unpack_from("<I", img, 8)[0]
    ramdisk_size = struct.unpack_from("<I", img, 12)[0]
    assert hdr_ver == 4, f"expected boot header v4, got {hdr_ver}"
    sig_size = struct.unpack_from("<I", img, 1580)[0]

    def align(x: int) -> int:
        return (x + S - 1) // S * S

    total = S + align(kernel_size) + align(ramdisk_size) + align(sig_size)
    return total, hdr_ver


def pack_boot(stage2_path: Path, stock_path: Path, out_path: Path, stock_abl_path: Path | None = None) -> None:
    stage2 = stage2_path.read_bytes()
    stock = stock_path.read_bytes()
    assert len(stock) == BOOT_PART_SIZE, f"stock boot size {len(stock)} != {BOOT_PART_SIZE}"

    stage2_pure, stage2_hv = boot_payload_end(stage2)
    assert stage2_pure <= BASELINE_OFF, (
        f"Stage 2 front {stage2_pure} exceeds baseline offset {BASELINE_OFF:#x}"
    )

    pure, hdr_ver = boot_payload_end(stock)
    footer = stock[-64:]
    assert footer[:4] == b"AVBf", f"missing AVBf footer: {footer[:4]!r}"
    ver_major = struct.unpack_from(">I", footer, 4)[0]
    orig_size = struct.unpack_from(">Q", footer, 12)[0]
    vb_off = struct.unpack_from(">Q", footer, 20)[0]
    vb_size = struct.unpack_from(">Q", footer, 28)[0]
    assert ver_major == 1 and orig_size >= pure and vb_off == orig_size, (
        ver_major, orig_size, pure, vb_off
    )
    assert stock[vb_off:vb_off + 4] == b"AVB0", stock[vb_off:vb_off + 4]

    # Validate gap pure..orig: if nonzero it must start with AVB0 cert block.
    gap = stock[pure:orig_size]
    nz = next((i for i, b in enumerate(gap) if b), None)
    if nz is not None:
        assert nz == 0 and stock[pure:pure + 4] == b"AVB0", (nz, stock[pure:pure + 4])

    stored = stock[:orig_size] + stock[vb_off:vb_off + vb_size]
    assert len(stored) <= MAX_TRAILING, f"trailing payload too large: {len(stored)}"

    flags = 0x4 | 0x2 | 0x8
    crc = zlib.crc32(stored) & 0xFFFFFFFF
    meta = struct.pack(
        "<IHHQQIIIQQQI",
        0x54424150, 1, 64, PAYLOAD_OFF, len(stored), hdr_ver, flags, crc,
        orig_size, vb_off, len(stock), 0,
    )
    meta_crc = zlib.crc32(meta[:60]) & 0xFFFFFFFF
    meta = meta[:60] + struct.pack("<I", meta_crc)
    assert len(meta) == 64

    out = bytearray(BOOT_PART_SIZE)
    out[:stage2_pure] = stage2[:stage2_pure]
    abl_info = "none"
    if stock_abl_path is not None:
        abl_data = stock_abl_path.read_bytes()
        abl_sz = len(abl_data)
        assert 0 < abl_sz <= 4 * 1024 * 1024, f"unexpected stock abl size: {abl_sz}"
        abl_off = S
        total_sz = ((abl_off + abl_sz + S - 1) // S) * S
        assert total_sz <= BASELINE_MAX_SIZE, f"HBL1 baseline {total_sz} > {BASELINE_MAX_SIZE}"
        abl_crc = zlib.crc32(abl_data) & 0xFFFFFFFF
        hbl_hdr = struct.pack(
            "<II3I3II20s",
            BASELINE_MAGIC, BASELINE_VERSION,
            abl_sz, 0, 0,
            abl_crc, 0, 0,
            total_sz,
            b"\x00" * 20,
        )
        assert len(hbl_hdr) == 56
        out[BASELINE_OFF:BASELINE_OFF + len(hbl_hdr)] = hbl_hdr
        out[BASELINE_OFF + abl_off:BASELINE_OFF + abl_off + abl_sz] = abl_data
        abl_info = f"{abl_sz} B (crc={abl_crc:#010x}, total={total_sz} B) @ {BASELINE_OFF:#x}"

    out[META_OFF:META_OFF + 64] = meta
    out[META_OFF + 128:META_OFF + 192] = footer
    out[PAYLOAD_OFF:PAYLOAD_OFF + len(stored)] = stored

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(out)

    sha = hashlib.sha256(out).hexdigest()
    print(f"packed {out_path} ({len(out)} B, sha256={sha})")
    print(f"  stage2 front : {len(stage2)} B (pure={stage2_pure} B, hv={stage2_hv})")
    print(f"  HBL1 abl     : {abl_info}")
    print(f"  trailing     : {len(stored)} B (pure={pure}, orig={orig_size}, vb={vb_size}, crc={crc:#010x})")
    print(f"  PABT meta    : {META_OFF:#x} (crc={meta_crc:#010x}), footer @ {META_OFF + 128:#x}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage2", type=Path, required=True)
    ap.add_argument("--stock-boot", type=Path, required=True)
    ap.add_argument("--stock-abl", type=Path, default=None)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    pack_boot(args.stage2, args.stock_boot, args.out, args.stock_abl)


if __name__ == "__main__":
    main()
