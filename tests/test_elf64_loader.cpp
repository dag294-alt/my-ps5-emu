#include "ps5/loader/elf64.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

namespace {

template <typename T>
void write_le(std::vector<std::uint8_t>& buf, std::size_t offset, T value) noexcept {
  std::memcpy(buf.data() + offset, &value, sizeof(T));
}

std::vector<std::uint8_t> build_synthetic_elf64_with_dynamic() {
  // Layout:
  // 0x000..0x03F : Elf64_Ehdr (64)
  // 0x040..0x0E7 : 3 * Elf64_Phdr (168) -> PT_LOAD[0], PT_LOAD[1], PT_DYNAMIC
  // 0x100..0x15F : PT_DYNAMIC table (6 * 16 = 96 bytes)
  // 0x180..0x1AF : Elf64_Sym[2] (48 bytes)
  // 0x1C0..0x21F : .dynstr (96 bytes)
  std::vector<std::uint8_t> buf(0x240, 0);

  buf[0] = 0x7F;
  buf[1] = 'E';
  buf[2] = 'L';
  buf[3] = 'F';
  buf[4] = 2;  // ELFCLASS64
  buf[5] = 1;  // ELFDATA2LSB
  buf[6] = 1;

  write_le<std::uint16_t>(buf, 16, 3);  // ET_DYN
  write_le<std::uint16_t>(buf, 18, ps5::loader::kElfMachineX86_64);
  write_le<std::uint32_t>(buf, 20, 1);
  write_le<std::uint64_t>(buf, 24, 0x0000000000401000ULL);
  write_le<std::uint64_t>(buf, 32, 64);
  write_le<std::uint16_t>(buf, 52, 64);
  write_le<std::uint16_t>(buf, 54, 56);
  write_le<std::uint16_t>(buf, 56, 3);

  // PH0: PT_LOAD covering the whole file up to 0x240
  const std::size_t ph0 = 64;
  write_le<std::uint32_t>(buf, ph0 + 0, ps5::loader::kPtLoad);
  write_le<std::uint32_t>(buf, ph0 + 4, 5);
  write_le<std::uint64_t>(buf, ph0 + 8, 0);
  write_le<std::uint64_t>(buf, ph0 + 16, 0x400000ULL);
  write_le<std::uint64_t>(buf, ph0 + 24, 0x400000ULL);
  write_le<std::uint64_t>(buf, ph0 + 32, 0x240);
  write_le<std::uint64_t>(buf, ph0 + 40, 0x240);
  write_le<std::uint64_t>(buf, ph0 + 48, 0x1000);

  // PH1: PT_LOAD RW + BSS (filesz=16, memsz=64)
  const std::size_t ph1 = 64 + 56;
  write_le<std::uint32_t>(buf, ph1 + 0, ps5::loader::kPtLoad);
  write_le<std::uint32_t>(buf, ph1 + 4, 6);
  write_le<std::uint64_t>(buf, ph1 + 8, 0x220);
  write_le<std::uint64_t>(buf, ph1 + 16, 0x402000ULL);
  write_le<std::uint64_t>(buf, ph1 + 24, 0x402000ULL);
  write_le<std::uint64_t>(buf, ph1 + 32, 16);
  write_le<std::uint64_t>(buf, ph1 + 40, 64);
  write_le<std::uint64_t>(buf, ph1 + 48, 0x1000);

  // PH2: PT_DYNAMIC at 0x100
  const std::size_t ph2 = 64 + 112;
  write_le<std::uint32_t>(buf, ph2 + 0, ps5::loader::kPtDynamic);
  write_le<std::uint32_t>(buf, ph2 + 4, 4);
  write_le<std::uint64_t>(buf, ph2 + 8, 0x100);
  write_le<std::uint64_t>(buf, ph2 + 16, 0x400100ULL);
  write_le<std::uint64_t>(buf, ph2 + 24, 0x400100ULL);
  write_le<std::uint64_t>(buf, ph2 + 32, 96);
  write_le<std::uint64_t>(buf, ph2 + 40, 96);
  write_le<std::uint64_t>(buf, ph2 + 48, 8);

  // String table at 0x1C0
  const std::string_view needed_lib = "libkernel.sprx";
  const std::string_view nid_sym = "AAAAAAAAAAA#libkernel#libkernel";
  std::memcpy(buf.data() + 0x1C1, needed_lib.data(), needed_lib.size());
  const std::size_t sym_str_off = 1 + needed_lib.size() + 1;
  std::memcpy(buf.data() + 0x1C0 + sym_str_off, nid_sym.data(), nid_sym.size());

  // Sym[1] at 0x180 + 24
  write_le<std::uint32_t>(buf, 0x180 + 24, static_cast<std::uint32_t>(sym_str_off));

  // Dynamic entries at 0x100
  write_le<std::int64_t>(buf, 0x100, ps5::loader::kDtNeeded);
  write_le<std::uint64_t>(buf, 0x108, 1);
  write_le<std::int64_t>(buf, 0x110, ps5::loader::kDtStrtab);
  write_le<std::uint64_t>(buf, 0x118, 0x4001C0ULL);
  write_le<std::int64_t>(buf, 0x120, ps5::loader::kDtStrsz);
  write_le<std::uint64_t>(buf, 0x128, 96);
  write_le<std::int64_t>(buf, 0x130, ps5::loader::kDtSymtab);
  write_le<std::uint64_t>(buf, 0x138, 0x400180ULL);
  write_le<std::int64_t>(buf, 0x140, ps5::loader::kDtSyment);
  write_le<std::uint64_t>(buf, 0x148, 24);
  write_le<std::int64_t>(buf, 0x150, ps5::loader::kDtNull);
  write_le<std::uint64_t>(buf, 0x158, 0);

  return buf;
}

}  // namespace

int main() {
  const auto valid = build_synthetic_elf64_with_dynamic();

  const auto parsed = ps5::loader::parse_elf64(valid);
  if (!parsed.has_value()) {
    std::fprintf(stderr, "Expected valid ELF64 parse\n");
    return 1;
  }

  if (parsed->header.entry != 0x401000ULL ||
      parsed->header.machine != ps5::loader::kElfMachineX86_64 ||
      parsed->program_headers.size() != 3) {
    std::fprintf(stderr, "Unexpected ELF64 header/phdr fields\n");
    return 1;
  }

  const auto loaded = ps5::loader::load_elf64_image(valid);
  if (!loaded.has_value()) {
    std::fprintf(stderr, "load_elf64_image failed (%u)\n", static_cast<unsigned>(loaded.error()));
    return 1;
  }

  if (loaded->segments.size() != 2 || loaded->segments[1].memory.size() != 64) {
    std::fprintf(stderr, "Expected 2 mapped segments with BSS expansion\n");
    return 1;
  }

  if (loaded->needed_libraries.size() != 1 || loaded->needed_libraries[0] != "libkernel.sprx") {
    std::fprintf(stderr, "Expected libkernel.sprx in DT_NEEDED\n");
    return 1;
  }

  if (loaded->parsed_nids.size() != 1 ||
      loaded->parsed_nids[0].nid != 0 ||
      loaded->parsed_nids[0].library_id != "libkernel") {
    std::fprintf(stderr, "Expected decoded PS5 NID symbol\n");
    return 1;
  }

  const auto nid_bad = ps5::loader::parse_nid_symbol("short#lib#mod");
  if (nid_bad.has_value() || nid_bad.error() != ps5::loader::LoaderError::InvalidNidFormat) {
    std::fprintf(stderr, "Expected InvalidNidFormat\n");
    return 1;
  }

  const std::vector<std::uint8_t> tiny(16, 0);
  if (ps5::loader::parse_elf64(tiny).error() != ps5::loader::LoaderError::BufferTooSmall) {
    std::fprintf(stderr, "Expected BufferTooSmall\n");
    return 1;
  }

  auto bad_magic = valid;
  bad_magic[0] = 0x00;
  if (ps5::loader::parse_elf64(bad_magic).error() != ps5::loader::LoaderError::InvalidMagic) {
    std::fprintf(stderr, "Expected InvalidMagic\n");
    return 1;
  }

  auto elf32 = valid;
  elf32[4] = 1;
  if (ps5::loader::parse_elf64(elf32).error() != ps5::loader::LoaderError::UnsupportedClass) {
    std::fprintf(stderr, "Expected UnsupportedClass\n");
    return 1;
  }

  auto bad_seg = valid;
  write_le<std::uint64_t>(bad_seg, 64 + 32, 4096);
  if (ps5::loader::parse_elf64(bad_seg).error() != ps5::loader::LoaderError::SegmentOutOfBounds) {
    std::fprintf(stderr, "Expected SegmentOutOfBounds\n");
    return 1;
  }

  // Synthetic unencrypted PS5 FSELF wrapping the same ELF64
  // 32-byte SELF header + 1 * 32-byte SELF entry + ELF64 (offset 64)
  std::vector<std::uint8_t> fself(64 + valid.size(), 0);
  write_le<std::uint32_t>(fself, 0, ps5::loader::kSelfMagicPs4);
  write_le<std::uint16_t>(fself, 0x18, 1);  // 1 entry
  // Entry 0 covering PH[0] (flags = (0 << 20) | 0x2804)
  write_le<std::uint64_t>(fself, 0x20 + 0, 0x2804ULL);
  write_le<std::uint64_t>(fself, 0x20 + 8, 64);
  write_le<std::uint64_t>(fself, 0x20 + 16, 0x240);
  write_le<std::uint64_t>(fself, 0x20 + 24, 0x240);
  std::memcpy(fself.data() + 64, valid.data(), valid.size());

  const auto fself_loaded = ps5::loader::load_elf64_image(fself);
  if (!fself_loaded.has_value() || !fself_loaded->is_self ||
      fself_loaded->entry != 0x401000ULL || fself_loaded->segments.empty()) {
    std::fprintf(stderr, "Expected valid FSELF load\n");
    return 1;
  }

  const auto base64_v = ps5::loader::decode_ps5_base64_id("v");
  if (!base64_v.has_value() || *base64_v != 47) {
    std::fprintf(stderr, "Expected 'v' -> 47\n");
    return 1;
  }

  std::fprintf(stdout, "PASS: ELF64 header, FSELF, PT_LOAD/BSS mapping, PT_DYNAMIC & NID checks\n");
  return 0;
}
