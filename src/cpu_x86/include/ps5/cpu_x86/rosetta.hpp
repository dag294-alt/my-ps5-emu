#pragma once

#include "ps5/cpu_x86/executor.hpp"
#include "ps5/hle_os/stubs.hpp"
#include "ps5/loader/elf64.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#if PS5_ENABLE_BBCPU
struct BbGuestRegs;
#endif

namespace ps5::cpu_x86 {

using RosettaError = GuestExecutorError;
using RosettaLinkStats = GuestLinkStats;
using RosettaNidCallRecord = GuestNidCallRecord;
using RosettaFaultInfo = GuestFaultInfo;
using RosettaTrapStats = GuestTrapStats;

struct RosettaCallArgs {
  std::uint64_t rdi = 0;
  std::uint64_t rsi = 0;
  std::uint64_t rdx = 0;
  std::uint64_t rcx = 0;
  std::uint64_t r8 = 0;
  std::uint64_t r9 = 0;
  std::uint64_t caller_ret_addr = 0;
  std::uint64_t stack_arg0 = 0;
};

/// Shared ELF/PRX loader and HLE state for executors using identity-mapped guest addresses.
class FlatGuestExecutor : public IGuestExecutor {
 protected:
  explicit FlatGuestExecutor(ExecutorBackendKind backend) noexcept : backend_(backend) {}

 public:
  ~FlatGuestExecutor() override;

  FlatGuestExecutor(const FlatGuestExecutor&) = delete;
  FlatGuestExecutor& operator=(const FlatGuestExecutor&) = delete;

  [[nodiscard]] static constexpr bool is_rosetta_host_build() noexcept {
#if defined(__x86_64__)
    return true;
#else
    return false;
#endif
  }

  /// Returns true if a virtual address falls inside macOS reserved / __PAGEZERO regions.
  [[nodiscard]] static constexpr bool is_reserved_macos_va(std::uint64_t va) noexcept {
    // < 4 GiB (__PAGEZERO) and high reserved macOS regions (>= 0xFE0000000).
    return va < 0x0000000100000000ULL || va >= 0x0000000FE0000000ULL;
  }

  [[nodiscard]] ExecutorBackendKind backend_kind() const noexcept override {
    return backend_;
  }

  void register_guest_code_range(std::uint64_t guest_base, std::size_t size) noexcept override;

  [[nodiscard]] std::expected<std::uint64_t, GuestExecutorError>
  install_nid_thunk(std::uint64_t got_slot_guest_va,
                    ps5::hle_os::HleRuntime& hle,
                    const NidThunkDesc& desc) noexcept override;

  /// Loads and links a single image (resets prior modules).
  [[nodiscard]] std::expected<RosettaLinkStats, RosettaError>
  load_and_link(const ps5::loader::LoadedImage& image,
                ps5::hle_os::HleRuntime& hle) noexcept;

  /// Loads and links a module into its own mmap arena, resolving PRX exports + HLE thunks.
  [[nodiscard]] std::expected<RosettaLinkStats, RosettaError>
  load_module(std::string_view module_name,
              const ps5::loader::LoadedImage& image,
              ps5::hle_os::HleRuntime& hle,
              const std::unordered_map<std::uint64_t, std::uint64_t>& prx_exports,
              std::unordered_map<std::uint64_t, std::uint64_t>* out_exports = nullptr) noexcept override;

  /// Maps a guest dynamic/flexible memory region, safely relocating away from reserved macOS VAs.
  [[nodiscard]] std::expected<std::uint64_t, RosettaError>
  map_guest_region(std::uint64_t requested_va, std::size_t size, int prot) noexcept override;

  /// Translates a previously relocated guest virtual address to its active host VA (or returns unchanged).
  [[nodiscard]] std::uint64_t translate_guest_va(std::uint64_t guest_va) const noexcept override;

  void set_tls_displacement(std::uint64_t tls_base) noexcept override;
  [[nodiscard]] std::uint64_t tls_displacement() const noexcept override { return tls_base_; }

  /// Invokes a guest virtual address relative to the most recently loaded module under Rosetta 2.
  [[nodiscard]] std::expected<std::int64_t, RosettaError>
  call_guest_entry(std::uint64_t entry_vaddr,
                   std::uint64_t arg0_rdi = 0,
                   std::uint64_t arg1_rsi = 0) const noexcept;

  /// Invokes a specific module offset (e.g., module DT_INIT or e_entry) with trap handlers active.
  [[nodiscard]] std::expected<std::int64_t, RosettaError>
  call_module_vaddr(std::size_t module_index,
                    std::uint64_t vaddr,
                    std::uint64_t arg0_rdi = 0,
                    std::uint64_t arg1_rsi = 0) const noexcept override;

  [[nodiscard]] std::uint64_t arena_base() const noexcept {
    return modules_.empty() ? 0ULL : reinterpret_cast<std::uint64_t>(modules_.back().arena);
  }

  [[nodiscard]] std::size_t module_count() const noexcept override { return modules_.size(); }
  [[nodiscard]] const RosettaTrapStats& trap_stats() const noexcept override { return trap_stats_; }
  [[nodiscard]] const RosettaFaultInfo& last_fault() const noexcept override { return last_fault_; }
  [[nodiscard]] const std::vector<RosettaNidCallRecord>& nid_calls() const noexcept override;
  void clear_nid_calls() noexcept override;
  void set_live_trace(bool enabled) noexcept override { live_trace_ = enabled; }
  void set_timeout_seconds(unsigned seconds) noexcept { timeout_seconds_ = seconds; }
  [[nodiscard]] bool is_shutting_down() const noexcept {
    return shutting_down_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool spawn_guest_thread(std::uint64_t entry,
                                        std::uint64_t arg,
                                        std::uint64_t thread_block) noexcept;
  void stop_worker_threads() noexcept;
  void dump_worker_snapshots() noexcept;
  // R300 diagnostics: host pthread of the guest main thread (0 if not running).
#if PS5_ENABLE_BBCPU
  std::uint64_t r300_main_host_tid() const noexcept { return reinterpret_cast<std::uint64_t>(main_guest_tid_); }
#else
  std::uint64_t r300_main_host_tid() const noexcept { return 0ULL; }
#endif

  void reset() noexcept override;

#if PS5_ENABLE_BBCPU
  void set_dispatch_budget(std::uint64_t budget) noexcept { dispatch_budget_ = budget; }
#endif

  // Internal dispatch helpers invoked by generated x86_64 thunks & signal handlers.
  struct ThunkSlotMeta {
    std::uint64_t nid = 0;
    std::string library_name;
    std::string raw_symbol;
    ps5::hle_os::HleStubId stub_id = ps5::hle_os::HleStubId::KernelReturnOk;
    bool has_hle = false;
    mutable std::uint64_t fast_calls = 0;
    mutable std::uint64_t first_rdi = 0;
    mutable std::uint64_t first_rsi = 0;
    mutable std::uint64_t first_caller_ret = 0;
    mutable std::uint64_t last_caller_ret = 0;
  };

  std::int64_t dispatch_thunk(const ThunkSlotMeta* meta, const RosettaCallArgs* args) noexcept;
  bool handle_sigsegv_internal(void* ss_void, void* fault_addr) noexcept;
  bool handle_sigill_internal(void* ss_void, void* fs_void) noexcept;
  void record_unhandled_fault_internal(int sig, void* fault_addr, const void* ss_void) noexcept;
#if PS5_ENABLE_BBCPU
  void resolve_rip_signal_safe(std::uint64_t addr,
                               std::size_t& mod_idx,
                               std::uint64_t& mod_rel) const noexcept;
#endif

 private:
  struct LoadedModule {
    std::string name;
    std::uint8_t* arena = nullptr;
    std::size_t arena_size = 0;
    std::uint8_t* thunk_page = nullptr;
    std::size_t thunk_page_size = 0;
    std::uint8_t* data_stub_page = nullptr;
    std::size_t data_stub_page_size = 0;
    std::uint64_t min_vaddr = 0;
    std::uint64_t load_bias = 0;
  };

  struct GuestDynamicRegion {
    std::uint64_t requested_va = 0;
    std::uint8_t* host_ptr = nullptr;
    std::size_t size = 0;
  };

  struct TrackedGuestThread {
    pthread_t tid{};
    std::uint64_t inner_rel = 0ULL;
    std::atomic<bool> finished{false};
  };

  [[nodiscard]] bool supports_backend() const noexcept;
  bool ensure_tls_block() noexcept;
#if PS5_ENABLE_BBCPU
  static int dispatch_bbcpu_trap(::BbGuestRegs* regs) noexcept;
  [[nodiscard]] bool acquire_bbcpu() noexcept;
  bool owns_bbcpu_ = false;
  std::uint64_t dispatch_budget_ = 3'000'000;
  std::unordered_map<std::uint64_t, const ThunkSlotMeta*> bbcpu_thunks_;
  mutable pthread_t main_guest_tid_{};
  mutable std::atomic<bool> main_guest_active_{false};
#endif
  const ExecutorBackendKind backend_;
  std::expected<std::int64_t, RosettaError>
  invoke_host_addr(std::uint64_t host_addr, std::uint64_t arg0_rdi, std::uint64_t arg1_rsi) const noexcept;

  std::vector<LoadedModule> modules_;
  std::vector<GuestCodeRange> registered_code_ranges_;
  std::vector<std::pair<std::uint8_t*, std::size_t>> standalone_thunk_pages_;
  std::deque<ThunkSlotMeta> thunk_metas_;
  mutable std::mutex regions_mu_;
  std::vector<GuestDynamicRegion> guest_regions_;
  mutable std::mutex threads_mu_;
  mutable std::vector<std::shared_ptr<TrackedGuestThread>> worker_threads_;
  std::atomic<bool> shutting_down_{false};
  std::uint8_t* tls_alloc_ = nullptr;
  std::size_t tls_alloc_size_ = 0;
  std::uint64_t tls_base_ = 0;
  std::uint8_t* guest_stack_alloc_ = nullptr;
  std::size_t guest_stack_size_ = 0;
  std::uint8_t* stack_tramp_page_ = nullptr;
  std::size_t stack_tramp_size_ = 0;
  ps5::hle_os::HleRuntime* bound_hle_ = nullptr;

  mutable std::mutex nid_mu_;
  mutable std::vector<RosettaNidCallRecord> nid_calls_;
  mutable std::unordered_map<std::uint64_t, std::size_t> nid_to_record_idx_;
  mutable RosettaTrapStats trap_stats_{};
  mutable RosettaFaultInfo last_fault_{};
  bool live_trace_ = false;
  unsigned timeout_seconds_ = 0U;
};

class RosettaExecutor final : public FlatGuestExecutor {
 public:
  RosettaExecutor() noexcept : FlatGuestExecutor(ExecutorBackendKind::Rosetta2X86_64) {}
};

#if PS5_ENABLE_BBCPU
class BbcpuExecutor final : public FlatGuestExecutor {
 public:
  BbcpuExecutor() noexcept : FlatGuestExecutor(ExecutorBackendKind::Arm64JitBbcpu) {}
};
#endif

}  // namespace ps5::cpu_x86
