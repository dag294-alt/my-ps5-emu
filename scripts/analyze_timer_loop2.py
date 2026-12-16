#!/usr/bin/env python3
"""Timer-helper analysis v2 for Wolverine eboot.bin.orig.

v1 established: module offset == vaddr (min PT_LOAD vaddr is 0).
The call at 0x3f39186 is E8 -> 0x5f1ee80, the PLT stub for
sceKernelGetProcessTimeCounter (its only GOT ref). After the call:
  sub rax, r14 ; cmp rax, [0xbeae0fd] ; jle ...
so the helper compares elapsed ticks against a global limit.

v2 fixes the disassembly (v1's line filter matched the objdump file
header, and ELF-mode objdump prints no instructions for this file,
so everything here uses raw-binary objdump), and adds call-site
scans for the PLT stubs of GetProcessTimeCounter (0x5f1ee80),
GetProcessTimeCounterFrequency (0x5f1ee70) and ReadTsc (0x5f222f0).

Run on the Mac:
  python3 scripts/analyze_timer_loop2.py | tee /tmp/timer-loop2.txt
"""
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

EBOOT = Path("/Users/DAG294/ppsa03671-relink/eboot.bin.orig")

CALL_OFF = 0x3F39186
HELPER_ENTRY = 0x3F39130
PLT = {
    "GetProcessTimeCounter": 0x5F1EE80,
    "GetProcessTimeCounterFrequency": 0x5F1EE70,
    "ReadTsc": 0x5F222F0,
}
INSN_LINE = re.compile(r"^\s*[0-9a-f]+:\s+(?:[0-9a-f]{2} )+")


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
    base = min(s["vaddr"] for s in segs)
    assert base == 0, f"unexpected base 0x{base:x}"

    def file_off(vaddr):
        for s in segs:
            if s["vaddr"] <= vaddr < s["vaddr"] + s["filesz"]:
                return s["offset"] + (vaddr - s["vaddr"])
        return None

    def disasm(vaddr, length, label):
        print(f"\n===== {label}: 0x{vaddr:x}..0x{vaddr + length:x} =====")
        fo = file_off(vaddr)
        if fo is None:
            print("(address not file-backed)")
            return
        with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as tf:
            tf.write(data[fo:fo + length])
            tmp = tf.name
        cmd = ["objdump", "-D", "-b", "binary", "-m", "i386:x86-64",
               f"--adjust-vma=0x{vaddr:x}",
               f"--start-address=0x{vaddr:x}",
               f"--stop-address=0x{vaddr + length:x}", tmp]
        r = subprocess.run(cmd, capture_output=True, text=True)
        lines = [ln for ln in r.stdout.splitlines() if INSN_LINE.match(ln)]
        print("\n".join(lines) if lines
              else f"(no disassembly: {r.stderr[:200]})")

    def call_sites(target_va):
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
                if s["vaddr"] + i + 5 + rel == target_va:
                    sites.append(s["vaddr"] + i)
                start = i + 1
        return sites

    disasm(HELPER_ENTRY, 0x220, "timer helper (entry candidate)")

    for name, stub in PLT.items():
        sites = call_sites(stub)
        print(f"\n{name} PLT 0x{stub:x}: {len(sites)} direct call sites")
        for s in sites[:30]:
            print(f"  call at module 0x{s:x}")

    helper_sites = call_sites(HELPER_ENTRY)
    print(f"\nhelper 0x{HELPER_ENTRY:x}: {len(helper_sites)} direct call sites")
    for site in helper_sites:
        disasm(site - 0x80, 0x180, f"helper caller at 0x{site:x}")


if __name__ == "__main__":
    sys.exit(main())
