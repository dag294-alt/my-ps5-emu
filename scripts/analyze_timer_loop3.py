#!/usr/bin/env python3
"""Timer-helper analysis v3: hex dumps only, no external tools.

Xcode's objdump rejects -b binary, so v3 dumps raw bytes with
vaddr tags; the disassembly happens off-device with Capstone.

Dumps:
  - PLT stubs for GetProcessTimeCounterFrequency (0x5f1ee70),
    GetProcessTimeCounter (0x5f1ee80), ReadTsc (0x5f222f0)
  - helper region 0x3f38f80..0x3f39350 (covers the 0x3f3901b call
    site, entry candidate 0x3f39130, timer call at 0x3f39186)
  - every direct caller window of the helper: site-0x80..site+0x100
  - for each caller site, any calls to the three PLT stubs within
    +/- 0x400 bytes (does the caller also query the frequency?)

Run on the Mac:
  python3 scripts/analyze_timer_loop3.py | tee /tmp/timer-loop3.txt
"""
import struct
import sys
from pathlib import Path

EBOOT = Path("/Users/DAG294/ppsa03671-relink/eboot.bin.orig")
HELPER_ENTRY = 0x3F39130
PLT = {
    "freq": 0x5F1EE70,
    "timer": 0x5F1EE80,
    "tsc": 0x5F222F0,
}


def load_segments(data):
    e_phoff = struct.unpack_from("<Q", data, 0x20)[0]
    e_phentsize = struct.unpack_from("<H", data, 0x36)[0]
    e_phnum = struct.unpack_from("<H", data, 0x38)[0]
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags = struct.unpack_from("<II", data, off)
        p_offset, p_vaddr, _pp, p_filesz, _pm = struct.unpack_from(
            "<QQQQQ", data, off + 8)
        if p_type == 1:
            segs.append(dict(offset=p_offset, vaddr=p_vaddr,
                             filesz=p_filesz, flags=p_flags))
    return segs


def main():
    data = EBOOT.read_bytes()
    segs = load_segments(data)

    def file_off(vaddr):
        for s in segs:
            if s["vaddr"] <= vaddr < s["vaddr"] + s["filesz"]:
                return s["offset"] + (vaddr - s["vaddr"])
        return None

    def dump(vaddr, length, label):
        print(f"\n===== {label}: 0x{vaddr:x}..0x{vaddr + length:x} =====")
        fo = file_off(vaddr)
        if fo is None:
            print("(not file-backed)")
            return
        blob = data[fo:fo + length]
        for i in range(0, len(blob), 16):
            chunk = blob[i:i + 16]
            print(f"0x{vaddr + i:x}: " + " ".join(f"{b:02x}" for b in chunk))

    def call_sites(target_va, lo=0, hi=1 << 64):
        sites = []
        for s in segs:
            if not (s["flags"] & 1):
                continue
            blob = data[s["offset"]:s["offset"] + s["filesz"]]
            start = 0
            while True:
                i = blob.find(b"\xe8", start)
                if i < 0 or i + 5 > len(blob):
                    break
                rel = struct.unpack_from("<i", blob, i + 1)[0]
                site = s["vaddr"] + i
                if site + 5 + rel == target_va and lo <= site < hi:
                    sites.append(site)
                start = i + 1
        return sites

    dump(PLT["freq"], 0x20, "PLT freq + timer stubs")
    dump(PLT["tsc"], 0x10, "PLT ReadTsc stub")
    dump(0x3F38F80, 0x3D0, "helper region")

    sites = call_sites(HELPER_ENTRY)
    print(f"\nhelper call sites: {len(sites)}")
    for site in sites:
        near = []
        for name, stub in PLT.items():
            for s2 in call_sites(stub, site - 0x400, site + 0x400):
                near.append(f"{name}@0x{s2:x}")
        print(f"site 0x{site:x}: plt calls within +/-0x400: "
              f"{', '.join(near) if near else 'none'}")
        dump(site - 0x80, 0x180, f"caller window for site 0x{site:x}")


if __name__ == "__main__":
    sys.exit(main())
