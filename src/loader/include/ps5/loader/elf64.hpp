#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ps5::loader {

enum class LoaderError : std::uint8_t {
  BufferTooSmall,
  InvalidMagic,
  UnsupportedClass,
  UnsupportedEndianness,
  UnsupportedMachine,
  MalformedProgramHeaderTable,
  SegmentOutOfBounds,
  InvalidSegmentLayout,
  MalformedDynamicTable,
  InvalidNidFormat,
  IoError,
  EncryptedSelfUnsupported,
};

inline constexpr std::uint16_t kElfMachineX86_64 = 62;
inline constexpr std::uint32_t kPtLoad = 1;
inline constexpr std::uint32_t kPtDynamic = 2;
inline constexpr std::uint32_t kPtTls = 7;

inline constexpr std::uint32_t kSelfMagicPs4 = 0x1D3D154FU;
inline constexpr std::uint32_t kSelfMagicPs5 = 0xEEF51454U;

inline constexpr std::int64_t kDtNull = 0;
inline constexpr std::int64_t kDtNeeded = 1;
inline constexpr std::int64_t kDtPltRelSz = 2;
inline constexpr std::int64_t kDtStrtab = 5;
inline constexpr std::int64_t kDtSymtab = 6;
inline constexpr std::int64_t kDtRela = 7;
inline constexpr std::int64_t kDtRelaSz = 8;
inline constexpr std::int64_t kDtRelaEnt = 9;
inline constexpr std::int64_t kDtStrsz = 10;
inline constexpr std::int64_t kDtSyment = 11;
inline constexpr std::int64_t kDtInit = 12;
inline constexpr std::int64_t kDtJmpRel = 23;
inline constexpr std::int64_t kDtSceNeededModule = 0x61000045LL;
inline constexpr std::int64_t kDtSceImportLib = 0x61000049LL;

inline constexpr std::uint32_t kRX86_64_None = 0;
inline constexpr std::uint32_t kRX86_64_64 = 1;
inline constexpr std::uint32_t kRX86_64_GlobDat = 6;
inline constexpr std::uint32_t kRX86_64_JumpSlot = 7;
inline constexpr std::uint32_t kRX86_64_Relative = 8;
inline constexpr std::uint32_t kRX86_64_DtpMod64 = 16;
inline constexpr std::uint32_t kRX86_64_DtpOff64 = 17;
inline constexpr std::uint32_t kRX86_64_TpOff64 = 18;

struct Elf64Header {
  std::uint16_t type = 0;
  std::uint16_t machine = 0;
  std::uint32_t version = 0;
  std::uint64_t entry = 0;
  std::uint64_t phoff = 0;
  std::uint64_t shoff = 0;
  std::uint32_t flags = 0;
  std::uint16_t ehsize = 0;
  std::uint16_t phentsize = 0;
  std::uint16_t phnum = 0;
  std::uint16_t shentsize = 0;
  std::uint16_t shnum = 0;
  std::uint16_t shstrndx = 0;
};

struct Elf64ProgramHeader {
  std::uint32_t type = 0;
  std::uint32_t flags = 0;
  std::uint64_t offset = 0;
  std::uint64_t vaddr = 0;
  std::uint64_t paddr = 0;
  std::uint64_t filesz = 0;
  std::uint64_t memsz = 0;
  std::uint64_t align = 0;
};

struct Elf64DynamicEntry {
  std::int64_t tag = 0;
  std::uint64_t val = 0;
};

struct PrxImportMetadata {
  std::string module_name;
  std::vector<std::uint64_t> nids;
};

struct Elf64Image {
  Elf64Header header;
  std::vector<Elf64ProgramHeader> program_headers;
  std::vector<PrxImportMetadata> prx_imports;
};

struct MappedSegment {
  std::uint64_t vaddr = 0;
  std::uint32_t flags = 0;
  std::vector<std::uint8_t> memory;
};

struct ParsedNidSymbol {
  std::uint64_t nid = 0;
  std::string library_id;
  std::string module_id;
};

struct ResolvedImport {
  std::uint32_t sym_index = 0;
  std::uint8_t sym_type = 0;  // ELF64 st_info & 0x0F (1=STT_OBJECT, 2=STT_FUNC, 6=STT_TLS)
  std::uint64_t nid = 0;
  std::string library_name;
  std::string module_name;
  std::string raw_symbol;
};

struct Elf64Rela {
  std::uint64_t offset = 0;
  std::uint32_t sym_index = 0;
  std::uint32_t type = 0;
  std::int64_t addend = 0;
};

struct ExportSymbol {
  std::uint64_t nid = 0;
  std::uint64_t vaddr = 0;
  std::string raw_symbol;
};

struct SelfSegmentEntry {
  std::uint64_t flags = 0;
  std::uint64_t offset = 0;
  std::uint64_t filesz = 0;
  std::uint64_t memsz = 0;
};

struct LoadedImage {
  bool is_self = false;
  std::uint32_t self_magic = 0;
  std::uint64_t entry = 0;
  std::uint64_t init_vaddr = 0;
  std::vector<SelfSegmentEntry> self_entries;
  std::vector<MappedSegment> segments;
  std::vector<Elf64DynamicEntry> dynamic_entries;
  std::vector<std::string> needed_libraries;
  std::unordered_map<std::uint16_t, std::string> import_libraries;
  std::unordered_map<std::uint16_t, std::string> needed_modules;
  std::vector<std::string> raw_import_symbols;
  std::vector<ParsedNidSymbol> parsed_nids;
  std::vector<ResolvedImport> resolved_imports;
  std::unordered_map<std::uint32_t, std::size_t> sym_to_import_idx;
  std::vector<ExportSymbol> exports;
  std::vector<Elf64Rela> rela_entries;
  std::vector<Elf64Rela> jmprel_entries;
  std::vector<std::uint8_t> tls_template;
  std::uint64_t tls_memsz = 0;
  std::uint64_t tls_align = 16;
};

/// Parses and validates an ELF64 little-endian x86_64 image without throwing exceptions.
[[nodiscard]] std::expected<Elf64Image, LoaderError>
parse_elf64(std::span<const std::uint8_t> bytes) noexcept;

/// Decodes a PS4/PS5 dynamic symbol string of the form "<11-char-base64-NID>#<lib>#<mod>".
[[nodiscard]] std::expected<ParsedNidSymbol, LoaderError>
parse_nid_symbol(std::string_view encoded) noexcept;

/// Decodes a PS4/PS5 base64 library/module ID string (e.g. "u", "v", "G") into its integer index.
[[nodiscard]] std::expected<std::uint16_t, LoaderError>
decode_ps5_base64_id(std::string_view encoded) noexcept;

/// Parses a raw ELF64 or unencrypted PS4/PS5 FSELF from an in-memory buffer.
[[nodiscard]] std::expected<LoadedImage, LoaderError>
load_elf64_image(std::span<const std::uint8_t> bytes) noexcept;

/// Parses and loads a raw ELF64 or unencrypted PS4/PS5 FSELF from disk (supports large eboot.bin files).
[[nodiscard]] std::expected<LoadedImage, LoaderError>
load_self_or_elf64_file(std::string_view path, bool map_load_segments = true) noexcept;

}  // namespace ps5::loader
