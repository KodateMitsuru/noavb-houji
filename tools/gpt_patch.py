#!/usr/bin/env python3
"""GPT parser/patcher for houji LUN4 (4K sectors) GPT main/backup images."""
import argparse
import struct
import uuid
import zlib
from pathlib import Path

HDR_FMT = "<8sIIIIQQQQ16sQIII"
HDR_SIZE = 92
ENTRY_FMT = "<16s16sQQQ72s"
ENTRY_SIZE_DEFAULT = 128


class GPT:
    def __init__(self, data: bytes, path: str):
        self.path = path
        self.data = bytearray(data)
        off = self.data.find(b"EFI PART")
        if off < 0:
            raise SystemExit(f"{path}: no EFI PART")
        self.header_off = off
        (self.signature, self.revision, self.header_size, self.header_crc,
         self.reserved, self.current_lba, self.backup_lba, self.first_usable,
         self.last_usable, self.disk_guid, self.entry_lba, self.num_entries,
         self.entry_size, self.entries_crc) = struct.unpack_from(HDR_FMT, self.data, off)
        if self.header_size < HDR_SIZE or self.header_size > 512:
            raise SystemExit(f"{path}: bad GPT header size {self.header_size}")
        # Infer sector size from layout (main header at LBA1, backup header at LBA4 in 5-sector dump)
        if off in (0x1000, 0x4000):
            self.sector_size = 4096
        elif off in (0x200, 0x800):
            self.sector_size = 512
        else:
            self.sector_size = 4096 if off >= 0x1000 else 512
        total_entries = self.num_entries * self.entry_size
        candidates = []
        for cand in (self.entry_lba * self.sector_size, 0, off - total_entries):
            if 0 <= cand <= len(self.data) - total_entries and cand not in candidates:
                candidates.append(cand)
        # Also scan aligned offsets
        for cand in range(0, max(0, len(self.data) - total_entries) + 1, 512):
            if cand not in candidates:
                candidates.append(cand)
        self.entries_off = None
        for cand in candidates:
            arr = self.data[cand:cand + total_entries]
            if (zlib.crc32(arr) & 0xFFFFFFFF) == self.entries_crc:
                self.entries_off = cand
                break
        if self.entries_off is None:
            raise SystemExit(f"{path}: could not locate GPT entries matching CRC 0x{self.entries_crc:08x}")
        self.entries = []
        for i in range(self.num_entries):
            eoff = self.entries_off + i * self.entry_size
            tguid, uguid, first, last, attrs, name = struct.unpack_from(ENTRY_FMT, self.data, eoff)
            self.entries.append({
                "index": i, "type_guid": tguid, "unique_guid": uguid,
                "first_lba": first, "last_lba": last, "attrs": attrs,
                "name": name.decode("utf-16le", "replace").split("\x00", 1)[0],
            })

    def used(self, e):
        return e["type_guid"] != b"\x00" * 16 and e["last_lba"] >= e["first_lba"]

    def find(self, name):
        for e in self.entries:
            if e["name"] == name:
                return e
        raise SystemExit(f"partition not found: {name}")

    def set_entry(self, idx, e):
        eoff = self.entries_off + idx * self.entry_size
        name = e["name"].encode("utf-16le")[:72].ljust(72, b"\x00")
        struct.pack_into(ENTRY_FMT, self.data, eoff, e["type_guid"], e["unique_guid"],
                         e["first_lba"], e["last_lba"], e["attrs"], name)

    def rename(self, old, new):
        e = self.find(old)
        if len(new.encode("utf-16le")) > 72:
            raise SystemExit("name too long")
        e["name"] = new
        self.set_entry(e["index"], e)

    def remove(self, name):
        e = self.find(name)
        zero = {"index": e["index"], "type_guid": b"\x00" * 16, "unique_guid": b"\x00" * 16,
                "first_lba": 0, "last_lba": 0, "attrs": 0, "name": ""}
        self.set_entry(e["index"], zero)
        self.entries[e["index"]] = zero

    def add(self, name, size_bytes, type_from="vbmeta_b", first_lba=None, last_lba=None):
        if len(name.encode("utf-16le")) > 72:
            raise SystemExit("name too long")
        if any(e["name"] == name and self.used(e) for e in self.entries):
            raise SystemExit(f"partition already exists: {name}")
        free_slot = next((e["index"] for e in self.entries if not self.used(e)), None)
        if free_slot is None:
            raise SystemExit("no free GPT entry slot")
        sectors = (size_bytes + self.sector_size - 1) // self.sector_size
        if first_lba is not None and last_lba is not None:
            start, end = first_lba, last_lba
            if end - start + 1 < sectors:
                raise SystemExit("explicit range too small")
        else:
            # Find first free gap large enough, aligned to 1 MiB if possible
            ranges = sorted((e["first_lba"], e["last_lba"]) for e in self.entries if self.used(e))
            cursor = self.first_usable
            start = None
            for lo, hi in ranges + [(self.last_usable + 1, self.last_usable + 1)]:
                if lo > cursor:
                    gap_end = min(hi - 1, self.last_usable)
                    if gap_end - cursor + 1 >= sectors:
                        start = cursor
                        end = cursor + sectors - 1
                        break
                cursor = max(cursor, hi + 1)
            if start is None:
                raise SystemExit("no free space large enough")
        type_guid = self.find(type_from)["type_guid"]
        unique_guid = uuid.uuid4().bytes_le
        e = {"index": free_slot, "type_guid": type_guid, "unique_guid": unique_guid,
             "first_lba": start, "last_lba": end, "attrs": 0, "name": name}
        self.set_entry(free_slot, e)
        self.entries[free_slot] = e
        return e

    def update_crcs(self):
        total_entries = self.num_entries * self.entry_size
        arr = bytes(self.data[self.entries_off:self.entries_off + total_entries])
        self.entries_crc = zlib.crc32(arr) & 0xFFFFFFFF
        struct.pack_into("<I", self.data, self.header_off + 88, self.entries_crc)
        # zero header CRC field, compute over header_size bytes
        struct.pack_into("<I", self.data, self.header_off + 16, 0)
        hdr = bytes(self.data[self.header_off:self.header_off + self.header_size])
        self.header_crc = zlib.crc32(hdr) & 0xFFFFFFFF
        struct.pack_into("<I", self.data, self.header_off + 16, self.header_crc)

    def verify(self):
        total_entries = self.num_entries * self.entry_size
        arr = bytes(self.data[self.entries_off:self.entries_off + total_entries])
        ok_entries = (zlib.crc32(arr) & 0xFFFFFFFF) == self.entries_crc
        saved = struct.unpack_from("<I", self.data, self.header_off + 16)[0]
        struct.pack_into("<I", self.data, self.header_off + 16, 0)
        hdr = bytes(self.data[self.header_off:self.header_off + self.header_size])
        calc = zlib.crc32(hdr) & 0xFFFFFFFF
        struct.pack_into("<I", self.data, self.header_off + 16, saved)
        return ok_entries, calc == saved


def cmd_list(args):
    g = GPT(Path(args.file).read_bytes(), args.file)
    print(f"# {args.file} sector={g.sector_size} entries_off={g.entries_off:#x} entries={g.num_entries} entry_size={g.entry_size}")
    for e in g.entries:
        if g.used(e):
            size = (e["last_lba"] - e["first_lba"] + 1) * g.sector_size
            print(f"{e['index']:3d} {e['name']:24s} lba={e['first_lba']:8d}..{e['last_lba']:8d} size={size:#x} type={uuid.UUID(bytes_le=e['type_guid'])}")


def cmd_verify(args):
    for path in args.files:
        g = GPT(Path(path).read_bytes(), path)
        ok_e, ok_h = g.verify()
        print(f"{path}: entries_crc={'OK' if ok_e else 'BAD'} header_crc={'OK' if ok_h else 'BAD'}")


def cmd_patch(args):
    main = GPT(Path(args.main).read_bytes(), args.main)
    backup = GPT(Path(args.backup).read_bytes(), args.backup)
    actions = []
    for spec in args.rename or []:
        old, new = spec.split("=", 1)
        actions.append(("rename", old, new))
    for name in args.remove or []:
        actions.append(("remove", name, None))
    for spec in args.add or []:
        # name:size[:type_from]
        parts = spec.split(":")
        name = parts[0]
        size = int(parts[1], 0)
        type_from = parts[2] if len(parts) > 2 else "vbmeta_b"
        actions.append(("add", name, (size, type_from)))
    for g in (main, backup):
        for act, a, b in actions:
            if act == "rename":
                g.rename(a, b)
            elif act == "remove":
                g.remove(a)
            elif act == "add":
                g.add(a, b[0], b[1])
        g.update_crcs()
    Path(args.out_main).write_bytes(main.data)
    Path(args.out_backup).write_bytes(backup.data)
    print(f"wrote {args.out_main} and {args.out_backup}")
    for path in (args.out_main, args.out_backup):
        g = GPT(Path(path).read_bytes(), path)
        ok_e, ok_h = g.verify()
        print(f"{path}: entries_crc={'OK' if ok_e else 'BAD'} header_crc={'OK' if ok_h else 'BAD'}")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("list"); p.add_argument("file"); p.set_defaults(func=cmd_list)
    p = sub.add_parser("verify"); p.add_argument("files", nargs="+"); p.set_defaults(func=cmd_verify)
    p = sub.add_parser("patch")
    p.add_argument("main"); p.add_argument("backup")
    p.add_argument("--out-main", required=True); p.add_argument("--out-backup", required=True)
    p.add_argument("--rename", action="append", metavar="OLD=NEW")
    p.add_argument("--remove", action="append")
    p.add_argument("--add", action="append", metavar="NAME:SIZE[:TYPE_FROM]")
    p.set_defaults(func=cmd_patch)
    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
