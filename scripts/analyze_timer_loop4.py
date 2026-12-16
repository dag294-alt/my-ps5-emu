#!/usr/bin/env python3
"""Timer analysis v4: name the remaining pieces.

Dumps:
  - PLT stub bytes for the wait/init functions used by the frame
    manager loop and the helper init path, with their GOT targets
    resolved to import names via eboot-symbols.json
  - the name string the stalled loop passes to the helper
    (0x75b5a5a), the helper's format string (0x7474588) and its
    default name (0x7472942)
  - the double constants in the helper's limit math
    (0x78334d8, 0x7833750, 0x7835028)

Run on the Mac:
  python3 scripts/analyze_timer_loop4.py | tee /tmp/timer-loop4.txt
"""
import json
import struct
import sys
from pathlib import Path

EBOOT = Path("/Users/DAG294/ppsa03671-relink/eboot.bin.orig")
SYMS = Path("/Users/DAG294/ppsa03671-relink/eboot-symbols.json")

STUBS = [0x5F1EDF0, 0x5F1EE00, 0x5F1F8B0, 0x5F1F8F0, 0x5F1F920, 0x5F21C80]
STRINGS = [(0x75B5A5A, 96, "loop name arg"),
           (0x7474588, 128, "helper format string"),
           (0x7472942, 64, "helper default name")]
DOUBLES = [0x78334D8, 0x7833750, 0x7835028]


def load_segments(data):
    e_phoff = struct.unpack_from("<Q", data, 0x20)[0]
    e_phentsize = struct.unpack_from("<H", data, 0x36)[0]
    e_phnum = struct.unpack_from("<H", data, 0x38)[0]
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, _f = struct.unpack_from("<II", data, off)
        p_offset, p_vaddr, _pp, p_filesz, _pm = struct.unpack_from(
            "<QQQQQ", data, off + 8)
        if p_type == 1:
            segs.append((p_offset, p_vaddr, p_filesz))
    return segs


def main():
    data = EBOOT.read_bytes()
    segs = load_segments(data)
    names = {}
    for e in json.loads(SYMS.read_text())["imports"]:
        names.setdefault(e["address"], e["name"])

    def off(vaddr):
        for o, v, sz in segs:
            if v <= vaddr < v + sz:
                return o + (vaddr - v)
        return None

    for stub in STUBS:
        fo = off(stub)
        blob = data[fo:fo + 16]
        got = None
        if blob[:2] == b"\xff\x25":
            disp = struct.unpack_from("<i", blob, 2)[0]
            got = stub + 6 + disp
        print(f"stub 0x{stub:x}: {' '.join(f'{b:02x}' for b in blob)}")
        if got is not None:
            print(f"  GOT 0x{got:x} -> {names.get(got, '(unknown)')}")

    for va, ln, label in STRINGS:
        fo = off(va)
        blob = data[fo:fo + ln] if fo is not None else b""
        text = blob.split(b"\x00")[0]
        print(f"string {label} @0x{va:x}: {text!r}")

    for va in DOUBLES:
        fo = off(va)
        val = struct.unpack_from("<d", data, fo)[0]
        print(f"double @0x{va:x} = {val!r}")


if __name__ == "__main__":
    sys.exit(main())
