#!/usr/bin/env python3
"""Minimal USB Fastboot client that supports DATA<hexlen> upload for oem commands
(such as Xiaomi abl_307's `oem uefilog <name>`, `oem lkmsg`, `oem lpmsg`)."""
import argparse
import sys
from pathlib import Path

import usb.core
import usb.util


def find_fastboot_dev():
    dev = usb.core.find(idVendor=0x18D1, idProduct=0xD00D)
    if dev is None:
        raise RuntimeError("No Fastboot device (18d1:d00d) found")
    cfg = dev.get_active_configuration()
    intf = None
    for i in cfg:
        if i.bInterfaceClass == 0xFF and i.bInterfaceSubClass == 0x42 and i.bInterfaceProtocol == 0x03:
            intf = i
            break
    if intf is None:
        intf = cfg[(0, 0)]
    ep_out = usb.util.find_descriptor(
        intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT
    )
    ep_in = usb.util.find_descriptor(
        intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN
    )
    if ep_out is None or ep_in is None:
        raise RuntimeError("Fastboot bulk endpoints not found")
    return dev, ep_out, ep_in


def run_oem(cmd: str, out_path: Path | None, timeout_ms: int = 5000, drain: bool = False) -> int:
    dev, ep_out, ep_in = find_fastboot_dev()
    if drain:
        drained = 0
        while True:
            try:
                chunk = bytes(ep_in.read(65536, timeout=500))
                if not chunk:
                    break
                drained += len(chunk)
                if drained <= 65536 and out_path is not None and cmd == "drain":
                    out_path.parent.mkdir(parents=True, exist_ok=True)
                    with open(out_path, "ab") as f:
                        f.write(chunk)
            except usb.core.USBTimeoutError:
                break
        print(f"[DRAINED] {drained} bytes")
        if cmd == "drain":
            return 0
    ep_out.write(cmd.encode("ascii"), timeout=timeout_ms)
    data = bytearray()
    while True:
        pkt = bytes(ep_in.read(512, timeout=timeout_ms))
        tag = pkt[:4]
        rest = pkt[4:]
        if tag == b"INFO":
            print(f"[INFO] {rest.split(b'\\x00', 1)[0].decode('utf-8', errors='replace')}")
        elif tag == b"OKAY":
            print(f"[OKAY] {rest.split(b'\\x00', 1)[0].decode('utf-8', errors='replace')}")
            break
        elif tag == b"FAIL":
            print(f"[FAIL] {rest.split(b'\\x00', 1)[0].decode('utf-8', errors='replace')}")
            return 1
        elif tag == b"DATA":
            expected = int(rest[:8].decode("ascii"), 16)
            print(f"[DATA] expecting {expected} bytes (0x{expected:x})")
            while len(data) < expected:
                chunk_sz = min(65536, expected - len(data))
                chunk = bytes(ep_in.read(chunk_sz, timeout=timeout_ms))
                if not chunk:
                    break
                data.extend(chunk)
            print(f"[DATA] received {len(data)} bytes")
            if out_path is not None:
                out_path.parent.mkdir(parents=True, exist_ok=True)
                out_path.write_bytes(data)
                print(f"[SAVED] {out_path}")
        else:
            print(f"[RAW] {pkt!r}")
            break
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", help="Fastboot command, e.g. 'oem uefilog UefiLog0.txt'")
    ap.add_argument("-o", "--out", type=Path, default=None, help="Output file for DATA payload")
    ap.add_argument("--timeout", type=int, default=5000)
    ap.add_argument("--drain", action="store_true", help="Drain pending IN data first")
    args = ap.parse_args()
    return run_oem(args.cmd, args.out, args.timeout, args.drain)


if __name__ == "__main__":
    sys.exit(main())
