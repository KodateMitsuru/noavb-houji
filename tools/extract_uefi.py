#!/usr/bin/env python3
"""Extract houji stock UEFI DXE drivers/configs from uefi.img into HoujiPkg overlay."""
import argparse
import gzip
import lzma
import struct
import uuid
from pathlib import Path

LZMA_GUID = "ee4e5898-3914-4259-9d6e-dc7bd79403cf"
TIANO_GUID = "1d301fe9-be79-4353-91c2-d23bc959ae0c"

FTYPES = {0x01: "RAW", 0x02: "FREEFORM", 0x03: "SEC", 0x04: "PEI_CORE",
          0x05: "DXE_CORE", 0x06: "PEIM", 0x07: "DRIVER", 0x08: "COMBINED_PEIM_DRIVER",
          0x09: "APPLICATION", 0x0A: "MM", 0x0B: "FV_IMAGE", 0xF0: "PAD"}
STYPES = {0x01: "COMPRESSION", 0x02: "GUID_DEFINED", 0x10: "PE32", 0x11: "PIC",
          0x12: "TE", 0x13: "DXE_DEPEX", 0x14: "VERSION", 0x15: "UI",
          0x17: "FV_IMAGE", 0x18: "FREEFORM_SUBTYPE_GUID", 0x19: "RAW", 0x1B: "PEI_DEPEX"}

QCOM_INF_PATHS = {
    "EnvDxeEnhanced": "QcomPkg/Drivers/EnvDxe/EnvDxe.inf",
    "ParserDxe": "QcomPkg/Drivers/ParserDxe/ParserDxe.inf",
    "SerialPortDxe": "QcomPkg/Drivers/SerialPortDxe/SerialPortDxe.inf",
    "VerifiedBootDxe": "QcomPkg/Drivers/VerifiedBootDxe/VerifiedBootDxe.inf",
    "PsStateDxe": "QcomPkg/Drivers/PsStateDxe/PsStateDxe.inf",
    "EmbeddedMonotonicCounter": "QcomPkg/Drivers/EmbeddedMonotonicCounter/EmbeddedMonotonicCounter.inf",
    "ResetRuntimeDxe": "QcomPkg/Drivers/ResetRuntimeDxe/ResetRuntimeDxe.inf",
    "FontDxe": "QcomPkg/Drivers/FontDxe/FontDxe.inf",
    "ChipInfo": "QcomPkg/Drivers/ChipInfoDxe/ChipInfoDxe.inf",
    "IPCCDxe": "QcomPkg/Drivers/IPCCDxe/IPCCDxe.inf",
    "SPMI": "QcomPkg/Drivers/SPMIDxe/SPMIDxe.inf",
    "PlatformInfoDxeDriver": "QcomPkg/Drivers/PlatformInfoDxe/PlatformInfoDxe.inf",
    "DALSys": "QcomPkg/Drivers/DALSYSDxe/DALSYSDxe.inf",
    "HALIOMMU": "QcomPkg/Drivers/HALIOMMUDxe/HALIOMMUDxe.inf",
    "HWIODxeDriver": "QcomPkg/Drivers/HWIODxe/HWIODxe.inf",
    "I2C": "QcomPkg/Drivers/I2CDxe/I2CDxe.inf",
    "DALTLMM": "QcomPkg/Drivers/TLMMDxe/TLMMDxe.inf",
    "CmdDbDxe": "QcomPkg/Drivers/CmdDbDxe/CmdDbDxe.inf",
    "PwrUtilsDxe": "QcomPkg/Drivers/PwrUtilsDxe/PwrUtilsDxe.inf",
    "RpmhDxe": "QcomPkg/Drivers/RpmhDxe/RpmhDxe.inf",
    "NpaDxe": "QcomPkg/Drivers/NpaDxe/NpaDxe.inf",
    "ULogDxe": "QcomPkg/Drivers/ULogDxe/ULogDxe.inf",
    "VcsDxe": "QcomPkg/Drivers/VcsDxe/VcsDxe.inf",
    "ICBDxe": "QcomPkg/Drivers/ICBDxe/ICBDxe.inf",
    "SmemDxe": "QcomPkg/Drivers/SmemDxe/SmemDxe.inf",
    "ButtonsDxe": "QcomPkg/Drivers/ButtonsDxe/ButtonsDxe.inf",
    "RmVmDxe": "QcomPkg/Drivers/RmVmDxe/RmVmDxe.inf",
    "SPSSDxe": "QcomPkg/Drivers/SPSSDxe/SPSSDxe.inf",
    "MailboxDxe": "QcomPkg/Drivers/MailboxDxe/MailboxDxe.inf",
    "QcomScmiDxe": "QcomPkg/Drivers/QcomScmiDxe/QcomScmiDxe.inf",
    "Qup": "QcomPkg/Drivers/QupDxe/QupDxe.inf",
    "UFSDxe": "QcomPkg/Drivers/UFSDxe/UFSDxe.inf",
    "UsbConfigDxe": "QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.inf",
    "ClockDxe": "QcomPkg/Drivers/ClockDxe/ClockDxe.inf",
    "PmicDxe": "QcomPkg/Drivers/PmicDxe/PmicDxe.inf",
    "QcomWDogDxe": "QcomPkg/Drivers/QcomWDogDxe/QcomWDogDxe.inf",
    "ScmDxeCompat": "QcomPkg/Drivers/ScmDxeCompat/ScmDxeCompat.inf",
    "TzDxeLA": "QcomPkg/Drivers/TzDxeLA/TzDxeLA.inf",
    "ShmBridgeDxeLA": "QcomPkg/Drivers/ShmBridgeDxeLA/ShmBridgeDxeLA.inf",
    "QRKSDxe": "QcomPkg/Drivers/QRKSDxe/QRKSDxe.inf",
    "DiskIoDxe": "QcomPkg/Drivers/DiskIoDxe/DiskIoDxe.inf",
    "PartitionDxe": "QcomPkg/Drivers/PartitionDxe/PartitionDxe.inf",
    "RngDxe": "QcomPkg/Drivers/RNGDxe/RngDxe.inf",
    "SimpleTextInOutSerial": "QcomPkg/Drivers/SimpleTextInOutSerialDxe/SimpleTextInOutSerial.inf",
    "SPI": "QcomPkg/Drivers/SPIDxe/SPIDxe.inf",
    "SdccDxe": "QcomPkg/Drivers/SdccDxe/SdccDxe.inf",
    "PmicGlinkDxe": "QcomPkg/Drivers/PmicGlinkDxe/PmicGlinkDxe.inf",
    "UsbPwrCtrlDxe": "QcomPkg/Drivers/UsbPwrCtrlDxe/UsbPwrCtrlDxe.inf",
    "TsensDxe": "QcomPkg/Drivers/TsensDxe/TsensDxe.inf",
    "DDRInfoDxe": "QcomPkg/Drivers/DDRInfoDxe/DDRInfoDxe.inf",
    "UsbfnDwc3Dxe": "QcomPkg/Drivers/UsbfnDwc3Dxe/UsbfnDwc3Dxe.inf",
    "XhciPciEmulation": "QcomPkg/Drivers/XhciPciEmulationDxe/XhciPciEmulationDxe.inf",
    "XhciDxe": "QcomPkg/Drivers/XhciDxe/XhciDxe.inf",
    "UsbBusDxe": "QcomPkg/Drivers/UsbBusDxe/UsbBusDxe.inf",
    "UsbMassStorageDxe": "QcomPkg/Drivers/UsbMassStorageDxe/UsbMassStorageDxe.inf",
    "UsbMsdDxe": "QcomPkg/Drivers/UsbMsdDxe/UsbMsdDxe.inf",
    "UsbDeviceDxe": "QcomPkg/Drivers/UsbDeviceDxe/UsbDeviceDxe.inf",
    "UsbInitDxe": "QcomPkg/Drivers/UsbInitDxe/UsbInitDxe.inf",
    "UCDxe": "QcomPkg/Drivers/UCDxe/UCDxe.inf",
    "PILDxe": "QcomPkg/Drivers/PILDxe/PILDxe.inf",
    "PILProxyDxe": "QcomPkg/Drivers/PILProxyDxe/PILProxyDxe.inf",
    "FvDxe": "QcomPkg/Drivers/FvUtilsDxe/FvDxe.inf",
    "ASN1X509Dxe": "QcomPkg/Drivers/ASN1X509Dxe/ASN1X509Dxe.inf",
    "SecRSADxe": "QcomPkg/Drivers/SecRSADxe/SecRSADxe.inf",
    "HSUART": "QcomPkg/Drivers/HSUartDxe/HSUartDxe.inf",
    "GlinkDxe": "QcomPkg/Drivers/GlinkDxe/GlinkDxe.inf",
    "QcomChargerDxeLA": "QcomPkg/Drivers/QcomChargerDxeLA/QcomChargerDxeLA.inf",
    "ChargerExDxe": "QcomPkg/Drivers/ChargerExDxe/ChargerExDxe.inf",
    "DisplayDxe": "QcomPkg/Drivers/DisplayDxe/DisplayDxe.inf",
    "ProjectInfoDxe": "QcomPkg/Drivers/ProjectInfoDxe/ProjectInfoDxe.inf",
    "RscDxe": "QcomPkg/Drivers/RscDxe/RscDxe.inf",
    "QcomBds": "QcomPkg/Drivers/QcomBds/QcomBds.inf",
    "MiTokenDxe": "QcomPkg/Drivers/MiTokenDxe/MiTokenDxe.inf",
    "ConfigWordsDxe": "QcomPkg/Drivers/ConfigWordsDxe/ConfigWordsDxe.inf",
    "FeatureEnablerDxe": "QcomPkg/Drivers/FeatureEnablerDxe/FeatureEnablerDxe.inf",
    "CPRDxe": "QcomPkg/Drivers/CPRDxe/CPRDxe.inf",
    "GpiDxe": "QcomPkg/Drivers/GpiDxe/GpiDxe.inf",
    "Smp2pDxe": "QcomPkg/Drivers/Smp2pDxe/Smp2pDxe.inf",
    "SSRDxe": "QcomPkg/Drivers/SSRDxe/SSRDxe.inf",
    "LimitsDxe": "QcomPkg/Drivers/LimitsDxe/LimitsDxe.inf",
}

OPEN_SOURCE_INF_MAP = {
    "d6a2cb7f-6a18-4e2f-b43b-9920a733700a": "MdeModulePkg/Core/Dxe/DxeMain.inf",
    "80cf7257-87ab-47f9-a3fe-d50b76d89541": "MdeModulePkg/Universal/PCD/Dxe/Pcd.inf",
    "d93ce3d8-a7eb-4730-8c8e-cc466a9ecc3c": "MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf",
    "6c2004ef-4e0e-4be4-b14c-340eb4aa5891": "MdeModulePkg/Universal/StatusCodeHandler/RuntimeDxe/StatusCodeHandlerRuntimeDxe.inf",
    "b601f8c4-43b7-4784-95b1-f4226cb40cee": "MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf",
    "b8d9777e-d72a-451f-9bdb-bafb52a68415": "ArmPkg/Drivers/CpuDxe/CpuDxe.inf",
    "de371f7c-dec4-4d21-adf1-593abcc15882": "ArmPkg/Drivers/ArmGicDxe/ArmGicDxe.inf",
    "4c6e0267-c77d-410d-8100-1495911a989d": "EmbeddedPkg/MetronomeDxe/MetronomeDxe.inf",
    "49ea041e-6752-42ca-b0b1-7344fe2546b7": "ArmPkg/Drivers/TimerDxe/TimerDxe.inf",
    "26e06c9c-53d0-0136-5d54-64f38de2fb59": "AndromedaPkg/Driver/RamPartitionDxe/RamPartitionDxe.inf",
    "cd3bafb6-50fb-4fe8-8e4e-ab74d2c1a600": "MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf",
    "907125c0-a5f1-11e3-a3fe-a3198b49350c": "MdeModulePkg/Universal/FvSimpleFileSystemDxe/FvSimpleFileSystemDxe.inf",
    "961578fe-b6b7-44c3-af35-6bc705cd2b1f": "FatPkg/EnhancedFatDxe/Fat.inf",
    "cbd2e4d5-7068-4ff5-b462-9822b4ad8d60": "MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf",
    "f099d67f-71ae-4c36-b2a3-dceb0eb2b7d8": "MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf",
    "b336f62d-4135-4a55-ae4e-4971bbf0885d": "EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf",
    "79e4a61c-ed73-4312-94fe-e3e7563362a9": "MdeModulePkg/Universal/PrintDxe/PrintDxe.inf",
    "9b680fce-ad6b-4f3a-b60b-f59899003443": "MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf",
    "42857f0a-13f2-4b21-8a23-53d3f714b840": "MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf",
    "348c4d62-bfbd-4882-9ece-c80bb1c4783b": "MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf",
    "6d33944a-ec75-4855-a54d-809c75241f6c": "MdeModulePkg/Universal/BdsDxe/BdsDxe.inf",
    "dcfd1e6d-788d-4ffc-8e1b-ca2f75651a92": "AndromedaPkg/Driver/SimpleFbDxe/SimpleFbDxe.inf",
    "51ccf399-4fdf-4e55-a45b-e123f84d456a": "MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf",
    "408edcec-cf6d-477c-a5a8-b4844e3de281": "MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf",
    "cccb0c28-4b24-11d5-9a5a-0090273fc14d": "MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf",
}


def align(v, a):
    return (v + a - 1) & ~(a - 1)


def guid_str(g):
    return str(uuid.UUID(bytes_le=bytes(g))).lower()


def decompress_guid_section(body):
    if len(body) < 20:
        return None
    g = guid_str(body[:16])
    doff, attr = struct.unpack_from("<HH", body, 16)
    # DataOffset is relative to the start of the section (including its 4-byte header).
    payload = body[doff - 4:] if doff >= 4 else body[doff:]
    if g == LZMA_GUID:
        try:
            return lzma.decompress(payload)
        except Exception:
            return None
    if g == TIANO_GUID:
        try:
            return gzip.decompress(payload)
        except Exception:
            return None
    return None


def parse_sections(buf, fv_collector, where="inner"):
    secs = []
    off = 0
    while off + 4 <= len(buf):
        sz = buf[off] | (buf[off + 1] << 8) | (buf[off + 2] << 16)
        stype = buf[off + 3]
        hdr = 4
        if sz == 0xFFFFFF:
            if off + 8 > len(buf):
                break
            sz = struct.unpack_from("<I", buf, off + 4)[0]
            hdr = 8
        if sz < hdr or off + sz > len(buf):
            break
        body = buf[off + hdr:off + sz]
        secs.append((stype, body))
        if stype == 0x02:
            dec = decompress_guid_section(body)
            if dec:
                parse_sections(dec, fv_collector, where + "-inner")
        elif stype == 0x17 and fv_collector is not None:
            fv_collector(body, where)
        off = align(off + sz, 4)
    return secs


def parse_fvs(buf, where="inner"):
    entries = []

    def collect(b, w):
        pos = 0
        while pos < len(b):
            idx = b.find(b"_FVH", pos)
            if idx < 0 or idx < 0x28:
                break
            fv_start = idx - 0x28
            fv_guid = guid_str(b[fv_start + 16:fv_start + 32])
            fv_len = struct.unpack_from("<Q", b, fv_start + 32)[0]
            hdr_len, _, ext_off = struct.unpack_from("<HHH", b, fv_start + 48)
            ffs_off = fv_start + hdr_len
            if ext_off:
                ext_sz = struct.unpack_from("<I", b, fv_start + ext_off + 16)[0]
                ffs_off = align(fv_start + ext_off + ext_sz, 8)
            fv_end = min(len(b), fv_start + fv_len)
            while ffs_off + 24 <= fv_end:
                hdr = b[ffs_off:ffs_off + 24]
                if hdr == b"\xff" * 24 or hdr == b"\x00" * 24:
                    ffs_off += 8
                    continue
                fguid = guid_str(hdr[:16])
                ftype = hdr[18]
                fattr = hdr[19]
                fsz = hdr[20] | (hdr[21] << 8) | (hdr[22] << 16)
                fhl = 24
                if fattr & 0x01:
                    fsz = struct.unpack_from("<Q", b, ffs_off + 24)[0]
                    fhl = 32
                if fsz < fhl or ffs_off + fsz > fv_end:
                    break
                if ftype != 0xF0:
                    body = b[ffs_off + fhl:ffs_off + fsz]
                    secs = [(0x19, body)] if ftype == 0x01 else parse_sections(body, collect, w)
                    ui = next((s[1].decode("utf-16le", "ignore").rstrip("\x00")
                               for s in secs if s[0] == 0x15), "")
                    entries.append({"where": w, "guid": fguid, "type": ftype,
                                    "size": fsz, "ui": ui, "sections": secs})
                ffs_off = align(ffs_off + fsz, 8)
            pos = fv_end

    collect(buf, where)
    return entries


def extract_uefi(img: Path, out_dir: Path):
    raw = img.read_bytes()
    if raw[:4] != b"\x7fELF":
        raise SystemExit("expected ELF uefi.img")
    e_phoff, = struct.unpack_from("<Q", raw, 32)
    e_phentsize, e_phnum = struct.unpack_from("<HH", raw, 54)
    loads = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from("<IIQQQQQQ", raw, off)
        if p_type == 1:
            loads.append((p_offset, p_filesz))
    fv_off, fv_len = loads[0]
    entries = parse_fvs(raw[fv_off:fv_off + fv_len], "outer")
    by_guid = {e["guid"]: e for e in entries}
    out_dir.mkdir(parents=True, exist_ok=True)
    bin_dir = out_dir / "Binaries"
    raw_dir = bin_dir / "RawFiles"
    raw_dir.mkdir(parents=True, exist_ok=True)
    dxe_dsc = ["[Components.common]"]
    dxe_inc = []
    guid_to_inf = {}
    extracted = []
    seen_inf = set()
    for e in entries:
        pe = next((b for st, b in e["sections"] if st == 0x10), None)
        if pe is None:
            continue
        ui = e["ui"] or e["guid"]
        if e["guid"] in OPEN_SOURCE_INF_MAP:
            continue
        if ui not in QCOM_INF_PATHS:
            continue
        rel_inf = QCOM_INF_PATHS[ui]
        if rel_inf in seen_inf:
            continue
        seen_inf.add(rel_inf)
        mod_dir = bin_dir / Path(rel_inf).parent
        mod_dir.mkdir(parents=True, exist_ok=True)
        base = Path(rel_inf).stem
        (mod_dir / f"{base}.efi").write_bytes(pe)
        depex = next((b for st, b in e["sections"] if st == 0x13), None)
        bin_entries = []
        if depex:
            (mod_dir / f"{base}.depex").write_bytes(depex)
            bin_entries.append(f"   DXE_DEPEX|{base}.depex|*")
        bin_entries.append(f"   PE32|{base}.efi|*")
        inf = (
            "[Defines]\n"
            "  INF_VERSION    = 0x0001001B\n"
            f"  BASE_NAME      = {base}\n"
            f"  FILE_GUID      = {e['guid'].upper()}\n"
            "  MODULE_TYPE    = DXE_DRIVER\n"
            "  VERSION_STRING = 1.0\n"
            "  ENTRY_POINT    = EfiEntry\n\n"
            "[Binaries.AARCH64]\n" + "\n".join(bin_entries) +
            "\n\n[Depex]\n  TRUE\n"
        )
        (mod_dir / f"{base}.inf").write_text(inf, encoding="utf-8", newline="\n")
        pkg_rel = "$(PACKAGE_NAME)/Device/$(TARGET_DEVICE)/Binaries/" + rel_inf
        dxe_dsc.append(f"  {pkg_rel}")
        dxe_inc.append(f"  INF {pkg_rel}")
        guid_to_inf[e["guid"]] = pkg_rel
        extracted.append(ui)
    raw_entries = []
    seen_raw = set()
    for e in entries:
        if e["type"] == 0x02 and e["ui"]:
            ui = e["ui"]
            if (e["guid"], ui) in seen_raw:
                continue
            raw_b = next((b for st, b in e["sections"] if st == 0x19), None)
            if raw_b is None:
                continue
            seen_raw.add((e["guid"], ui))
            (raw_dir / ui).write_bytes(raw_b)
            raw_entries.append((e["guid"].upper(), ui))
    for guid, ui in raw_entries:
        if ui == "uefiplat.cfg":
            continue
        dxe_inc.append(
            f"  FILE FREEFORM = {guid} {{\n"
            f"    SECTION UI = \"{ui}\"\n"
            f"    SECTION RAW = $(PACKAGE_NAME)/Device/$(TARGET_DEVICE)/Binaries/RawFiles/{ui}\n"
            f"  }}"
        )
    # APRIORI
    apr_ent = by_guid.get("fc510ee7-ffdc-11d4-bd41-0080c73c8881")
    apr_lines = ["APRIORI DXE {"]
    skipped = []
    if apr_ent:
        apr_raw = next(b for st, b in apr_ent["sections"] if st == 0x19)
        for i in range(0, len(apr_raw), 16):
            ag = guid_str(apr_raw[i:i + 16])
            if ag in OPEN_SOURCE_INF_MAP:
                apr_lines.append(f"  INF {OPEN_SOURCE_INF_MAP[ag]}")
            elif ag in guid_to_inf:
                apr_lines.append(f"  INF {guid_to_inf[ag]}")
            else:
                skipped.append(ag)
    apr_lines.append("}")
    if skipped:
        apr_lines.append("# Skipped unknown APRIORI GUIDs: " + ", ".join(skipped))
    (out_dir / "DXE.dsc.inc").write_text("\n".join(dxe_dsc) + "\n", encoding="utf-8", newline="\n")
    (out_dir / "DXE.inc").write_text("\n".join(dxe_inc) + "\n", encoding="utf-8", newline="\n")
    (out_dir / "APRIORI.inc").write_text("\n".join(apr_lines) + "\n", encoding="utf-8", newline="\n")
    print(f"extracted {len(extracted)} binary DXE drivers, {len(raw_entries)} raw files; skipped APRIORI {len(skipped)}")
    print("drivers:", ", ".join(extracted))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("uefi_img")
    ap.add_argument("--out", default="src_overlay/Platforms/HoujiPkg/Device/xiaomi-houji")
    args = ap.parse_args()
    extract_uefi(Path(args.uefi_img), Path(args.out))


if __name__ == "__main__":
    main()
