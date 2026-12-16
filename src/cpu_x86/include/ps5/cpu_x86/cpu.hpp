#pragma once

#include "ps5/hle_os/stubs.hpp"
#include "ps5/loader/elf64.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ps5::cpu_x86 {

enum class CpuError : std::uint8_t {
  MemoryOutOfBounds,
  UnmappedInstructionFetch,
  UnsupportedOpcode,
  InvalidOperand,
  StepLimitExceeded,
  HleDispatchFailed,
};

enum class HaltReason : std::uint8_t {
  Running,
  Halted,
  ReturnedToHost,
  Breakpoint,
};

enum RegIndex : std::uint8_t {
  RAX = 0,
  RCX = 1,
  RDX = 2,
  RBX = 3,
  RSP = 4,
  RBP = 5,
  RSI = 6,
  RDI = 7,
  R8 = 8,
  R9 = 9,
  R10 = 10,
  R11 = 11,
  R12 = 12,
  R13 = 13,
  R14 = 14,
  R15 = 15,
};

struct MemoryRegion {
  std::uint64_t base = 0;
  std::uint32_t flags = 0;
  std::vector<std::uint8_t> bytes;
};

/// Flat segmented guest virtual memory (zero-exception bounds-checked accessors).
class GuestMemory {
 public:
  void clear() noexcept;
  [[nodiscard]] std::uint8_t* buffer(std::uint64_t addr, std::size_t size) noexcept;

  [[nodiscard]] std::expected<void, CpuError>
  map_region(std::uint64_t base, std::vector<std::uint8_t> data, std::uint32_t flags) noexcept;

  [[nodiscard]] std::expected<void, CpuError>
  map_loaded_image(const ps5::loader::LoadedImage& image, std::uint64_t load_bias = 0) noexcept;

  [[nodiscard]] std::expected<std::uint8_t, CpuError> read_u8(std::uint64_t addr) const noexcept;
  [[nodiscard]] std::expected<std::uint16_t, CpuError> read_u16(std::uint64_t addr) const noexcept;
  [[nodiscard]] std::expected<std::uint32_t, CpuError> read_u32(std::uint64_t addr) const noexcept;
  [[nodiscard]] std::expected<std::uint64_t, CpuError> read_u64(std::uint64_t addr) const noexcept;
  [[nodiscard]] std::expected<void, CpuError> read_bytes(std::uint64_t addr, std::span<std::uint8_t> out) const noexcept;

  [[nodiscard]] std::expected<void, CpuError> write_u8(std::uint64_t addr, std::uint8_t val) noexcept;
  [[nodiscard]] std::expected<void, CpuError> write_u16(std::uint64_t addr, std::uint16_t val) noexcept;
  [[nodiscard]] std::expected<void, CpuError> write_u32(std::uint64_t addr, std::uint32_t val) noexcept;
  [[nodiscard]] std::expected<void, CpuError> write_u64(std::uint64_t addr, std::uint64_t val) noexcept;
  [[nodiscard]] std::expected<void, CpuError> write_bytes(std::uint64_t addr, std::span<const std::uint8_t> data) noexcept;

  [[nodiscard]] std::expected<std::span<const std::uint8_t>, CpuError>
  view(std::uint64_t addr, std::size_t size) const noexcept;

  [[nodiscard]] std::uint64_t last_fault_addr() const noexcept { return last_fault_addr_; }

 private:
  [[nodiscard]] MemoryRegion* find_region(std::uint64_t addr, std::size_t size) noexcept;
  [[nodiscard]] const MemoryRegion* find_region(std::uint64_t addr, std::size_t size) const noexcept;

  std::vector<MemoryRegion> regions_;
  mutable std::uint64_t last_fault_addr_ = 0;
};

struct CpuRegisters {
  std::array<std::uint64_t, 16> gpr{};
  std::array<std::array<std::uint8_t, 32>, 16> ymm{};
  std::uint64_t rip = 0;
  std::uint64_t rflags = 0x202ULL;
  std::uint64_t fs_base = 0;
  std::uint64_t gs_base = 0;
};

using CustomHleCallback = std::expected<std::int64_t, ps5::hle_os::HleError> (*)(
    void* user_data,
    std::uint64_t stub_key,
    const CpuRegisters& regs,
    GuestMemory& memory) noexcept;

struct DynamicStubEntry {
  std::uint64_t nid = 0;
  std::string library_name;
  std::string raw_symbol;
  bool has_hle_handler = false;
  ps5::hle_os::HleStubId hle_stub_id = ps5::hle_os::HleStubId::KernelGetSdkVersion;
};

struct NidCallTrace {
  std::uint64_t call_site_ret = 0;
  std::uint64_t nid = 0;
  std::string library_name;
  std::string raw_symbol;
  std::uint64_t arg0_rdi = 0;
  std::uint64_t arg1_rsi = 0;
  std::uint64_t arg2_rdx = 0;
  bool handled_by_hle = false;
};

struct LinkSummary {
  std::size_t relative_relocs_applied = 0;
  std::size_t resolved_to_prx_exports = 0;
  std::size_t bound_to_hle_stubs = 0;
  std::size_t bound_to_trace_stubs = 0;
};

struct ExecutionResult {
  HaltReason reason = HaltReason::Halted;
  std::uint64_t steps_executed = 0;
  std::uint64_t exit_rax = 0;
  std::uint64_t last_rip = 0;
};

/// Zero-exception x86_64 guest CPU interpreter with dynamic RELA/JMPREL linking & NID tracing.
class X86Interpreter {
 public:
  static constexpr std::uint64_t kSentinelReturnAddr = 0xFFFF000000000000ULL;
  static constexpr std::uint64_t kDynamicStubBase = 0x000000FF00000000ULL;

  CpuRegisters regs;
  GuestMemory memory;

  void bind_hle_runtime(ps5::hle_os::HleRuntime* runtime) noexcept;
  void set_custom_hle_callback(CustomHleCallback cb, void* user_data) noexcept;

  /// If true, unimplemented NID trampolines log to nid_trace() and return 0 instead of failing.
  void set_trace_unimplemented_nids(bool enable) noexcept { trace_unimplemented_nids_ = enable; }

  void register_hle_trampoline(std::uint64_t stub_vaddr, ps5::hle_os::HleStubId stub_id) noexcept;
  void register_custom_trampoline(std::uint64_t stub_vaddr, std::uint64_t custom_key) noexcept;

  /// Applies DT_RELA + DT_JMPREL relocations against load_bias, PRX exports, and HLE/trace NID stubs.
  [[nodiscard]] std::expected<LinkSummary, CpuError>
  link_image(const ps5::loader::LoadedImage& image,
             std::uint64_t load_bias,
             const std::unordered_map<std::uint64_t, std::uint64_t>& prx_exports) noexcept;

  [[nodiscard]] const std::vector<NidCallTrace>& nid_trace() const noexcept { return nid_trace_; }
  void clear_nid_trace() noexcept { nid_trace_.clear(); }

  [[nodiscard]] std::expected<void, CpuError>
  setup_stack(std::uint64_t stack_base, std::size_t stack_size) noexcept;

  [[nodiscard]] std::expected<HaltReason, CpuError> step() noexcept;
  [[nodiscard]] std::expected<ExecutionResult, CpuError> run(std::uint64_t max_steps) noexcept;

 private:
  [[nodiscard]] std::expected<std::uint8_t, CpuError> fetch_u8(std::uint64_t& cursor) const noexcept;
  [[nodiscard]] std::expected<std::uint16_t, CpuError> fetch_u16(std::uint64_t& cursor) const noexcept;
  [[nodiscard]] std::expected<std::uint32_t, CpuError> fetch_u32(std::uint64_t& cursor) const noexcept;
  [[nodiscard]] std::expected<std::uint64_t, CpuError> fetch_u64(std::uint64_t& cursor) const noexcept;

  void update_flags_sub64(std::uint64_t a, std::uint64_t b, std::uint64_t res) noexcept;
  void update_flags_add64(std::uint64_t a, std::uint64_t b, std::uint64_t res) noexcept;
  void update_flags_logic64(std::uint64_t res) noexcept;
  [[nodiscard]] bool eval_cc(std::uint8_t cc) const noexcept;

  ps5::hle_os::HleRuntime* hle_runtime_ = nullptr;
  CustomHleCallback custom_cb_ = nullptr;
  void* custom_user_data_ = nullptr;
  bool trace_unimplemented_nids_ = false;
  std::uint64_t next_dynamic_stub_addr_ = kDynamicStubBase;
  std::unordered_map<std::uint64_t, ps5::hle_os::HleStubId> hle_trampolines_;
  std::unordered_map<std::uint64_t, std::uint64_t> custom_trampolines_;
  std::unordered_map<std::uint64_t, DynamicStubEntry> dynamic_stubs_;
  std::vector<NidCallTrace> nid_trace_;
};

}  // namespace ps5::cpu_x86
