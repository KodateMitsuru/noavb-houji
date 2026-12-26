#!/usr/bin/env python3
"""Inspect Xiaomi 14 (houji) ABL images from full packages, firmware-only zips, or raw files.

Checks:
  - ELF Qualcomm HASH segment OEM metadata Anti-Rollback version
  - unpacked LinuxLoader PE for UTF-16 vbmeta_a / vbmeta runtime GPT lookup strings
"""
import argparse
import hashlib
import io
import json
import lzma
import struct
import sys
import tarfile
import zipfile
from pathlib import Path

LZMA_GUID = bytes.fromhex("98584eee143959429d6edc7bd79403cf")
# GUID bytes little-endian for EE4E5898-3914-4259-9D6E-DC7BD79403CF
LZMA_GUID_LE = bytes.fromhex("98584eee143959429d6edc7bd79403cf")


def read_abl_bytes(path: Path) -> tuple[bytes, str]:
    name = path.name.lower()
    if name.endswith(".tgz") or name.endswith(".tar.gz"):
        with tarfile.open(path, "r:gz") as tf:
            candidates = []
            for m in tf.getmembers():
                base = m.name.rsplit("/", 1)[-1]
                if base in ("abl.elf", "abl.img"):
                    candidates.append(m)
            if not candidates:
                raise SystemExit(f"no abl.elf/abl.img in {path}")
            # Prefer images/abl.elf or firmware-update/abl.img; otherwise first
            m = candidates[0]
            return tf.extractfile(m).read(), m.name
    if name.endswith(".zip"):
        with zipfile.ZipFile(path) as zf:
            candidates = [n for n in zf.namelist() if n.rsplit("/", 1)[-1] in ("abl.elf", "abl.img")]
            if not candidates:
                raise SystemExit(f"no abl.elf/abl.img in {path}")
            return zf.read(candidates[0]), candidates[0]
    return path.read_bytes(), str(path)


def parse_elf_hash_segment(data: bytes) -> dict:
    if data[:4] != b"\x7fELF":
        return {"error": "not ELF"}
    ei_class = data[4]
    if ei_class != 1:
        return {"error": f"unsupported ELF class {ei_class}"}
    e_phoff, = struct.unpack_from("<I", data, 28)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
            "<IIIIIIII", data, off
        )
        segs.append({
            "type": p_type, "offset": p_offset, "vaddr": p_vaddr,
            "filesz": p_filesz, "memsz": p_memsz, "flags": p_flags,
        })
    hash_segs = [s for s in segs if (s["flags"] & 0x02000000) and s["filesz"] > 0]
    if not hash_segs:
        # fallback: last non-empty segment with offset > load
        hash_segs = [s for s in segs if s["type"] == 0 and s["filesz"] > 0 and s["offset"] > 0]
    if not hash_segs:
        return {"error": "no HASH program header"}
    s = hash_segs[-1]
    seg = data[s["offset"]:s["offset"] + s["filesz"]]
    if len(seg) < 40:
        return {"error": "hash segment too small"}
    reserved, version = struct.unpack_from("<II", seg, 0)
    if version == 7:
        common_sz, qti_sz, oem_sz, hash_sz, qti_sig_sz, qti_cert_sz, oem_sig_sz, oem_cert_sz = struct.unpack_from("<8I", seg, 8)
        hdr_sz = 40
    elif version == 8:
        common_sz, qti_sz, oem_sz, hash_sz, qti_sig_sz, qti_cert_sz, oem_sig_sz, oem_cert_sz = struct.unpack_from("<8I", seg, 8)
        hdr_sz = 56
    elif version == 6:
        hash_sz, qti_sig_sz, qti_cert_sz, oem_sig_sz, oem_cert_sz, common_sz, qti_sz, oem_sz = struct.unpack_from("<8I", seg, 8)
        hdr_sz = 40
    else:
        return {"version": version, "error": "unsupported hash segment version"}
    off = hdr_sz
    common = seg[off:off + common_sz]; off += common_sz
    qti = seg[off:off + qti_sz]; off += qti_sz
    oem = seg[off:off + oem_sz]; off += oem_sz
    out = {
        "hash_version": version,
        "common_metadata_size": common_sz,
        "qti_metadata_size": qti_sz,
        "oem_metadata_size": oem_sz,
        "hash_table_size": hash_sz,
        "qti_signature_size": qti_sig_sz,
        "qti_cert_chain_size": qti_cert_sz,
        "oem_signature_size": oem_sig_sz,
        "oem_cert_chain_size": oem_cert_sz,
    }
    if len(common) >= 24:
        major, minor, sw_id, sec_sw_id, hash_algo, mrc = struct.unpack_from("<6I", common, 0)
        out["common_metadata"] = {
            "major": major, "minor": minor, "software_id": sw_id,
            "secondary_software_id": sec_sw_id, "hash_algo": hash_algo, "mrc_target": mrc,
        }
    if len(oem) >= 12:
        major, minor, arb = struct.unpack_from("<3I", oem, 0)
        # V20/V30 have ARB at +8; legacy V00/V10 have it at +116
        if major >= 2:
            arb_version = arb
        elif len(oem) >= 120:
            arb_version = struct.unpack_from("<I", oem, 116)[0]
        else:
            arb_version = arb
        out["oem_metadata"] = {"major": major, "minor": minor, "anti_rollback_version": arb_version}
        if len(oem) >= 136:
            # V20/V30 fields: soc_hw_vers 12*u32 at +16, product_segment_id at +64,
            # oem_id at +136, oem_product_id +140, flags +220
            if len(oem) >= 224:
                out["oem_metadata"]["product_segment_id"] = struct.unpack_from("<I", oem, 64)[0]
                out["oem_metadata"]["oem_id"] = struct.unpack_from("<I", oem, 136)[0]
                out["oem_metadata"]["oem_product_id"] = struct.unpack_from("<I", oem, 140)[0]
                out["oem_metadata"]["flags"] = struct.unpack_from("<I", oem, 220)[0]
    return out


def _parse_fv_header(buf: bytes, at: int):
    if buf[at + 0x28:at + 0x2c] != b"_FVH":
        raise ValueError(f"no _FVH at {at:#x}")
    length, = struct.unpack_from("<Q", buf, at + 0x20)
    attr, hdrlen, csum, ext, rsv, rev = struct.unpack_from("<IHHHBB", buf, at + 0x2c)
    return {"at": at, "length": length, "hdrlen": hdrlen, "ext": ext}


def _iter_ffs(buf: bytes, fv: dict):
    at = fv["at"] + fv["hdrlen"]
    if fv.get("ext"):
        ext_at = fv["at"] + fv["ext"]
        ext_size, = struct.unpack_from("<I", buf, ext_at + 16)
        at = (ext_at + ext_size + 7) & ~7
    end = fv["at"] + fv["length"]
    while at + 24 <= end:
        hdr = buf[at:at + 24]
        if hdr == b"\xff" * 24 or hdr[:16] == b"\x00" * 16:
            at += 8
            continue
        size = buf[at + 20] | (buf[at + 21] << 8) | (buf[at + 22] << 16)
        if size == 0xFFFFFF and at + 32 <= end:
            size, = struct.unpack_from("<I", buf, at + 24)
        if size < 24 or at + size > len(buf):
            break
        yield {"at": at, "type": hdr[18], "size": size}
        at = (at + size + 7) & ~7


def _iter_sections(buf: bytes, start: int, end: int):
    at = start
    while at + 4 <= end:
        size = buf[at] | (buf[at + 1] << 8) | (buf[at + 2] << 16)
        stype = buf[at + 3]
        if size < 4 or at + size > end:
            break
        yield {"at": at, "size": size, "type": stype}
        at = (at + size + 3) & ~3


def unpack_abl_pe(data: bytes) -> bytes:
    e_phoff, = struct.unpack_from("<I", data, 28)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
            "<IIIIIIII", data, off
        )
        segs.append((p_type, p_offset, p_filesz))
    load = [s for s in segs if s[0] == 1][0]
    lo, ln = load[1], load[2]
    inner = data[lo:lo + ln]
    fv = _parse_fv_header(inner, 0)
    lzma_at = None
    for f in _iter_ffs(inner, fv):
        for s in _iter_sections(inner, f["at"] + 24, f["at"] + f["size"]):
            if s["type"] == 0x02:
                guid = inner[s["at"] + 4:s["at"] + 20]
                doff, _attr = struct.unpack_from("<HH", inner, s["at"] + 20)
                if guid == LZMA_GUID_LE or guid[:16] == LZMA_GUID_LE:
                    lzma_at = s["at"] + doff
    if lzma_at is None:
        raise ValueError("no LZMA GUID_DEFINED section in inner FV")
    raw = inner[lzma_at:]
    props = raw[0]
    dsize, usize = struct.unpack_from("<IQ", raw, 1)
    dec = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE)
    out = dec.decompress(raw, max_length=usize + 0x1000)
    outer = out
    # outer FV starts at offset 8 in unpacked data (8-byte prefix)
    fv2 = _parse_fv_header(outer, 8)
    pe = None
    for f in _iter_ffs(outer, fv2):
        for s in _iter_sections(outer, f["at"] + 24, f["at"] + f["size"]):
            if s["type"] == 0x10:
                pe = outer[s["at"] + 4:s["at"] + s["size"]]
    if pe is None:
        raise ValueError("no PE32 section in outer FV")
    return pe


def inspect(path: Path) -> dict:
    data, member = read_abl_bytes(path)
    info = {
        "source": str(path),
        "member": member,
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }
    try:
        info.update(parse_elf_hash_segment(data))
    except Exception as e:
        info["elf_error"] = str(e)
    try:
        pe = unpack_abl_pe(data)
        info["pe_size"] = len(pe)
        info["pe_md5"] = hashlib.md5(pe).hexdigest()
        info["pe_sha256"] = hashlib.sha256(pe).hexdigest()
        info["has_utf16_vbmeta_a"] = (b"v\x00b\x00m\x00e\x00t\x00a\x00_\x00a\x00\x00\x00" in pe)
        info["has_utf16_vbmeta"] = (b"v\x00b\x00m\x00e\x00t\x00a\x00\x00\x00" in pe)
        info["vulnerable_noavb"] = info["has_utf16_vbmeta_a"] or info["has_utf16_vbmeta"]
    except Exception as e:
        info["unpack_error"] = str(e)
    arb = info.get("oem_metadata", {}).get("anti_rollback_version")
    if arb is not None:
        info["arb_version"] = arb
    return info


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("path", help="firmware .tgz/.zip or raw abl.elf/abl.img")
    args = ap.parse_args()
    info = inspect(Path(args.path))
    print(json.dumps(info, indent=2, ensure_ascii=False))


if __name__ == "__main__":
    main()
