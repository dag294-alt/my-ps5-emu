#!/usr/bin/env python3
"""Analyze the Wolverine timer-helper polling loop in eboot.bin.orig.

Context: my-ps5-emu stalls deterministically at ~764k decoded blocks.
The main thread spins inside a small helper that calls
sceKernelGetProcessTimeCounter; the call instruction is at module
offset 0x3f39186 (return address 0x3f3918b). This script:

  1. Maps module offsets to ELF vaddrs/file offsets via PT_LOAD.
  2. Decodes the call at 0x3f39186 and checks its target against the
     GetProcessTimeCounter GOT slot (0x980aa30 from eboot-symbols.json).
  3. Finds the helper's entry (scan back for int3 padding / prologue).
  4. Disassembles the helper.
  5. Finds every direct call site of the helper in .text and
     disassembles around each one, so the caller's loop condition
     (the non-timer condition that never fires) can be read.
  6. Counts RIP-relative references to the GetProcessTimeCounter,
     GetProcessTimeCounterFrequency (0x980aa28) and ReadTsc
     (0x980c468) GOT slots across the whole binary.

Stdlib only. Uses objdump (LLVM, from Xcode CLT) for disassembly,
with a raw-binary fallback. Run on the Mac:

  python3 scripts/analyze_timer_loop.py | tee /tmp/timer-loop.txt
"""
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

EBOOT = Path("/Users/DAG294/ppsa03671-relink/eboot.bin.orig")
SYMBOLS = Path("/Users/DAG294/ppsa03671-relink/eboot-symbols.json")

CALL_OFF = 0x3F39186          # module offset of the timer call insn
GOT_TIMER = 0x980AA30         # sceKernelGetProcessTimeCounter slot
GOT_FREQ = 0x980AA28          # sceKernelGetProcessTimeCounterFrequency
GOT_TSC = 0x980C468           # sceKernelReadTsc


def load_segments(data):
    assert data[:4] == b"\x7fELF", "not an ELF"
    e_phoff = struct.unpack_from("<Q", data, 0x20)[0]
    e_phentsize = struct.unpack_from("<H", data, 0x36)[0]
    e_phnum = struct.unpack_from("<H", data, 0x38)[0]
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags = struct.unpack_from("<II", data, off)
        p_offset, p_vaddr, _p_paddr, p_filesz, _p_memsz = struct.unpack_from(
            "<QQQQQ", data, off + 8)
        if p_type == 1:  # PT_LOAD
            segs.append(dict(offset=p_offset, vaddr=p_vaddr,
                             filesz=p_filesz, flags=p_flags))
    return segs


def main():
    data = EBOOT.read_bytes()
    print(f"eboot size = {len(data)} (0x{len(data):x})")
    segs = load_segments(data)
    base = min(s["vaddr"] for s in segs)
    print(f"PT_LOAD segments: {len(segs)}, min vaddr = 0x{base:x}")
    for s in segs:
        print(f"  off=0x{s['offset']:x} vaddr=0x{s['vaddr']:x} "
              f"filesz=0x{s['filesz']:x} flags={s['flags']}")

    def vaddr_of(mod_off):
        return base + mod_off

    def file_off(vaddr):
        for s in segs:
            if s["vaddr"] <= vaddr < s["vaddr"] + s["filesz"]:
                return s["offset"] + (vaddr - s["vaddr"])
        return None

    for name, got in (("timer", GOT_TIMER), ("freq", GOT_FREQ), ("tsc", GOT_TSC)):
        print(f"GOT {name} 0x{got:x} -> file off {file_off(got)}")

    call_va = vaddr_of(CALL_OFF)
    call_fo = file_off(call_va)
    print(f"\ntimer call: module 0x{CALL_OFF:x} -> vaddr 0x{call_va:x} "
          f"file off 0x{call_fo:x}")
    raw = data[call_fo:call_fo + 16]
    print("bytes:", raw.hex(" "))
    if raw[0] == 0xE8:
        rel = struct.unpack_from("<i", raw, 1)[0]
        target = call_va + 5 + rel
        print(f"  E8 direct call -> vaddr 0x{target:x} "
              f"(module 0x{target - base:x})")
    elif raw[0] == 0xFF and raw[1] == 0x15:
        rel = struct.unpack_from("<i", raw, 2)[0]
        slot = call_va + 6 + rel
        print(f"  FF15 indirect call via GOT slot 0x{slot:x} "
              f"(timer slot is 0x{GOT_TIMER:x}: {'MATCH' if slot == GOT_TIMER else 'no'})")
    else:
        print("  unexpected opcode at the reported call site; "
              "the vaddr mapping may be off")

    start_fo = file_off(vaddr_of(CALL_OFF - 0x2000))
    region = data[start_fo:call_fo]
    entry_off = None
    for i in range(len(region) - 4, 0, -1):
        if region[i] == 0xCC and region[i - 1] == 0xCC:
            j = i
            while j < len(region) and region[j] == 0xCC:
                j += 1
            entry_off = CALL_OFF - 0x2000 + j
            break
    if entry_off is None:
        entry_off = CALL_OFF - 0x100
        print("no int3 boundary found; using call-0x100 as helper start guess")
    else:
        print(f"helper entry candidate: module 0x{entry_off:x} "
              f"(vaddr 0x{vaddr_of(entry_off):x})")

    def disasm(vaddr, length, label):
        lo, hi = vaddr, vaddr + length
        print(f"\n===== {label}: 0x{lo:x}..0x{hi:x} =====")
        cmd = ["objdump", "-d", f"--start-address=0x{lo:x}",
               f"--stop-address=0x{hi:x}", str(EBOOT)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        out = [ln for ln in r.stdout.splitlines() if ":\t" in ln]
        if out:
            print("\n".join(out))
            return
        fo = file_off(lo)
        with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as tf:
            tf.write(data[fo:fo + length])
            tmp = tf.name
        cmd = ["objdump", "-D", "-b", "binary", "-m", "i386:x86-64",
               f"--adjust-vma=0x{lo:x}",
               f"--start-address=0x{lo:x}", f"--stop-address=0x{hi:x}", tmp]
        r = subprocess.run(cmd, capture_output=True, text=True)
        print(r.stdout if r.stdout else f"(objdump failed: {r.stderr[:300]})")

    disasm(vaddr_of(entry_off), (CALL_OFF - entry_off) + 0x180,
           "timer helper")

    entry_va = vaddr_of(entry_off)
    sites = []
    for s in segs:
        if not (s["flags"] & 1):
            continue
        blob = data[s["offset"]:s["offset"] + s["filesz"]]
        for i in range(len(blob) - 5):
            if blob[i] == 0xE8:
                rel = struct.unpack_from("<i", blob, i + 1)[0]
                if s["vaddr"] + i + 5 + rel == entry_va:
                    sites.append(s["vaddr"] + i)
    print(f"\ndirect call sites of helper: {len(sites)}")
    for site in sites[:12]:
        disasm(site - 0x60, 0x140, f"caller at vaddr 0x{site:x} "
                                   f"(module 0x{site - base:x})")

    for name, got in (("GetProcessTimeCounter", GOT_TIMER),
                      ("GetProcessTimeCounterFrequency", GOT_FREQ),
                      ("ReadTsc", GOT_TSC)):
        refs = 0
        examples = []
        for s in segs:
            if not (s["flags"] & 1):
                continue
            blob = data[s["offset"]:s["offset"] + s["filesz"]]
            for i in range(len(blob) - 7):
                if blob[i] in (0xFF, 0x48, 0x4C):
                    if blob[i] == 0xFF and blob[i + 1] in (0x15, 0x25):
                        disp_at, insn_len = i + 2, 6
                    elif blob[i] in (0x48, 0x4C) and blob[i + 1] == 0x8B:
                        disp_at, insn_len = i + 3, 7
                    else:
                        continue
                    rel = struct.unpack_from("<i", blob, disp_at)[0]
                    if s["vaddr"] + i + insn_len + rel == got:
                        refs += 1
                        if len(examples) < 5:
                            examples.append(s["vaddr"] + i - base)
        print(f"{name}: {refs} rip-relative refs, "
              f"example module offsets: {[hex(e) for e in examples]}")

    if SYMBOLS.exists():
        syms = json.loads(SYMBOLS.read_text())
        print(f"\neboot-symbols.json imports: {len(syms.get('imports', []))}")


if __name__ == "__main__":
    sys.exit(main())
