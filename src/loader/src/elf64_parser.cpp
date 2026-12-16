#include "ps5/loader/elf64.hpp"

#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>

namespace ps5::loader {
namespace {

constexpr std::size_t kElfHeaderSize = 64;
constexpr std::size_t kElfProgramHeaderSize = 56;
constexpr std::size_t kElfDynamicEntrySize = 16;
constexpr std::size_t kElfSymSize = 24;
constexpr std::size_t kSelfHeaderSize = 32;
constexpr std::size_t kSelfEntrySize = 32;
constexpr std::uint64_t kMaxMappedSegmentBytes = 512ULL * 1024ULL * 1024ULL;

template <typename T>
T read_unaligned(const std::uint8_t* ptr) noexcept {
  T value{};
  std::memcpy(&value, ptr, sizeof(T));
  return value;
}

bool checked_add(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
  if (a > std::numeric_limits<std::uint64_t>::max() - b) {
    return false;
  }
  out = a + b;
  return true;
}

bool checked_mul(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
  if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) {
    return false;
  }
  out = a * b;
  return true;
}

std::optional<std::uint8_t> decode_nid_b64_char(char ch) noexcept {
  if (ch >= 'A' && ch <= 'Z') {
    return static_cast<std::uint8_t>(ch - 'A');
  }
  if (ch >= 'a' && ch <= 'z') {
    return static_cast<std::uint8_t>(26 + (ch - 'a'));
  }
  if (ch >= '0' && ch <= '9') {
    return static_cast<std::uint8_t>(52 + (ch - '0'));
  }
  if (ch == '+') {
    return 62;
  }
  if (ch == '-') {
    return 63;
  }
  return std::nullopt;
}

std::string_view read_c_string(std::span<const std::uint8_t> region, std::size_t offset) noexcept {
  if (offset >= region.size()) {
    return {};
  }
  std::size_t len = 0;
  while (offset + len < region.size() && region[offset + len] != 0) {
    ++len;
  }
  return std::string_view(reinterpret_cast<const char*>(region.data() + offset), len);
}

struct BackingSlice {
  std::uint64_t file_offset = 0;
  std::uint64_t size = 0;
};

struct ByteSource {
  const std::uint8_t* mem_ptr = nullptr;
  std::size_t mem_size = 0;
  std::FILE* file = nullptr;
  std::uint64_t file_size = 0;

  [[nodiscard]] bool read_at(std::uint64_t offset, std::size_t len, std::uint8_t* out) const noexcept {
    std::uint64_t end = 0;
    if (!checked_add(offset, len, end)) {
      return false;
    }
    if (mem_ptr != nullptr) {
      if (end > mem_size) {
        return false;
      }
      std::memcpy(out, mem_ptr + offset, len);
      return true;
    }
    if (file != nullptr) {
      if (end > file_size) {
        return false;
      }
      if (std::fseek(file, static_cast<long>(offset), SEEK_SET) != 0) {
        return false;
      }
      return std::fread(out, 1, len, file) == len;
    }
    return false;
  }
};

std::expected<Elf64Image, LoaderError>
parse_elf64_from_source(const ByteSource& src, std::uint64_t elf_base_offset) noexcept {
  std::uint8_t hdr_buf[kElfHeaderSize]{};
  if (!src.read_at(elf_base_offset, kElfHeaderSize, hdr_buf)) {
    return std::unexpected(LoaderError::BufferTooSmall);
  }

  if (hdr_buf[0] != 0x7F || hdr_buf[1] != 'E' || hdr_buf[2] != 'L' || hdr_buf[3] != 'F') {
    return std::unexpected(LoaderError::InvalidMagic);
  }
  if (hdr_buf[4] != 2) {
    return std::unexpected(LoaderError::UnsupportedClass);
  }
  if (hdr_buf[5] != 1) {
    return std::unexpected(LoaderError::UnsupportedEndianness);
  }

  Elf64Image image;
  auto& hdr = image.header;
  hdr.type = read_unaligned<std::uint16_t>(hdr_buf + 16);
  hdr.machine = read_unaligned<std::uint16_t>(hdr_buf + 18);
  hdr.version = read_unaligned<std::uint32_t>(hdr_buf + 20);
  hdr.entry = read_unaligned<std::uint64_t>(hdr_buf + 24);
  hdr.phoff = read_unaligned<std::uint64_t>(hdr_buf + 32);
  hdr.shoff = read_unaligned<std::uint64_t>(hdr_buf + 40);
  hdr.flags = read_unaligned<std::uint32_t>(hdr_buf + 48);
  hdr.ehsize = read_unaligned<std::uint16_t>(hdr_buf + 52);
  hdr.phentsize = read_unaligned<std::uint16_t>(hdr_buf + 54);
  hdr.phnum = read_unaligned<std::uint16_t>(hdr_buf + 56);
  hdr.shentsize = read_unaligned<std::uint16_t>(hdr_buf + 58);
  hdr.shnum = read_unaligned<std::uint16_t>(hdr_buf + 60);
  hdr.shstrndx = read_unaligned<std::uint16_t>(hdr_buf + 62);

  if (hdr.machine != kElfMachineX86_64) {
    return std::unexpected(LoaderError::UnsupportedMachine);
  }
  if (hdr.ehsize < kElfHeaderSize) {
    return std::unexpected(LoaderError::BufferTooSmall);
  }
  if (hdr.phnum == 0) {
    return image;
  }
  if (hdr.phentsize < kElfProgramHeaderSize) {
    return std::unexpected(LoaderError::MalformedProgramHeaderTable);
  }

  std::uint64_t ph_table_bytes = 0;
  std::uint64_t ph_table_off = 0;
  if (!checked_mul(hdr.phentsize, hdr.phnum, ph_table_bytes) ||
      !checked_add(elf_base_offset, hdr.phoff, ph_table_off)) {
    return std::unexpected(LoaderError::MalformedProgramHeaderTable);
  }

  std::vector<std::uint8_t> ph_buf(static_cast<std::size_t>(ph_table_bytes));
  if (!src.read_at(ph_table_off, ph_buf.size(), ph_buf.data())) {
    return std::unexpected(LoaderError::MalformedProgramHeaderTable);
  }

  image.program_headers.reserve(hdr.phnum);
  for (std::uint16_t i = 0; i < hdr.phnum; ++i) {
    const std::uint8_t* p = ph_buf.data() + static_cast<std::size_t>(i) * hdr.phentsize;
    Elf64ProgramHeader ph;
    ph.type = read_unaligned<std::uint32_t>(p + 0);
    ph.flags = read_unaligned<std::uint32_t>(p + 4);
    ph.offset = read_unaligned<std::uint64_t>(p + 8);
    ph.vaddr = read_unaligned<std::uint64_t>(p + 16);
    ph.paddr = read_unaligned<std::uint64_t>(p + 24);
    ph.filesz = read_unaligned<std::uint64_t>(p + 32);
    ph.memsz = read_unaligned<std::uint64_t>(p + 40);
    ph.align = read_unaligned<std::uint64_t>(p + 48);
    image.program_headers.push_back(ph);
  }

  return image;
}

std::expected<LoadedImage, LoaderError>
load_from_source(const ByteSource& src, std::uint64_t total_size, bool map_load_segments) noexcept {
  if (total_size < 4) {
    return std::unexpected(LoaderError::BufferTooSmall);
  }

  std::uint8_t magic_bytes[4]{};
  if (!src.read_at(0, 4, magic_bytes)) {
    return std::unexpected(LoaderError::BufferTooSmall);
  }
  const std::uint32_t magic = read_unaligned<std::uint32_t>(magic_bytes);

  LoadedImage loaded;
  std::uint64_t elf_offset = 0;
  std::unordered_map<std::uint16_t, BackingSlice> ph_to_self;

  if (magic == kSelfMagicPs4 || magic == kSelfMagicPs5) {
    loaded.is_self = true;
    loaded.self_magic = magic;

    std::uint8_t self_hdr[kSelfHeaderSize]{};
    if (!src.read_at(0, kSelfHeaderSize, self_hdr)) {
      return std::unexpected(LoaderError::BufferTooSmall);
    }
    const std::uint16_t num_entries = read_unaligned<std::uint16_t>(self_hdr + 0x18);
    std::uint64_t entries_bytes = 0;
    if (!checked_mul(num_entries, kSelfEntrySize, entries_bytes) ||
        !checked_add(kSelfHeaderSize, entries_bytes, elf_offset)) {
      return std::unexpected(LoaderError::MalformedProgramHeaderTable);
    }

    std::vector<std::uint8_t> ent_buf(static_cast<std::size_t>(entries_bytes));
    if (!ent_buf.empty() && !src.read_at(kSelfHeaderSize, ent_buf.size(), ent_buf.data())) {
      return std::unexpected(LoaderError::BufferTooSmall);
    }

    loaded.self_entries.reserve(num_entries);
    for (std::uint16_t i = 0; i < num_entries; ++i) {
      const std::uint8_t* p = ent_buf.data() + static_cast<std::size_t>(i) * kSelfEntrySize;
      SelfSegmentEntry e;
      e.flags = read_unaligned<std::uint64_t>(p + 0);
      e.offset = read_unaligned<std::uint64_t>(p + 8);
      e.filesz = read_unaligned<std::uint64_t>(p + 16);
      e.memsz = read_unaligned<std::uint64_t>(p + 24);
      loaded.self_entries.push_back(e);

      // Data segment entry (bit 11 / 0x800 or bit 13 / 0x2000; skip digest/block tables).
      if ((e.flags & 0x2000U) != 0U) {
        if ((e.flags & 0x2U) != 0U || (e.flags & 0x8U) != 0U) {
          return std::unexpected(LoaderError::EncryptedSelfUnsupported);
        }
        const std::uint16_t ph_idx = static_cast<std::uint16_t>((e.flags >> 20U) & 0xFFFU);
        ph_to_self[ph_idx] = BackingSlice{.file_offset = e.offset, .size = e.filesz};
      }
    }
  }

  auto parsed = parse_elf64_from_source(src, elf_offset);
  if (!parsed.has_value()) {
    return std::unexpected(parsed.error());
  }

  // For raw ELF64, validate every PH segment against total_size and map straight to file offset.
  for (std::size_t idx = 0; idx < parsed->program_headers.size(); ++idx) {
    const auto& ph = parsed->program_headers[idx];
    if (!loaded.is_self) {
      std::uint64_t seg_end = 0;
      if (!checked_add(ph.offset, ph.filesz, seg_end) || seg_end > total_size) {
        return std::unexpected(LoaderError::SegmentOutOfBounds);
      }
    } else if (auto it = ph_to_self.find(static_cast<std::uint16_t>(idx)); it != ph_to_self.end()) {
      std::uint64_t seg_end = 0;
      if (!checked_add(it->second.file_offset, it->second.size, seg_end) || seg_end > total_size) {
        return std::unexpected(LoaderError::SegmentOutOfBounds);
      }
    }
  }

  loaded.entry = parsed->header.entry;

  auto find_backing_offset = [&](std::uint64_t vaddr, std::uint64_t size) -> std::optional<std::uint64_t> {
    for (std::size_t idx = 0; idx < parsed->program_headers.size(); ++idx) {
      const auto& ph = parsed->program_headers[idx];
      if (ph.type != kPtLoad || ph.filesz == 0) {
        continue;
      }
      std::uint64_t vend = 0;
      std::uint64_t req_end = 0;
      if (!checked_add(ph.vaddr, ph.filesz, vend) || !checked_add(vaddr, size, req_end)) {
        continue;
      }
      if (vaddr >= ph.vaddr && req_end <= vend) {
        const std::uint64_t delta = vaddr - ph.vaddr;
        if (!loaded.is_self) {
          return ph.offset + delta;
        }
        if (auto it = ph_to_self.find(static_cast<std::uint16_t>(idx)); it != ph_to_self.end()) {
          if (delta + size <= it->second.size) {
            return it->second.file_offset + delta;
          }
        }
      }
    }
    return std::nullopt;
  };

  const Elf64ProgramHeader* dynamic_ph = nullptr;
  for (std::size_t idx = 0; idx < parsed->program_headers.size(); ++idx) {
    const auto& ph = parsed->program_headers[idx];
    if (ph.type == kPtLoad) {
      if (ph.memsz < ph.filesz || ph.memsz > kMaxMappedSegmentBytes) {
        return std::unexpected(LoaderError::InvalidSegmentLayout);
      }
      if (map_load_segments) {
        MappedSegment seg;
        seg.vaddr = ph.vaddr;
        seg.flags = ph.flags;
        seg.memory.resize(static_cast<std::size_t>(ph.memsz), 0);
        if (ph.filesz > 0) {
          std::uint64_t src_off = ph.offset;
          if (loaded.is_self) {
            auto it = ph_to_self.find(static_cast<std::uint16_t>(idx));
            if (it == ph_to_self.end()) {
              continue;
            }
            src_off = it->second.file_offset;
          }
          if (!src.read_at(src_off, static_cast<std::size_t>(ph.filesz), seg.memory.data())) {
            return std::unexpected(LoaderError::SegmentOutOfBounds);
          }
        }
        loaded.segments.push_back(std::move(seg));
      }
    } else if (ph.type == kPtDynamic) {
      dynamic_ph = &ph;
    } else if (ph.type == kPtTls) {
      if (ph.memsz < ph.filesz || ph.memsz > kMaxMappedSegmentBytes) {
        return std::unexpected(LoaderError::InvalidSegmentLayout);
      }
      loaded.tls_memsz = ph.memsz;
      loaded.tls_align = ph.align > 16U ? ph.align : 16U;
      if (ph.filesz > 0U) {
        std::optional<std::uint64_t> tls_off = find_backing_offset(ph.vaddr, ph.filesz);
        if (!tls_off.has_value() && !loaded.is_self) {
          tls_off = ph.offset;
        }
        if (tls_off.has_value()) {
          loaded.tls_template.resize(static_cast<std::size_t>(ph.filesz), 0U);
          if (!src.read_at(*tls_off, loaded.tls_template.size(), loaded.tls_template.data())) {
            return std::unexpected(LoaderError::SegmentOutOfBounds);
          }
        }
      }
    }
  }

  if (dynamic_ph == nullptr) {
    return loaded;
  }
  if (dynamic_ph->filesz % kElfDynamicEntrySize != 0) {
    return std::unexpected(LoaderError::MalformedDynamicTable);
  }

  std::uint64_t dyn_off = dynamic_ph->offset;
  if (loaded.is_self) {
    auto resolved_dyn = find_backing_offset(dynamic_ph->vaddr, dynamic_ph->filesz);
    if (!resolved_dyn.has_value()) {
      return std::unexpected(LoaderError::MalformedDynamicTable);
    }
    dyn_off = *resolved_dyn;
  }

  std::vector<std::uint8_t> dyn_buf(static_cast<std::size_t>(dynamic_ph->filesz));
  if (!src.read_at(dyn_off, dyn_buf.size(), dyn_buf.data())) {
    return std::unexpected(LoaderError::MalformedDynamicTable);
  }

  std::uint64_t strtab_vaddr = 0;
  std::uint64_t strtab_size = 0;
  std::uint64_t symtab_vaddr = 0;
  std::uint64_t rela_vaddr = 0;
  std::uint64_t rela_size = 0;
  std::uint64_t jmprel_vaddr = 0;
  std::uint64_t jmprel_size = 0;
  std::uint64_t syment_size = kElfSymSize;

  const std::size_t entry_count = dyn_buf.size() / kElfDynamicEntrySize;
  for (std::size_t i = 0; i < entry_count; ++i) {
    const std::uint8_t* ptr = dyn_buf.data() + i * kElfDynamicEntrySize;
    Elf64DynamicEntry dyn;
    dyn.tag = read_unaligned<std::int64_t>(ptr + 0);
    dyn.val = read_unaligned<std::uint64_t>(ptr + 8);
    loaded.dynamic_entries.push_back(dyn);

    if (dyn.tag == kDtNull) {
      break;
    }
    if (dyn.tag == kDtStrtab) {
      strtab_vaddr = dyn.val;
    } else if (dyn.tag == kDtStrsz) {
      strtab_size = dyn.val;
    } else if (dyn.tag == kDtSymtab) {
      symtab_vaddr = dyn.val;
    } else if (dyn.tag == kDtSyment) {
      syment_size = dyn.val;
    } else if (dyn.tag == kDtInit) {
      loaded.init_vaddr = dyn.val;
    } else if (dyn.tag == kDtRela) {
      rela_vaddr = dyn.val;
    } else if (dyn.tag == kDtRelaSz) {
      rela_size = dyn.val;
    } else if (dyn.tag == kDtJmpRel) {
      jmprel_vaddr = dyn.val;
    } else if (dyn.tag == kDtPltRelSz) {
      jmprel_size = dyn.val;
    }
  }

  if (strtab_vaddr == 0 || strtab_size == 0) {
    return loaded;
  }

  const auto strtab_off = find_backing_offset(strtab_vaddr, strtab_size);
  if (!strtab_off.has_value()) {
    return std::unexpected(LoaderError::MalformedDynamicTable);
  }
  std::vector<std::uint8_t> strtab(static_cast<std::size_t>(strtab_size));
  if (!src.read_at(*strtab_off, strtab.size(), strtab.data())) {
    return std::unexpected(LoaderError::MalformedDynamicTable);
  }

  for (const auto& dyn : loaded.dynamic_entries) {
    if (dyn.tag == kDtNeeded) {
      const std::string_view lib_name = read_c_string(strtab, static_cast<std::size_t>(dyn.val));
      if (!lib_name.empty()) {
        loaded.needed_libraries.emplace_back(lib_name);
      }
    } else if (dyn.tag == kDtSceImportLib) {
      const std::uint16_t lib_id = static_cast<std::uint16_t>(dyn.val >> 48U);
      const std::string_view name = read_c_string(strtab, static_cast<std::size_t>(dyn.val & 0xFFFFFFFFU));
      if (!name.empty()) {
        loaded.import_libraries[lib_id] = std::string(name);
      }
    } else if (dyn.tag == kDtSceNeededModule) {
      const std::uint16_t mod_id = static_cast<std::uint16_t>(dyn.val >> 48U);
      const std::string_view name = read_c_string(strtab, static_cast<std::size_t>(dyn.val & 0xFFFFFFFFU));
      if (!name.empty()) {
        loaded.needed_modules[mod_id] = std::string(name);
      }
    }
  }

  if (symtab_vaddr != 0 && syment_size >= kElfSymSize) {
    std::uint64_t symtab_bytes = 0;
    if (jmprel_vaddr > symtab_vaddr) {
      symtab_bytes = jmprel_vaddr - symtab_vaddr;
    } else if (strtab_vaddr > symtab_vaddr) {
      symtab_bytes = strtab_vaddr - symtab_vaddr;
    } else {
      symtab_bytes = syment_size * 4096U;
    }

    auto symtab_off = find_backing_offset(symtab_vaddr, symtab_bytes);
    if (!symtab_off.has_value()) {
      symtab_bytes = syment_size;
      symtab_off = find_backing_offset(symtab_vaddr, symtab_bytes);
    }

    if (symtab_off.has_value()) {
      std::vector<std::uint8_t> symtab(static_cast<std::size_t>(symtab_bytes));
      if (src.read_at(*symtab_off, symtab.size(), symtab.data())) {
        const std::size_t sym_count = symtab.size() / static_cast<std::size_t>(syment_size);
        for (std::size_t i = 0; i < sym_count; ++i) {
          const std::uint8_t* sym_ptr = symtab.data() + i * static_cast<std::size_t>(syment_size);
          const std::uint32_t st_name = read_unaligned<std::uint32_t>(sym_ptr);
          const std::uint8_t st_info = sym_ptr[4];
          const std::uint16_t st_shndx = read_unaligned<std::uint16_t>(sym_ptr + 6);
          const std::uint64_t st_value = read_unaligned<std::uint64_t>(sym_ptr + 8);
          if (st_name == 0) {
            continue;
          }

          const std::string_view sym_name = read_c_string(strtab, st_name);
          if (sym_name.empty()) {
            continue;
          }

          if (st_shndx != 0) {
            if (st_value != 0) {
              if (auto nid = parse_nid_symbol(sym_name); nid.has_value()) {
                loaded.exports.push_back(ExportSymbol{
                    .nid = nid->nid,
                    .vaddr = st_value,
                    .raw_symbol = std::string(sym_name),
                });
              }
            }
            continue;
          }

          loaded.raw_import_symbols.emplace_back(sym_name);
          if (auto nid = parse_nid_symbol(sym_name); nid.has_value()) {
            ResolvedImport resolved;
            resolved.sym_index = static_cast<std::uint32_t>(i);
            resolved.sym_type = static_cast<std::uint8_t>(st_info & 0x0FU);
            resolved.nid = nid->nid;
            resolved.raw_symbol = std::string(sym_name);
            resolved.library_name = nid->library_id;
            resolved.module_name = nid->module_id;

            if (auto lib_idx = decode_ps5_base64_id(nid->library_id); lib_idx.has_value()) {
              if (auto it = loaded.import_libraries.find(*lib_idx); it != loaded.import_libraries.end()) {
                resolved.library_name = it->second;
              }
            }
            if (auto mod_idx = decode_ps5_base64_id(nid->module_id); mod_idx.has_value()) {
              if (auto it = loaded.needed_modules.find(*mod_idx); it != loaded.needed_modules.end()) {
                resolved.module_name = it->second;
              }
            }

            loaded.sym_to_import_idx[static_cast<std::uint32_t>(i)] = loaded.resolved_imports.size();
            loaded.parsed_nids.push_back(std::move(*nid));
            loaded.resolved_imports.push_back(std::move(resolved));
          }
        }
      }
    }
  }

  auto parse_rela_table = [&](std::uint64_t vaddr,
                              std::uint64_t bytes_size,
                              std::vector<Elf64Rela>& out) -> bool {
    if (vaddr == 0 || bytes_size == 0 || (bytes_size % 24U) != 0U) {
      return true;
    }
    const auto off = find_backing_offset(vaddr, bytes_size);
    if (!off.has_value()) {
      return false;
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(bytes_size));
    if (!src.read_at(*off, buf.size(), buf.data())) {
      return false;
    }
    const std::size_t count = buf.size() / 24U;
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      const std::uint8_t* p = buf.data() + i * 24U;
      const std::uint64_t r_offset = read_unaligned<std::uint64_t>(p + 0);
      const std::uint64_t r_info = read_unaligned<std::uint64_t>(p + 8);
      const std::int64_t r_addend = read_unaligned<std::int64_t>(p + 16);
      out.push_back(Elf64Rela{
          .offset = r_offset,
          .sym_index = static_cast<std::uint32_t>(r_info >> 32U),
          .type = static_cast<std::uint32_t>(r_info & 0xFFFFFFFFULL),
          .addend = r_addend,
      });
    }
    return true;
  };

  if (map_load_segments) {
    if (!parse_rela_table(rela_vaddr, rela_size, loaded.rela_entries) ||
        !parse_rela_table(jmprel_vaddr, jmprel_size, loaded.jmprel_entries)) {
      return std::unexpected(LoaderError::MalformedDynamicTable);
    }
  }

  return loaded;
}

}  // namespace

std::expected<Elf64Image, LoaderError> parse_elf64(std::span<const std::uint8_t> bytes) noexcept {
  const ByteSource src{bytes.data(), bytes.size(), nullptr, 0};
  auto parsed = parse_elf64_from_source(src, 0);
  if (!parsed.has_value()) {
    return std::unexpected(parsed.error());
  }
  for (const auto& ph : parsed->program_headers) {
    std::uint64_t seg_end = 0;
    if (!checked_add(ph.offset, ph.filesz, seg_end) || seg_end > bytes.size()) {
      return std::unexpected(LoaderError::SegmentOutOfBounds);
    }
  }
  return parsed;
}

std::expected<std::uint16_t, LoaderError>
decode_ps5_base64_id(std::string_view encoded) noexcept {
  if (encoded.empty() || encoded.size() > 3) {
    return std::unexpected(LoaderError::InvalidNidFormat);
  }
  std::uint32_t value = 0;
  for (char ch : encoded) {
    const auto d = decode_nid_b64_char(ch);
    if (!d.has_value()) {
      return std::unexpected(LoaderError::InvalidNidFormat);
    }
    value = (value << 6U) | *d;
  }
  if (value > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(LoaderError::InvalidNidFormat);
  }
  return static_cast<std::uint16_t>(value);
}

std::expected<ParsedNidSymbol, LoaderError> parse_nid_symbol(std::string_view encoded) noexcept {
  const std::size_t first_hash = encoded.find('#');
  if (first_hash != 11) {
    return std::unexpected(LoaderError::InvalidNidFormat);
  }
  const std::size_t second_hash = encoded.find('#', first_hash + 1);
  if (second_hash == std::string_view::npos || second_hash == first_hash + 1 ||
      second_hash + 1 >= encoded.size()) {
    return std::unexpected(LoaderError::InvalidNidFormat);
  }

  std::uint64_t nid = 0;
  for (std::size_t i = 0; i < 10; ++i) {
    const auto sextet = decode_nid_b64_char(encoded[i]);
    if (!sextet.has_value()) {
      return std::unexpected(LoaderError::InvalidNidFormat);
    }
    nid = (nid << 6U) | static_cast<std::uint64_t>(*sextet);
  }
  const auto last_sextet = decode_nid_b64_char(encoded[10]);
  if (!last_sextet.has_value()) {
    return std::unexpected(LoaderError::InvalidNidFormat);
  }
  nid = (nid << 4U) | static_cast<std::uint64_t>((*last_sextet) >> 2U);

  return ParsedNidSymbol{
      .nid = nid,
      .library_id = std::string(encoded.substr(first_hash + 1, second_hash - first_hash - 1)),
      .module_id = std::string(encoded.substr(second_hash + 1)),
  };
}

std::expected<LoadedImage, LoaderError>
load_elf64_image(std::span<const std::uint8_t> bytes) noexcept {
  const ByteSource src{bytes.data(), bytes.size(), nullptr, 0};
  return load_from_source(src, bytes.size(), true);
}

std::expected<LoadedImage, LoaderError>
load_self_or_elf64_file(std::string_view path, bool map_load_segments) noexcept {
  std::string path_str(path);
  std::FILE* f = std::fopen(path_str.c_str(), "rb");
  if (f == nullptr) {
    return std::unexpected(LoaderError::IoError);
  }
  if (std::fseek(f, 0, SEEK_END) != 0) {
    std::fclose(f);
    return std::unexpected(LoaderError::IoError);
  }
  const long sz = std::ftell(f);
  if (sz < 0) {
    std::fclose(f);
    return std::unexpected(LoaderError::IoError);
  }
  std::rewind(f);

  const ByteSource src{nullptr, 0, f, static_cast<std::uint64_t>(sz)};
  auto res = load_from_source(src, static_cast<std::uint64_t>(sz), map_load_segments);
  std::fclose(f);
  return res;
}

}  // namespace ps5::loader
