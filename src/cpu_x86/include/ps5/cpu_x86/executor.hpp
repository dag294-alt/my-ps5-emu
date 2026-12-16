#pragma once

#include "ps5/hle_os/stubs.hpp"
#include "ps5/loader/elf64.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ps5::cpu_x86 {

enum class ExecutorBackendKind : std::uint8_t {
  Rosetta2X86_64,
  Arm64JitBbcpu,
  X86Interpreter,
};

enum class GuestExecutorError : std::uint8_t {
  NotX86HostProcess,
  EmptyImage,
  ArenaAllocationFailed,
  ProtectionFailed,
  InvalidEntryPoint,
  LinkFailed,
  GuestFault,
  UnsupportedBackendOp,
  DispatchBudgetExhausted,
  BackendBusy,
};

struct GuestLinkStats {
  std::uint64_t arena_base = 0;
  std::size_t arena_size = 0;
  std::size_t relative_relocs = 0;
  std::size_t prx_resolved = 0;
  std::size_t hle_stubs_bound = 0;
  std::size_t trace_stubs_bound = 0;
  std::size_t data_stubs_bound = 0;
};

struct GuestNidCallRecord {
  std::uint64_t nid = 0;
  std::string library_name;
  std::string raw_symbol;
  bool handled_by_hle = false;
  std::size_t calls = 0;
  std::uint64_t first_rdi = 0;
  std::uint64_t first_rsi = 0;
  std::size_t first_caller_mod = 0;
  std::uint64_t first_caller_rel = 0;
  std::size_t last_caller_mod = 0;
  std::uint64_t last_caller_rel = 0;
};

struct GuestFaultInfo {
  int signal = 0;
  std::uint64_t rip = 0;
  std::uint64_t fault_addr = 0;
  std::size_t module_index = 0;
  std::uint64_t module_rel_rip = 0;
  std::uint64_t caller_rip = 0;
  std::size_t caller_module_index = 0;
  std::uint64_t caller_module_rel_rip = 0;
  std::array<std::uint8_t, 8> code_bytes{};
  std::uint64_t rax = 0;
  std::uint64_t rbx = 0;
  std::uint64_t rcx = 0;
  std::uint64_t rdx = 0;
  std::uint64_t rdi = 0;
  std::uint64_t rsi = 0;
  std::uint64_t rbp = 0;
  std::uint64_t rsp = 0;
};

struct GuestTrapStats {
  std::uint64_t fs_tls_traps = 0;
  std::uint64_t zen2_sigill_traps = 0;
  std::uint64_t rdseed_emulated = 0;
  std::uint64_t clwb_emulated = 0;
  std::uint64_t rdpid_emulated = 0;
  std::uint64_t andn_emulated = 0;
  std::uint64_t extrq_emulated = 0;
  std::uint64_t tls_base = 0;
  std::size_t modules_loaded = 0;
  std::size_t relocated_regions = 0;
};

struct GuestCodeRange {
  std::uint64_t guest_base = 0;
  std::size_t size = 0;
};

struct NidThunkDesc {
  std::uint64_t nid = 0;
  std::string_view library_name;
  std::string_view raw_symbol;
  ps5::hle_os::HleStubId stub_id = ps5::hle_os::HleStubId::KernelReturnOk;
  bool has_hle = false;
};

/// Swappable 1:1 CPU execution boundary shared by RosettaExecutor (x86_64 host)
/// and future embedded ARM64 JIT backends (bbcpu-style MAP_JIT + SysV ABI bridge).
class IGuestExecutor {
 public:
  virtual ~IGuestExecutor() = default;

  [[nodiscard]] virtual ExecutorBackendKind backend_kind() const noexcept = 0;

  /// Registers a flat guest executable range (bbcpu_add_guest_code equivalent).
  virtual void register_guest_code_range(std::uint64_t guest_base, std::size_t size) noexcept = 0;

  /// Installs a SysV AMD64 -> host HLE callout thunk and optionally patches a GOT slot.
  [[nodiscard]] virtual std::expected<std::uint64_t, GuestExecutorError>
  install_nid_thunk(std::uint64_t got_slot_guest_va,
                    ps5::hle_os::HleRuntime& hle,
                    const NidThunkDesc& desc) noexcept = 0;

  /// Loads and links a guest ELF64/PRX module into shared flat virtual memory.
  [[nodiscard]] virtual std::expected<GuestLinkStats, GuestExecutorError>
  load_module(std::string_view module_name,
              const ps5::loader::LoadedImage& image,
              ps5::hle_os::HleRuntime& hle,
              const std::unordered_map<std::uint64_t, std::uint64_t>& prx_exports,
              std::unordered_map<std::uint64_t, std::uint64_t>* out_exports = nullptr) noexcept = 0;

  /// Enters guest code at `(module_index, vaddr)` with SysV args (bbcpu_call equivalent).
  [[nodiscard]] virtual std::expected<std::int64_t, GuestExecutorError>
  call_module_vaddr(std::size_t module_index,
                    std::uint64_t vaddr,
                    std::uint64_t arg0_rdi = 0,
                    std::uint64_t arg1_rsi = 0) const noexcept = 0;

  /// Maps guest dynamic memory in the shared flat address space.
  [[nodiscard]] virtual std::expected<std::uint64_t, GuestExecutorError>
  map_guest_region(std::uint64_t requested_va, std::size_t size, int prot) noexcept = 0;

  /// Translates a relocated guest virtual address to its active host VA (or identity).
  [[nodiscard]] virtual std::uint64_t translate_guest_va(std::uint64_t guest_va) const noexcept = 0;

  /// Configures guest fs: TLS base pointer (bbcpu_set_tls_displacement equivalent).
  virtual void set_tls_displacement(std::uint64_t tls_base) noexcept = 0;
  [[nodiscard]] virtual std::uint64_t tls_displacement() const noexcept = 0;

  [[nodiscard]] virtual std::size_t module_count() const noexcept = 0;
  [[nodiscard]] virtual const GuestTrapStats& trap_stats() const noexcept = 0;
  [[nodiscard]] virtual const GuestFaultInfo& last_fault() const noexcept = 0;
  [[nodiscard]] virtual const std::vector<GuestNidCallRecord>& nid_calls() const noexcept = 0;
  virtual void clear_nid_calls() noexcept = 0;
  virtual void set_live_trace(bool enabled) noexcept = 0;
  virtual void reset() noexcept = 0;
};

}  // namespace ps5::cpu_x86
