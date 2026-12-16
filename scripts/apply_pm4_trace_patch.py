#!/usr/bin/env python3
"""Add PS5_TRACE_PM4 desync logging to pm4_parser.cpp.

parse_pm4_stream currently fails silently and the caller drops the
whole DCB (the [metal-err] Pm4ParseFailed lines). With
PS5_TRACE_PM4=1, the two failure returns log the cursor offset and
the offending dword first. Behavior is unchanged on/off.
Deterministic string replacement, safe to re-run.

Run on the Mac:
  python3 scripts/apply_pm4_trace_patch.py
"""
import sys
from pathlib import Path

TARGET = Path("/Users/DAG294/my-ps5-emu/src/gpu_metal/src/pm4_parser.cpp")
PAIRS = [
    ('#include <cstring>\n#include <vector>\n', '#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n#include <vector>\n'),
    ('    const std::uint8_t type = static_cast<std::uint8_t>((header >> 30U) & 0x3U);\n    if (type != 3U) {\n      return std::unexpected(Pm4Error::UnsupportedPacketType);\n    }\n\n    const std::size_t payload_dwords = static_cast<std::size_t>(((header >> 16U) & 0x3FFFU) + 1U);\n    const std::uint8_t opcode = static_cast<std::uint8_t>((header >> 8U) & 0xFFU);\n\n    if (cursor + 1U + payload_dwords > dwords.size()) {\n      return std::unexpected(Pm4Error::TruncatedPacket);\n    }\n', '    const std::uint8_t type = static_cast<std::uint8_t>((header >> 30U) & 0x3U);\n    // PS5_TRACE_PM4: when a stream fails to parse, the caller drops the\n    // whole DCB. Log where the walk desynced (cursor + offending dword)\n    // so the bad packet can be identified from a run log.\n    static const bool trace_pm4 = std::getenv("PS5_TRACE_PM4") != nullptr;\n    if (type != 3U) {\n      if (trace_pm4) {\n        std::fprintf(stderr,\n                     "[pm4] parse fail UnsupportedPacketType at dw=%zu "\n                     "header=%#010x stream_dwords=%zu\\n",\n                     cursor, header, dwords.size());\n      }\n      return std::unexpected(Pm4Error::UnsupportedPacketType);\n    }\n\n    const std::size_t payload_dwords = static_cast<std::size_t>(((header >> 16U) & 0x3FFFU) + 1U);\n    const std::uint8_t opcode = static_cast<std::uint8_t>((header >> 8U) & 0xFFU);\n\n    if (cursor + 1U + payload_dwords > dwords.size()) {\n      if (trace_pm4) {\n        std::fprintf(stderr,\n                     "[pm4] parse fail TruncatedPacket at dw=%zu "\n                     "header=%#010x claims %zu payload dwords, stream_dwords=%zu\\n",\n                     cursor, header, payload_dwords, dwords.size());\n      }\n      return std::unexpected(Pm4Error::TruncatedPacket);\n    }\n'),
]


def main():
    text = TARGET.read_text()
    if "PS5_TRACE_PM4" in text:
        print("already applied: PS5_TRACE_PM4 present, no change")
        return 0
    for old, _new in PAIRS:
        n = text.count(old)
        if n != 1:
            print(f"ABORT: a block was found {n} times (expected 1); file untouched")
            return 1
    for old, new in PAIRS:
        text = text.replace(old, new)
    TARGET.write_text(text)
    check = TARGET.read_text()
    assert "PS5_TRACE_PM4" in check and "[pm4] parse fail" in check
    print(f"applied: {TARGET} now {len(check)} bytes, trace markers present")
    return 0


if __name__ == "__main__":
    sys.exit(main())
