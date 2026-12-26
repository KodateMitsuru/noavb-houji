#!/usr/bin/env python3
"""Give the Houji LKM a fixed-length vermagic placeholder for runtime patching."""
import os
import struct
import subprocess
import sys
from pathlib import Path

def main():
    if len(sys.argv) != 2:
        print("usage: patch_module_vermagic.py <module.ko>", file=sys.stderr)
        return 2
    ko = Path(sys.argv[1])
    data = bytearray(ko.read_bytes())
    if data[:4] != b"\x7fELF" or data[4] != 2:
        print("not ELF64", file=sys.stderr)
        return 1
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize = struct.unpack_from("<H", data, 58)[0]
    e_shnum = struct.unpack_from("<H", data, 60)[0]
    e_shstrndx = struct.unpack_from("<H", data, 62)[0]
    str_off = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 24)[0]
    str_size = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 32)[0]
    shstr = bytes(data[str_off:str_off + str_size])
    target = None
    for i in range(e_shnum):
        sh = e_shoff + i * e_shentsize
        name_off = struct.unpack_from("<I", data, sh)[0]
        end = shstr.find(b"\0", name_off)
        name = shstr[name_off:end]
        if name == b".modinfo":
            off = struct.unpack_from("<Q", data, sh + 24)[0]
            size = struct.unpack_from("<Q", data, sh + 32)[0]
            target = (off, size)
            break
    if target is None:
        print(".modinfo not found", file=sys.stderr)
        return 1
    off, size = target
    sec = bytes(data[off:off + size])
    pos = sec.find(b"vermagic=")
    if pos < 0:
        print("vermagic not found", file=sys.stderr)
        return 1
    end = sec.find(b"\0", pos)
    if end < 0:
        print("unterminated vermagic", file=sys.stderr)
        return 1
    placeholder = b"vermagic=" + b"V" * 255 + b"\0"
    new_sec = sec[:pos] + placeholder + sec[end + 1:]
    tmp_dir = ko.parent
    sec_path = tmp_dir / (ko.name + ".modinfo")
    out_path = tmp_dir / (ko.name + ".patched")
    sec_path.write_bytes(new_sec)
    env = os.environ.copy()
    objcopy = env.get("LLVM_OBJCOPY", "/opt/ddk/clang/clang-r487747c/bin/llvm-objcopy")
    subprocess.run([objcopy, "--update-section", ".modinfo=" + str(sec_path), str(ko), str(out_path)], check=True)
    out = out_path.read_bytes()
    # Verify the placeholder exists and file is still ELF64.
    if b"vermagic=" + b"V" * 255 + b"\0" not in out:
        print("vermagic placeholder verification failed", file=sys.stderr)
        return 1
    ko.write_bytes(out)
    out_path.unlink()
    sec_path.unlink()
    print(f"vermagic placeholder written to {ko}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
