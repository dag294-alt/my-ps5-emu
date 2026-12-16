#include "ps5/cpu_x86/rosetta.hpp"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#if PS5_ENABLE_BBCPU
#include <execinfo.h>
#include "cpu/bbcpu.h"
#include "ps5/hle_os/agc_register_defaults.hpp"
#endif

#if defined(__x86_64__)
#include <mach/i386/_structs.h>
#include <sys/ucontext.h>
#endif

extern "C" __attribute__((weak)) void ps5_reproj_watch_update(std::uint64_t /*base*/,
                                                              std::uint32_t /*w*/,
                                                              std::uint32_t /*h*/) noexcept {}
extern "C" __attribute__((weak)) std::uint64_t ps5_reproj_producer_count() noexcept { return 0ULL; }
extern "C" __attribute__((weak)) void ps5_reproj_dump_typea_snap(std::uint64_t /*r13_base*/,
                                                                 std::uint32_t /*rw*/,
                                                                 std::uint32_t /*rh*/) noexcept {}

namespace ps5::cpu_x86 {
namespace {

#if defined(__aarch64__)
constexpr std::size_t kPageSize = 16384U;
#else
constexpr std::size_t kPageSize = 4096U;
#endif
constexpr std::size_t kTlsAllocBytes = 2U * 1024U * 1024U;  // 2 MiB window (+/- 1 MiB around TP)
constexpr std::size_t kGuestStackBytes = 8U * 1024U * 1024U;  // 8 MiB dedicated guest stack
constexpr std::size_t kSharedDispatchReserve = 64U;
constexpr std::size_t kThunkStride = 32U;
constexpr std::size_t kDataStubStride = 64U;

#if PS5_ENABLE_BBCPU
std::atomic_flag bbcpu_owned;
thread_local FlatGuestExecutor* active_bbcpu = nullptr;
thread_local bool g_bbcpu_worker_exit = false;
thread_local std::uint64_t g_bbcpu_last_caller_ret = 0ULL;
thread_local std::uint64_t g_bbcpu_last_nid = 0ULL;
thread_local bool g_bbcpu_in_hle = false;
thread_local bool g_bbcpu_is_main_thread = false;
#endif
thread_local std::uint64_t g_worker_inner_rel = 0ULL;
thread_local bool g_worker_thread_active = false;

std::size_t align_up(std::size_t value, std::size_t align) noexcept {
  return (value + align - 1U) & ~(align - 1U);
}

bool init_variant2_tls_window(std::uint8_t*& out_alloc,
                              std::size_t& out_size,
                              std::uint64_t& out_base) noexcept {
  void* mem = mmap(nullptr, kTlsAllocBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (mem == MAP_FAILED) {
    return false;
  }
  out_alloc = static_cast<std::uint8_t*>(mem);
  out_size = kTlsAllocBytes;
  out_base = reinterpret_cast<std::uint64_t>(out_alloc) + (kTlsAllocBytes / 2U);
  // Variant II x86_64 TCB: [+0x00] self-pointer (TP), [+0x08] DTV ptr, [+0x28] stack_chk_guard.
  const std::uint64_t dtv_addr = out_base + 0x100ULL;
  const std::uint64_t canary = 0xCAFEBABEDEADBEEFULL;
  std::memcpy(reinterpret_cast<void*>(out_base + 0x00ULL), &out_base, sizeof(out_base));
  std::memcpy(reinterpret_cast<void*>(out_base + 0x08ULL), &dtv_addr, sizeof(dtv_addr));
  std::memcpy(reinterpret_cast<void*>(out_base + 0x28ULL), &canary, sizeof(canary));
  const std::uint64_t dtv_gen = 1ULL;
  const std::uint64_t dtv_mod0 = out_base - 0x4000ULL;
  std::memcpy(reinterpret_cast<void*>(dtv_addr + 0x00ULL), &dtv_gen, sizeof(dtv_gen));
  std::memcpy(reinterpret_cast<void*>(dtv_addr + 0x08ULL), &dtv_mod0, sizeof(dtv_mod0));
  return true;
}

struct ThreadTlsWindow {
  std::uint8_t* alloc = nullptr;
  std::size_t size = 0;
  std::uint64_t base = 0;

  ~ThreadTlsWindow() {
    if (alloc != nullptr && size != 0U) {
      (void)munmap(alloc, size);
    }
  }
};

#if defined(__x86_64__) || PS5_ENABLE_BBCPU
constexpr std::size_t kWorkerGuestStackBytes = 4U * 1024U * 1024U;
#endif
thread_local ThreadTlsWindow g_thread_tls{};

#if defined(__x86_64__)

extern "C" std::int64_t rosetta_hle_dispatch_entry(const FlatGuestExecutor::ThunkSlotMeta* meta,
                                                   const RosettaCallArgs* args) noexcept;

FlatGuestExecutor* g_active_rosetta_executor = nullptr;
std::atomic<std::uint64_t> g_prng_state{0x9E3779B97F4A7C15ULL};

struct SignalContextState {
  bool active = false;
  sigjmp_buf recovery_jmp{};
  FlatGuestExecutor* executor = nullptr;
};

thread_local SignalContextState g_signal_state{};

std::uint64_t next_random_u64() noexcept {
  std::uint64_t x = g_prng_state.load(std::memory_order_relaxed);
  for (;;) {
    std::uint64_t z = x + 0x9E3779B97F4A7C15ULL;
    if (g_prng_state.compare_exchange_weak(x, z, std::memory_order_relaxed)) {
      z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
      z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
      return z ^ (z >> 31U);
    }
  }
}

void emit_shared_dispatcher(std::uint8_t* dst, std::uint64_t c_dispatch_fn) noexcept {
  // System V AMD64 entry after per-slot trampoline jmp:
  //   rsp is 8 mod 16 (caller retaddr on top of stack).
  //   r10 = const ThunkSlotMeta*
  std::size_t i = 0;
  dst[i++] = 0x41; dst[i++] = 0x51;  // push r9
  dst[i++] = 0x41; dst[i++] = 0x50;  // push r8
  dst[i++] = 0x51;                   // push rcx
  dst[i++] = 0x52;                   // push rdx
  dst[i++] = 0x56;                   // push rsi
  dst[i++] = 0x57;                   // push rdi
  dst[i++] = 0x41; dst[i++] = 0x52;  // push r10 (7 qwords = 56B -> rsp is 0 mod 16)
  dst[i++] = 0x4C; dst[i++] = 0x89; dst[i++] = 0xD7;  // mov rdi, r10
  dst[i++] = 0x48; dst[i++] = 0x8D; dst[i++] = 0x74; dst[i++] = 0x24; dst[i++] = 0x08;  // lea rsi, [rsp+8]
  dst[i++] = 0x48; dst[i++] = 0xB8;  // movabs rax, c_dispatch_fn
  std::memcpy(dst + i, &c_dispatch_fn, sizeof(c_dispatch_fn));
  i += sizeof(c_dispatch_fn);
  dst[i++] = 0xFF; dst[i++] = 0xD0;  // call rax
  dst[i++] = 0x48; dst[i++] = 0x83; dst[i++] = 0xC4; dst[i++] = 0x38;  // add rsp, 56
  dst[i++] = 0xC3;                   // ret
  while (i < kSharedDispatchReserve) {
    dst[i++] = 0xCC;
  }
}

void emit_slot_thunk(std::uint8_t* dst, std::uint64_t meta_ptr, std::uint64_t shared_dispatch) noexcept {
  std::size_t i = 0;
  dst[i++] = 0x49; dst[i++] = 0xBA;  // movabs r10, meta_ptr
  std::memcpy(dst + i, &meta_ptr, sizeof(meta_ptr));
  i += sizeof(meta_ptr);
  dst[i++] = 0x49; dst[i++] = 0xBB;  // movabs r11, shared_dispatch
  std::memcpy(dst + i, &shared_dispatch, sizeof(shared_dispatch));
  i += sizeof(shared_dispatch);
  dst[i++] = 0x41; dst[i++] = 0xFF; dst[i++] = 0xE3;  // jmp r11
  while (i < kThunkStride) {
    dst[i++] = 0xCC;
  }
}

extern "C" std::int64_t rosetta_hle_dispatch_entry(const FlatGuestExecutor::ThunkSlotMeta* meta,
                                                   const RosettaCallArgs* args) noexcept {
  if (g_active_rosetta_executor == nullptr || meta == nullptr || args == nullptr) {
    return ps5::hle_os::kOrbisErrNotInitialized;
  }
  return g_active_rosetta_executor->dispatch_thunk(meta, args);
}

std::uint64_t read_gpr(_STRUCT_X86_THREAD_STATE64& ss, std::uint8_t idx) noexcept {
  switch (idx & 0x0FU) {
    case 0: return ss.__rax;
    case 1: return ss.__rcx;
    case 2: return ss.__rdx;
    case 3: return ss.__rbx;
    case 4: return ss.__rsp;
    case 5: return ss.__rbp;
    case 6: return ss.__rsi;
    case 7: return ss.__rdi;
    case 8: return ss.__r8;
    case 9: return ss.__r9;
    case 10: return ss.__r10;
    case 11: return ss.__r11;
    case 12: return ss.__r12;
    case 13: return ss.__r13;
    case 14: return ss.__r14;
    default: return ss.__r15;
  }
}

void write_gpr(_STRUCT_X86_THREAD_STATE64& ss, std::uint8_t idx, std::uint64_t val) noexcept {
  switch (idx & 0x0FU) {
    case 0: ss.__rax = val; break;
    case 1: ss.__rcx = val; break;
    case 2: ss.__rdx = val; break;
    case 3: ss.__rbx = val; break;
    case 4: ss.__rsp = val; break;
    case 5: ss.__rbp = val; break;
    case 6: ss.__rsi = val; break;
    case 7: ss.__rdi = val; break;
    case 8: ss.__r8 = val; break;
    case 9: ss.__r9 = val; break;
    case 10: ss.__r10 = val; break;
    case 11: ss.__r11 = val; break;
    case 12: ss.__r12 = val; break;
    case 13: ss.__r13 = val; break;
    case 14: ss.__r14 = val; break;
    default: ss.__r15 = val; break;
  }
}

std::uint8_t* xmm_ptr(_STRUCT_X86_FLOAT_STATE64& fs, std::uint8_t idx) noexcept {
  switch (idx & 0x0FU) {
    case 0: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm0.__xmm_reg);
    case 1: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm1.__xmm_reg);
    case 2: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm2.__xmm_reg);
    case 3: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm3.__xmm_reg);
    case 4: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm4.__xmm_reg);
    case 5: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm5.__xmm_reg);
    case 6: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm6.__xmm_reg);
    case 7: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm7.__xmm_reg);
    case 8: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm8.__xmm_reg);
    case 9: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm9.__xmm_reg);
    case 10: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm10.__xmm_reg);
    case 11: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm11.__xmm_reg);
    case 12: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm12.__xmm_reg);
    case 13: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm13.__xmm_reg);
    case 14: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm14.__xmm_reg);
    default: return reinterpret_cast<std::uint8_t*>(fs.__fpu_xmm15.__xmm_reg);
  }
}

void write_gpr_width(_STRUCT_X86_THREAD_STATE64& ss,
                     std::uint8_t reg,
                     std::uint64_t val,
                     std::size_t width,
                     bool has_rex) noexcept {
  if (width == 8U) {
    write_gpr(ss, reg, val);
  } else if (width == 4U) {
    write_gpr(ss, reg, static_cast<std::uint32_t>(val));
  } else if (width == 2U) {
    const std::uint64_t old = read_gpr(ss, reg);
    write_gpr(ss, reg, (old & ~0xFFFFULL) | (val & 0xFFFFULL));
  } else {
    if (!has_rex && reg >= 4U && reg <= 7U) {
      const std::uint8_t base_reg = reg - 4U;
      const std::uint64_t old = read_gpr(ss, base_reg);
      write_gpr(ss, base_reg, (old & ~0xFF00ULL) | ((val & 0xFFULL) << 8U));
    } else {
      const std::uint64_t old = read_gpr(ss, reg);
      write_gpr(ss, reg, (old & ~0xFFULL) | (val & 0xFFULL));
    }
  }
}

std::uint64_t read_gpr_width(const _STRUCT_X86_THREAD_STATE64& ss,
                             std::uint8_t reg,
                             std::size_t width,
                             bool has_rex) noexcept {
  // Cast away const solely for shared switch helper (no mutation performed).
  auto& mutable_ss = const_cast<_STRUCT_X86_THREAD_STATE64&>(ss);
  if (width == 1U && !has_rex && reg >= 4U && reg <= 7U) {
    return (read_gpr(mutable_ss, reg - 4U) >> 8U) & 0xFFULL;
  }
  const std::uint64_t v = read_gpr(mutable_ss, reg);
  if (width == 8U) {
    return v;
  }
  if (width == 4U) {
    return static_cast<std::uint32_t>(v);
  }
  if (width == 2U) {
    return static_cast<std::uint16_t>(v);
  }
  return static_cast<std::uint8_t>(v);
}

bool compute_modrm_ea(const std::uint8_t*& cursor,
                      std::uint8_t modrm,
                      bool rex_x,
                      bool rex_b,
                      _STRUCT_X86_THREAD_STATE64& ss,
                      std::size_t trailing_imm,
                      std::uint64_t& out_offset,
                      bool& out_is_rip_rel) noexcept {
  const std::uint8_t mod = (modrm >> 6U) & 0x3U;
  const std::uint8_t rm = modrm & 0x7U;
  out_is_rip_rel = false;
  if (mod == 3U) {
    return false;
  }
  std::int64_t ea = 0;
  if (rm == 4U) {
    const std::uint8_t sib = *cursor++;
    const std::uint8_t scale = 1U << ((sib >> 6U) & 0x3U);
    const std::uint8_t idx = static_cast<std::uint8_t>(((sib >> 3U) & 0x7U) | (rex_x ? 8U : 0U));
    const std::uint8_t base = static_cast<std::uint8_t>((sib & 0x7U) | (rex_b ? 8U : 0U));
    if (mod != 0U || (base & 0x7U) != 5U) {
      ea += static_cast<std::int64_t>(read_gpr(ss, base));
    }
    if (idx != 4U) {
      ea += static_cast<std::int64_t>(read_gpr(ss, idx)) * static_cast<std::int64_t>(scale);
    }
    if (mod == 0U && (base & 0x7U) == 5U) {
      std::int32_t d32 = 0;
      std::memcpy(&d32, cursor, 4U);
      cursor += 4U;
      ea += static_cast<std::int64_t>(d32);
    }
  } else if (mod == 0U && rm == 5U) {
    std::int32_t d32 = 0;
    std::memcpy(&d32, cursor, 4U);
    cursor += 4U;
    out_is_rip_rel = true;
    ea = static_cast<std::int64_t>(reinterpret_cast<std::uint64_t>(cursor) + trailing_imm) +
         static_cast<std::int64_t>(d32);
  } else {
    ea = static_cast<std::int64_t>(read_gpr(ss, static_cast<std::uint8_t>(rm | (rex_b ? 8U : 0U))));
  }

  if (mod == 1U) {
    const auto d8 = static_cast<std::int8_t>(*cursor++);
    ea += static_cast<std::int64_t>(d8);
  } else if (mod == 2U) {
    std::int32_t d32 = 0;
    std::memcpy(&d32, cursor, 4U);
    cursor += 4U;
    ea += static_cast<std::int64_t>(d32);
  }
  out_offset = static_cast<std::uint64_t>(ea);
  return true;
}

void update_flags_sub(_STRUCT_X86_THREAD_STATE64& ss,
                      std::uint64_t lhs,
                      std::uint64_t rhs,
                      std::size_t width) noexcept {
  const std::uint64_t mask = (width == 8U) ? ~0ULL : ((1ULL << (width * 8U)) - 1ULL);
  const std::uint64_t sign_bit = 1ULL << (width * 8U - 1U);
  const std::uint64_t a = lhs & mask;
  const std::uint64_t b = rhs & mask;
  const std::uint64_t res = (a - b) & mask;
  ss.__rflags &= ~((1ULL << 0U) | (1ULL << 2U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
  if (a < b) {
    ss.__rflags |= (1ULL << 0U);  // CF
  }
  if (res == 0U) {
    ss.__rflags |= (1ULL << 6U);  // ZF
  }
  if ((res & sign_bit) != 0U) {
    ss.__rflags |= (1ULL << 7U);  // SF
  }
  if (((a ^ b) & (a ^ res) & sign_bit) != 0U) {
    ss.__rflags |= (1ULL << 11U);  // OF
  }
}

void update_flags_add(_STRUCT_X86_THREAD_STATE64& ss,
                      std::uint64_t lhs,
                      std::uint64_t rhs,
                      std::size_t width) noexcept {
  const std::uint64_t mask = (width == 8U) ? ~0ULL : ((1ULL << (width * 8U)) - 1ULL);
  const std::uint64_t sign_bit = 1ULL << (width * 8U - 1U);
  const std::uint64_t a = lhs & mask;
  const std::uint64_t b = rhs & mask;
  const std::uint64_t res = (a + b) & mask;
  ss.__rflags &= ~((1ULL << 0U) | (1ULL << 2U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
  if (res < a) {
    ss.__rflags |= (1ULL << 0U);
  }
  if (res == 0U) {
    ss.__rflags |= (1ULL << 6U);
  }
  if ((res & sign_bit) != 0U) {
    ss.__rflags |= (1ULL << 7U);
  }
  if ((~(a ^ b) & (a ^ res) & sign_bit) != 0U) {
    ss.__rflags |= (1ULL << 11U);
  }
}

void update_flags_logic(_STRUCT_X86_THREAD_STATE64& ss,
                        std::uint64_t val,
                        std::size_t width) noexcept {
  const std::uint64_t mask = (width == 8U) ? ~0ULL : ((1ULL << (width * 8U)) - 1ULL);
  const std::uint64_t sign_bit = 1ULL << (width * 8U - 1U);
  const std::uint64_t res = val & mask;
  ss.__rflags &= ~((1ULL << 0U) | (1ULL << 2U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
  if (res == 0U) {
    ss.__rflags |= (1ULL << 6U);
  }
  if ((res & sign_bit) != 0U) {
    ss.__rflags |= (1ULL << 7U);
  }
}

bool read_mem_width(std::uint64_t addr, std::size_t width, std::uint64_t& out) noexcept {
  out = 0;
  std::memcpy(&out, reinterpret_cast<const void*>(addr), width);
  return true;
}

void write_mem_width(std::uint64_t addr, std::size_t width, std::uint64_t val) noexcept {
  std::memcpy(reinterpret_cast<void*>(addr), &val, width);
}

#endif  // __x86_64__
}  // namespace

FlatGuestExecutor::~FlatGuestExecutor() {
  reset();
}

bool FlatGuestExecutor::supports_backend() const noexcept {
#if PS5_ENABLE_BBCPU
  if (backend_ == ExecutorBackendKind::Arm64JitBbcpu) {
    return true;
  }
#endif
  return is_rosetta_host_build() && backend_ == ExecutorBackendKind::Rosetta2X86_64;
}

#if PS5_ENABLE_BBCPU
namespace {
// R285 (logging only, default OFF): PS5_CPU_WATCH="addr:len,addr:len,..." (hex addr, len in bytes, up to 8 ranges).
// Write-protects the host pages covering each range (only pages that are currently writable); the first write per
// page per re-arm period faults, is logged with the guest rip (module-relative) or host pc, and the page is made
// writable again. A thread re-arms every PS5_CPU_WATCH_REARM_MS (default 5 ms). PS5_CPU_WATCH_MAX caps log lines
// (default 4000). Writes to other bytes of a watched page unprotect it silently.
struct R285Range { std::uint64_t lo; std::uint64_t hi; };
R285Range g_r285_ranges[8]{};
int g_r285_nr = 0;
std::uint64_t g_r285_pages[256]{};
std::atomic<int> g_r285_armed[256]{};
int g_r285_np = 0;
std::uint64_t g_r285_pg = 16384ULL;
std::atomic<int> g_r285_lines{0};
int g_r285_max = 4000;
const FlatGuestExecutor* g_r285_exec = nullptr;

bool r285_page_writable(std::uint64_t page) noexcept {
  mach_vm_address_t addr = page;
  mach_vm_size_t size = 0;
  vm_region_basic_info_data_64_t info{};
  mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t obj = MACH_PORT_NULL;
  if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64,
                     reinterpret_cast<vm_region_info_t>(&info), &cnt, &obj) != KERN_SUCCESS) return false;
  if (addr > page) return false;  // page not mapped
  return (info.protection & VM_PROT_WRITE) != 0;
}

void r285_cpu_watch_init(const FlatGuestExecutor* exec) noexcept {
  static std::once_flag once;
  std::call_once(once, [exec] {
    const char* e = std::getenv("PS5_CPU_WATCH");
    if (e == nullptr || *e == 0) return;
    g_r285_exec = exec;
    g_r285_pg = static_cast<std::uint64_t>(getpagesize());
    if (const char* m = std::getenv("PS5_CPU_WATCH_MAX")) g_r285_max = std::atoi(m);
    const char* p = e;
    while (*p != 0 && g_r285_nr < 8) {
      char* end = nullptr;
      const std::uint64_t a = std::strtoull(p, &end, 16);
      if (end == p) break;
      std::uint64_t len = 8ULL;
      p = end;
      if (*p == ':') { len = std::strtoull(p + 1, &end, 0); p = end; }
      if (a != 0ULL && len != 0ULL) {
        g_r285_ranges[g_r285_nr++] = R285Range{a, a + len};
        for (std::uint64_t pg = a & ~(g_r285_pg - 1ULL); pg < a + len && g_r285_np < 256; pg += g_r285_pg) {
          bool dup = false;
          for (int i = 0; i < g_r285_np; ++i) dup = dup || g_r285_pages[i] == pg;
          if (!dup) g_r285_pages[g_r285_np++] = pg;
        }
      }
      while (*p == ',' || *p == ' ') ++p;
    }
    int rearm_ms = 5;
    if (const char* r = std::getenv("PS5_CPU_WATCH_REARM_MS")) rearm_ms = std::max(1, std::atoi(r));
    std::fprintf(stderr, "[r285-cpu-watch] ON ranges=%d pages=%d pg=%llu rearm_ms=%d max=%d\n", g_r285_nr, g_r285_np,
                 static_cast<unsigned long long>(g_r285_pg), rearm_ms, g_r285_max);
    std::thread([rearm_ms] {
      for (;;) {
        if (g_r285_lines.load(std::memory_order_relaxed) >= g_r285_max) {
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
          continue;
        }
        for (int i = 0; i < g_r285_np; ++i) {
          if (g_r285_armed[i].load(std::memory_order_acquire) != 0) continue;
          if (!r285_page_writable(g_r285_pages[i])) continue;
          g_r285_armed[i].store(1, std::memory_order_release);
          if (mprotect(reinterpret_cast<void*>(g_r285_pages[i]), g_r285_pg, PROT_READ) != 0) {
            g_r285_armed[i].store(0, std::memory_order_release);
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(rearm_ms));
      }
    }).detach();
  });
}

bool r285_cpu_watch_handle(siginfo_t* info, void* uctx) noexcept {
  if (g_r285_np == 0 || info == nullptr) return false;
  const auto addr = reinterpret_cast<std::uint64_t>(info->si_addr);
  const std::uint64_t page = addr & ~(g_r285_pg - 1ULL);
  int idx = -1;
  for (int i = 0; i < g_r285_np; ++i) if (g_r285_pages[i] == page) { idx = i; break; }
  if (idx < 0 || g_r285_armed[idx].load(std::memory_order_acquire) == 0) return false;
  (void)mprotect(reinterpret_cast<void*>(page), g_r285_pg, PROT_READ | PROT_WRITE);
  g_r285_armed[idx].store(0, std::memory_order_release);
  bool in_range = false;
  for (int i = 0; i < g_r285_nr; ++i) in_range = in_range || (addr >= g_r285_ranges[i].lo && addr < g_r285_ranges[i].hi);
  if (!in_range || g_r285_lines.fetch_add(1, std::memory_order_relaxed) >= g_r285_max) return true;
  std::uint64_t host_pc = 0ULL;
#if defined(__aarch64__) && defined(__APPLE__)
  if (uctx != nullptr) host_pc = static_cast<const ucontext_t*>(uctx)->uc_mcontext->__ss.__pc;
#endif
  BbGuestRegs gr{};
  const bool mapped = uctx != nullptr && bbcpu_fault_guest_regs(uctx, &gr) != 0 && gr.rip != 0ULL;
  std::size_t mm = std::numeric_limits<std::size_t>::max();
  std::uint64_t rel = mapped ? gr.rip : 0ULL;
  std::size_t cm = std::numeric_limits<std::size_t>::max();
  std::uint64_t crel = g_bbcpu_last_caller_ret;
  if (g_r285_exec != nullptr) {
    if (mapped) g_r285_exec->resolve_rip_signal_safe(gr.rip, mm, rel);
    g_r285_exec->resolve_rip_signal_safe(g_bbcpu_last_caller_ret, cm, crel);
  }
  std::uint64_t oldv = 0ULL;
  std::memcpy(&oldv, reinterpret_cast<const void*>(addr & ~7ULL), 8U);
  const auto ms = static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
  (void)dprintf(STDERR_FILENO,
                "[r285-cpu-write] t=%llu addr=%#llx old8=%#llx guest=%d rip=m%lld:0x%llx caller=m%lld:0x%llx host_pc=%#llx last_nid=0x%016llx\n",
                ms, static_cast<unsigned long long>(addr), static_cast<unsigned long long>(oldv), mapped ? 1 : 0,
                mm == std::numeric_limits<std::size_t>::max() ? -1LL : static_cast<long long>(mm),
                static_cast<unsigned long long>(rel),
                cm == std::numeric_limits<std::size_t>::max() ? -1LL : static_cast<long long>(cm),
                static_cast<unsigned long long>(crel), static_cast<unsigned long long>(host_pc),
                static_cast<unsigned long long>(g_bbcpu_last_nid));
  return true;
}

void bbcpu_fault_handler(int sig, siginfo_t* info, void* uctx) noexcept {
  if ((sig == SIGSEGV || sig == SIGBUS) && r285_cpu_watch_handle(info, uctx)) return;  // R285 CPU write watch
  if (sig == SIGBUS && uctx != nullptr && bbcpu_handle_alignment_fault(uctx)) {
    return;
  }
  std::uint64_t host_pc = 0ULL;
  std::uint64_t host_lr = 0ULL;
#if defined(__aarch64__) && defined(__APPLE__)
  if (uctx != nullptr) {
    const auto* uc = static_cast<const ucontext_t*>(uctx);
    host_pc = uc->uc_mcontext->__ss.__pc;
    host_lr = uc->uc_mcontext->__ss.__lr;
  }
#endif
  (void)dprintf(STDERR_FILENO,
                "[bbcpu-fault] sig=%d si_addr=%p host_pc=%#llx host_lr=%#llx guest_rip=%#llx\n",
                sig, info != nullptr ? info->si_addr : nullptr,
                static_cast<unsigned long long>(host_pc),
                static_cast<unsigned long long>(host_lr),
                static_cast<unsigned long long>(bbcpu_guest_rip()));
  char desc[512]{};
  if (uctx != nullptr && bbcpu_describe_fault(uctx, desc, sizeof(desc))) {
    (void)dprintf(STDERR_FILENO, "[bbcpu-fault] %s\n", desc);
  }
  // iter25: guest-side context — module-relative rip, rbp chain, raw stack return-address scan,
  // last caller ret and last HLE call, so a guest fault can be traced to its producer.
  {
    const auto* exec = active_bbcpu;
    BbGuestRegs gr{};
    const bool mapped = uctx != nullptr && bbcpu_fault_guest_regs(uctx, &gr) != 0;
    const auto res = [&](std::uint64_t a, long long& m, unsigned long long& rel) noexcept {
      std::size_t mm = std::numeric_limits<std::size_t>::max();
      std::uint64_t rr = a;
      if (exec != nullptr) exec->resolve_rip_signal_safe(a, mm, rr);
      m = mm == std::numeric_limits<std::size_t>::max() ? -1LL : static_cast<long long>(mm);
      rel = static_cast<unsigned long long>(rr);
    };
    long long m = -1; unsigned long long rel = 0;
    const std::uint64_t grip = (mapped && gr.rip != 0ULL) ? gr.rip : bbcpu_guest_rip();
    res(grip, m, rel);
    (void)dprintf(STDERR_FILENO, "[bbcpu-fault-ctx] mapped=%d rip=m%lld:0x%llx", mapped ? 1 : 0, m, rel);
    res(g_bbcpu_last_caller_ret, m, rel);
    (void)dprintf(STDERR_FILENO, " last_caller_ret=m%lld:0x%llx\n", m, rel);
    if (mapped) {
      (void)dprintf(STDERR_FILENO, "[bbcpu-fault-ctx] regs:");
      for (int i = 0; i < 16; ++i) (void)dprintf(STDERR_FILENO, " r%d=%#llx", i, static_cast<unsigned long long>(gr.r[i]));
      (void)dprintf(STDERR_FILENO, "\n");
      const std::uint64_t sp = gr.r[4];
      if (sp >= 0x10000ULL && (sp & 7ULL) == 0ULL) {
        (void)dprintf(STDERR_FILENO, "[bbcpu-fault-ctx] stack-scan (rsp=%#llx):", static_cast<unsigned long long>(sp));
        int found = 0;
        for (int i = 0; i < 512 && found < 24; ++i) {
          std::uint64_t v = 0;
          std::memcpy(&v, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(sp + 8ULL * static_cast<unsigned>(i))), 8);
          res(v, m, rel);
          if (m >= 0) {
            (void)dprintf(STDERR_FILENO, " [+%#x]m%lld:0x%llx", i * 8, m, rel);
            ++found;
          }
        }
        (void)dprintf(STDERR_FILENO, "\n");
        (void)dprintf(STDERR_FILENO, "[bbcpu-fault-ctx] stack-raw:");
        for (int i = 0; i < 48; ++i) {
          std::uint64_t v = 0;
          std::memcpy(&v, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(sp + 8ULL * static_cast<unsigned>(i))), 8);
          (void)dprintf(STDERR_FILENO, "%s%#llx", (i % 8) == 0 ? "\n  " : " ", static_cast<unsigned long long>(v));
        }
        (void)dprintf(STDERR_FILENO, "\n");
      }
    }
    char diag[192]{};
    (void)ps5::hle_os::hle_diag_format_current_thread(diag, sizeof(diag));
    (void)dprintf(STDERR_FILENO, "[bbcpu-fault-ctx] thread %s\n", diag);
  }
  void* frames[32]{};
  const int n = backtrace(frames, 32);
  if (n > 0) {
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
  }
  _exit(128 + sig);
}

// R300 (PS5_FLIP_PC_SAMPLE=1, default off): flip-thread guest PC sampler. The monitor thread sets g_r300_req, sends
// SIGUSR2 to the stuck flip thread; bbcpu_usr2_handler copies the mapped guest regs into g_r300_s and returns.
struct R300Sample {
  std::uint64_t rip = 0ULL;
  std::uint64_t r[16] = {};
  std::uint64_t host_pc = 0ULL;
  int mapped = 0;
  int in_hle = 0;
  std::uint64_t nid = 0ULL;
  const FlatGuestExecutor* exec = nullptr;
};
std::atomic<int> g_r300_req{0};
std::atomic<int> g_r300_done{0};
R300Sample g_r300_s{};

void bbcpu_usr2_handler(int /*sig*/, siginfo_t* /*info*/, void* uctx) noexcept {
  if (g_r300_req.load(std::memory_order_acquire) == 1) {  // R300 sampler request (signal-safe copy only)
    R300Sample s{};
#if defined(__aarch64__) && defined(__APPLE__)
    if (uctx != nullptr) s.host_pc = static_cast<const ucontext_t*>(uctx)->uc_mcontext->__ss.__pc;
#endif
    BbGuestRegs gr{};
    s.mapped = (uctx != nullptr && bbcpu_fault_guest_regs(uctx, &gr) != 0 && gr.rip != 0ULL) ? 1 : 0;
    s.rip = s.mapped ? gr.rip : bbcpu_guest_rip();
    for (int i = 0; i < 16; ++i) s.r[i] = s.mapped ? gr.r[i] : 0ULL;
    s.in_hle = g_bbcpu_in_hle ? 1 : 0;
    s.nid = g_bbcpu_last_nid;
    s.exec = active_bbcpu;
    g_r300_s = s;
    g_r300_req.store(0, std::memory_order_relaxed);
    g_r300_done.store(1, std::memory_order_release);
    return;
  }
  std::uint64_t host_pc = 0ULL;
  std::uint64_t host_lr = 0ULL;
#if defined(__aarch64__) && defined(__APPLE__)
  if (uctx != nullptr) {
    const auto* uc = static_cast<const ucontext_t*>(uctx);
    host_pc = uc->uc_mcontext->__ss.__pc;
    host_lr = uc->uc_mcontext->__ss.__lr;
  }
#else
  (void)uctx;
#endif
  const auto* exec = active_bbcpu;
  BbGuestRegs sampled{};
  const bool mapped = uctx && bbcpu_fault_guest_regs(uctx, &sampled) && sampled.rip;
  const std::uint64_t guest_rip = mapped ? sampled.rip : bbcpu_guest_rip();
  const std::uint64_t caller_ret = g_bbcpu_last_caller_ret;
  std::size_t rip_mod = std::numeric_limits<std::size_t>::max();
  std::uint64_t rip_rel = guest_rip;
  std::size_t caller_mod = std::numeric_limits<std::size_t>::max();
  std::uint64_t caller_rel = caller_ret;
  if (exec != nullptr) {
    exec->resolve_rip_signal_safe(guest_rip, rip_mod, rip_rel);
    exec->resolve_rip_signal_safe(caller_ret, caller_mod, caller_rel);
  }
  const auto to_signed_mod = [](std::size_t m) noexcept -> long long {
    return m == std::numeric_limits<std::size_t>::max() ? -1LL : static_cast<long long>(m);
  };
  const char* role = g_bbcpu_is_main_thread ? "main" : (g_worker_thread_active ? "worker" : "other");
  char bt_buf[256]{};
  if (mapped && exec != nullptr) {
    int pos = 0;
    std::uint64_t bp = sampled.r[5];  // rbp
    for (int fi = 0; fi < 6 && bp >= 0x10000ULL && (bp & 7ULL) == 0ULL; ++fi) {
      std::uint64_t pair[2]{};
      std::memcpy(pair, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(bp)), sizeof(pair));
      std::size_t fmod = std::numeric_limits<std::size_t>::max();
      std::uint64_t frel = pair[1];
      exec->resolve_rip_signal_safe(pair[1], fmod, frel);
      const int n = std::snprintf(bt_buf + pos, sizeof(bt_buf) - static_cast<std::size_t>(pos),
                                  "%sm%lld:0x%llx", fi == 0 ? " bt=[" : ",",
                                  to_signed_mod(fmod), static_cast<unsigned long long>(frel));
      if (n <= 0 || pos + n >= static_cast<int>(sizeof(bt_buf)) - 2) {
        break;
      }
      pos += n;
      if (pair[0] <= bp || pair[0] - bp > 0x100000ULL) {
        break;
      }
      bp = pair[0];
    }
    if (pos > 0 && pos < static_cast<int>(sizeof(bt_buf)) - 1) {
      bt_buf[pos++] = ']';
      bt_buf[pos] = '\0';
    }
  }
  char diag_buf[192]{};  // iter11: guest thread name/tid + last HLE call (PS5_SYNC_COUNTERS/PS5_TRACE_POLL)
  (void)ps5::hle_os::hle_diag_format_current_thread(diag_buf, sizeof(diag_buf));
  (void)dprintf(STDERR_FILENO,
                "    [BBCPU_SNAP] role=%s inner=0x%llx in_hle=%d rip=0x%llx (m%lld:0x%llx) "
                "caller=m%lld:0x%llx last_nid=0x%016llx rip_source=%s host_pc=0x%llx host_lr=0x%llx%s%s\n",
                role,
                static_cast<unsigned long long>(g_worker_inner_rel),
                g_bbcpu_in_hle ? 1 : 0,
                static_cast<unsigned long long>(guest_rip),
                to_signed_mod(rip_mod),
                static_cast<unsigned long long>(rip_rel),
                to_signed_mod(caller_mod),
                static_cast<unsigned long long>(caller_rel),
                static_cast<unsigned long long>(g_bbcpu_last_nid),
                mapped ? "instruction-map" : "tls",
                static_cast<unsigned long long>(host_pc),
                static_cast<unsigned long long>(host_lr),
                bt_buf, diag_buf);
}
}  // namespace

// R300 sampler (called from the app's flip-freeze monitor; normal thread context). Returns the number of pointer-like
// register values written to out_addrs (candidates for the polled address).
extern "C" int ps5_r300_flip_pc_sample(std::uint64_t host_tid, const char* tag, std::uint64_t* out_addrs, int max_addrs) noexcept {
  const char* en = std::getenv("PS5_FLIP_PC_SAMPLE");
  if (en == nullptr || en[0] != '1' || host_tid == 0ULL) return 0;
  constexpr int kN = 96;
  std::vector<R300Sample> v;
  v.reserve(kN);
  for (int i = 0; i < kN; ++i) {
    g_r300_done.store(0, std::memory_order_relaxed);
    g_r300_req.store(1, std::memory_order_release);
    if (pthread_kill(reinterpret_cast<pthread_t>(static_cast<std::uintptr_t>(host_tid)), SIGUSR2) != 0) { g_r300_req.store(0); break; }
    for (int w = 0; w < 100 && g_r300_done.load(std::memory_order_acquire) == 0; ++w) usleep(500U);
    if (g_r300_done.load(std::memory_order_acquire) == 1) v.push_back(g_r300_s);
    g_r300_req.store(0, std::memory_order_relaxed);
    usleep(4000U);
  }
  auto rd = [](std::uint64_t a, void* dst, std::size_t n) -> bool {
    if (a < 0x10000ULL) return false;
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), static_cast<mach_vm_address_t>(a), n,
                                  reinterpret_cast<mach_vm_address_t>(dst), &got) == KERN_SUCCESS && got == n;
  };
  auto resolve = [](const R300Sample& s, std::uint64_t a, long long& m, unsigned long long& rel) {
    std::size_t mm = std::numeric_limits<std::size_t>::max();
    std::uint64_t rr = a;
    if (s.exec != nullptr) s.exec->resolve_rip_signal_safe(a, mm, rr);
    m = mm == std::numeric_limits<std::size_t>::max() ? -1LL : static_cast<long long>(mm);
    rel = static_cast<unsigned long long>(rr);
  };
  std::unordered_map<std::uint64_t, int> h;
  int hle = 0, unm = 0;
  for (const auto& s : v) { ++h[s.rip]; if (s.in_hle) ++hle; if (!s.mapped) ++unm; }
  std::vector<std::pair<int, std::uint64_t>> top;
  for (const auto& [r, c] : h) top.push_back({c, r});
  std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const unsigned long long ticks10ns = static_cast<unsigned long long>(ts.tv_sec) * 100000000ULL + static_cast<unsigned long long>(ts.tv_nsec) / 10ULL;
  std::fprintf(stderr, "[r300-flip-pc] %s host=%#llx samples=%zu distinct=%zu in_hle=%d unmapped=%d now_ticks10ns=%llu mach_abs=%llu\n", tag,
               static_cast<unsigned long long>(host_tid), v.size(), top.size(), hle, unm, ticks10ns,
               static_cast<unsigned long long>(mach_absolute_time()));
  static const char* kRn[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
  for (std::size_t k = 0; k < top.size() && k < 16U; ++k) {
    const R300Sample* rep = nullptr;
    for (const auto& s : v) if (s.rip == top[k].second) { rep = &s; break; }
    long long m = -1; unsigned long long rel = 0;
    if (rep != nullptr) resolve(*rep, top[k].second, m, rel);
    std::fprintf(stderr, "[r300-flip-pc]   #%zu rip=%#llx m%lld:0x%llx n=%d mapped=%d in_hle=%d nid=%#llx\n", k,
                 static_cast<unsigned long long>(top[k].second), m, rel, top[k].first, rep ? rep->mapped : 0, rep ? rep->in_hle : 0,
                 rep ? static_cast<unsigned long long>(rep->nid) : 0ULL);
  }
  for (std::size_t k = 0; k < top.size() && k < 4U; ++k) {
    std::array<std::uint8_t, 128> code{};
    const std::uint64_t base = top[k].second - 48ULL;
    const bool ok = rd(base, code.data(), code.size());
    std::fprintf(stderr, "[r300-flip-code] rip=%#llx base=%#llx ok=%d hex=", static_cast<unsigned long long>(top[k].second),
                 static_cast<unsigned long long>(base), ok ? 1 : 0);
    for (auto b : code) std::fprintf(stderr, "%02x", b);
    std::fprintf(stderr, "\n");
  }
  int naddr = 0;
  if (!top.empty()) {
    const std::uint64_t trip = top[0].second;
    std::uint64_t mn[16], mx[16];
    for (int i = 0; i < 16; ++i) { mn[i] = ~0ULL; mx[i] = 0ULL; }
    const R300Sample* rep = nullptr;
    for (const auto& s : v) {
      if (!s.mapped) continue;
      if (rep == nullptr && s.rip == trip) rep = &s;
      for (int i = 0; i < 16; ++i) { mn[i] = std::min(mn[i], s.r[i]); mx[i] = std::max(mx[i], s.r[i]); }
    }
    if (rep != nullptr) {
      std::fprintf(stderr, "[r300-flip-regs] rip=%#llx", static_cast<unsigned long long>(trip));
      for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %s=%#llx%s", kRn[i], static_cast<unsigned long long>(rep->r[i]), mn[i] != mx[i] ? "*" : "");
      std::fprintf(stderr, "  (*=varies across samples)\n");
      for (int i = 0; i < 16; ++i) {
        if (mn[i] != mx[i]) std::fprintf(stderr, "[r300-flip-regs]   %s varies min=%#llx max=%#llx\n", kRn[i], static_cast<unsigned long long>(mn[i]), static_cast<unsigned long long>(mx[i]));
      }
      std::array<std::array<std::uint8_t, 96>, 16> a0{}, a1{};
      std::array<bool, 16> ok0{};
      for (int i = 0; i < 16; ++i) {
        const std::uint64_t p = rep->r[i];
        if (p < 0x10000ULL || p >= 0x0000800000000000ULL) continue;
        ok0[i] = rd(p - 32ULL, a0[i].data(), a0[i].size());
        if (ok0[i] && naddr < max_addrs && out_addrs != nullptr) out_addrs[naddr++] = p;
      }
      usleep(250000U);
      for (int i = 0; i < 16; ++i) {
        if (!ok0[i]) continue;
        const bool ok1 = rd(rep->r[i] - 32ULL, a1[i].data(), a1[i].size());
        std::fprintf(stderr, "[r300-flip-mem] %s=%#llx [p-32,p+64) t0=", kRn[i], static_cast<unsigned long long>(rep->r[i]));
        for (auto b : a0[i]) std::fprintf(stderr, "%02x", b);
        std::fprintf(stderr, " t+250ms=%s", ok1 ? "" : "unreadable");
        if (ok1) for (auto b : a1[i]) std::fprintf(stderr, "%02x", b);
        std::fprintf(stderr, " changed=%d\n", (ok1 && a0[i] != a1[i]) ? 1 : 0);
      }
    }
  }
  std::fflush(stderr);
  return naddr;
}

void FlatGuestExecutor::resolve_rip_signal_safe(std::uint64_t addr,
                                                std::size_t& mod_idx,
                                                std::uint64_t& mod_rel) const noexcept {
  mod_idx = std::numeric_limits<std::size_t>::max();
  mod_rel = addr;
  if (addr == 0ULL) {
    return;
  }
  const std::size_t count = modules_.size();
  const LoadedModule* mods = modules_.data();
  if (mods == nullptr) {
    return;
  }
  for (std::size_t mi = 0; mi < count; ++mi) {
    const auto base = reinterpret_cast<std::uint64_t>(mods[mi].arena);
    if (base != 0ULL && addr >= base && addr < base + mods[mi].arena_size) {
      mod_idx = mi;
      mod_rel = addr - mods[mi].load_bias;
      return;
    }
  }
}

bool FlatGuestExecutor::acquire_bbcpu() noexcept {
  if (!owns_bbcpu_ && !bbcpu_owned.test_and_set(std::memory_order_acquire)) {
    owns_bbcpu_ = true;
    bbcpu_set_stop(0);
    bbcpu_set_trap_handler(&dispatch_bbcpu_trap);
    struct sigaction sa{};
    sa.sa_sigaction = &bbcpu_fault_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO;
    (void)sigaction(SIGBUS, &sa, nullptr);
    (void)sigaction(SIGSEGV, &sa, nullptr);
    struct sigaction usr2_sa{};
    usr2_sa.sa_sigaction = &bbcpu_usr2_handler;
    sigemptyset(&usr2_sa.sa_mask);
    usr2_sa.sa_flags = SA_SIGINFO | SA_RESTART;
    (void)sigaction(SIGUSR2, &usr2_sa, nullptr);
    r285_cpu_watch_init(this);
  }
  return owns_bbcpu_;
}

constexpr std::uint64_t kBbcpuThunkMagic = 0x5448554E4B4D4554ULL;

int FlatGuestExecutor::dispatch_bbcpu_trap(BbGuestRegs* regs) noexcept {
  auto* executor = active_bbcpu;
  if (executor == nullptr) {
    return 0;
  }
  const std::uint64_t thunk_va = regs->rip - 1U;
  const ThunkSlotMeta* meta = nullptr;
  if ((thunk_va & 7ULL) == 0ULL) {
    std::uint64_t magic = 0ULL;
    std::memcpy(&magic, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(thunk_va + 16U)),
                sizeof(magic));
    if (magic == kBbcpuThunkMagic) {
      std::memcpy(&meta, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(thunk_va + 8U)),
                  sizeof(meta));
    }
  }
  if (meta == nullptr) {
    const auto thunk = executor->bbcpu_thunks_.find(thunk_va);
    if (thunk == executor->bbcpu_thunks_.end()) {
      return 0;
    }
    meta = thunk->second;
  }
  const RosettaCallArgs args{
      .rdi = regs->r[7],
      .rsi = regs->r[6],
      .rdx = regs->r[2],
      .rcx = regs->r[1],
      .r8 = regs->r[8],
      .r9 = regs->r[9],
      .caller_ret_addr = bbcpu_import_return(),
      .stack_arg0 = regs->r[4] != 0ULL ? (regs->r[4] + 8ULL) : 0ULL,
  };
  g_bbcpu_last_caller_ret = args.caller_ret_addr;
  ps5::hle_os::hle_diag_note_caller(args.caller_ret_addr, regs->r[5]);  // iter11 diag; no-op unless env set
  // gemini 31q (Claude Rounds 52/53/55 Check 1): rate-limited wait_name (rbx) + caller ([rbp+8])
  // logger for eboot+0x3f3918b (CheckGpuTimeout inside sceKernelGetProcessTimeCounter).
  if (meta != nullptr && meta->nid == 0x7e0c6731e4cd52d6ULL) {
    static std::atomic<std::uint64_t> s_check1_ret_va{0ULL};
    static std::atomic<std::uint64_t> s_check1_hits{0ULL};
    std::uint64_t target_va = s_check1_ret_va.load(std::memory_order_relaxed);
    if (target_va == 0ULL && executor->modules_.size() > 3U) {
      target_va = executor->modules_[3].load_bias + 0x3f3918bULL;
      s_check1_ret_va.store(target_va, std::memory_order_relaxed);
    }
    if (target_va != 0ULL && args.caller_ret_addr == target_va) {
      const std::uint64_t hit = s_check1_hits.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
      if (hit <= 4ULL || (hit & 0x3FFULL) == 0ULL) {
        static const auto s_t0 = std::chrono::steady_clock::now();
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - s_t0).count();
        std::uint64_t caller_ra = 0ULL;
        if (regs->r[5] >= 0x10000ULL) {
          mach_vm_size_t got = 0;
          (void)mach_vm_read_overwrite(mach_task_self(), static_cast<mach_vm_address_t>(regs->r[5] + 8ULL),
                                       sizeof(caller_ra), reinterpret_cast<mach_vm_address_t>(&caller_ra), &got);
        }
        static std::mutex s_c1_mu;
        static std::unordered_map<std::uint64_t, std::pair<std::int64_t, std::uint64_t>> s_c1_last;
        bool should_log = false;
        std::uint64_t pair_hits = 0ULL;
        {
          std::lock_guard<std::mutex> lk(s_c1_mu);
          auto& entry = s_c1_last[caller_ra];
          entry.second += (hit <= 4ULL) ? 1ULL : 1024ULL;
          pair_hits = entry.second;
          if (entry.first == 0LL || (now_ms - entry.first) >= 1000LL) {
            entry.first = now_ms;
            should_log = true;
          }
        }
        static std::uint64_t s_reproj_caller_ra = 0ULL;
        if (s_reproj_caller_ra == 0ULL && executor->modules_.size() > 3U) {
          s_reproj_caller_ra = executor->modules_[3].load_bias + 0x3e5e9c3ULL;
        }
        // gemini 33b/33f (Claude Round 107 item 3 + Round 119 item 4): track check1-wait enter/exit
        // at ~0.4ms granularity (every 1024 polls, outside the 1s log throttle) for real ms wait_ms.
        static std::uint64_t s_prev_r14 = 0ULL;
        static std::int64_t s_wait_enter_ms = 0;
        static std::int64_t s_wait_last_ms = 0;
        static std::uint64_t s_prod_at_enter = 0ULL;
        static std::uint64_t s_calls_at_enter = 0ULL;
        static std::uint64_t s_dumped_r14 = 0ULL;
        static std::uint32_t s_frame_wait_seq = 0U;
        if (s_reproj_caller_ra != 0ULL && caller_ra == s_reproj_caller_ra) {
          const std::uint64_t cur_r14 = regs->r[14];
          const std::uint64_t cur_prod = ps5_reproj_producer_count();
          if (cur_r14 != s_prev_r14) {
            if (s_prev_r14 != 0ULL) {
              const std::uint32_t wseq = ++s_frame_wait_seq;
              const std::int64_t dur_ms = std::max<std::int64_t>(0, s_wait_last_ms - s_wait_enter_ms);
              const std::uint64_t pdelta = (cur_prod >= s_prod_at_enter) ? (cur_prod - s_prod_at_enter) : 0ULL;
              const std::uint64_t cdelta = (pair_hits >= s_calls_at_enter) ? (pair_hits - s_calls_at_enter) : 0ULL;
              if (wseq <= 20U || (wseq % 10U) == 0U || dur_ms >= 50) {
                std::fprintf(stderr,
                             "[check1-frame] #%u wait_ms=%lld prod_runs=%llu poll_calls=%llu r14_prev=%#llx\n",
                             wseq, static_cast<long long>(dur_ms),
                             static_cast<unsigned long long>(pdelta),
                             static_cast<unsigned long long>(cdelta),
                             static_cast<unsigned long long>(s_prev_r14));
              }
            }
            s_prev_r14 = cur_r14;
            s_wait_enter_ms = now_ms;
            s_prod_at_enter = cur_prod;
            s_calls_at_enter = pair_hits;
          }
          s_wait_last_ms = now_ms;
        }
        if (should_log) {
          char wbuf[65] = {};
          const std::uint64_t rbx_ptr = regs->r[3];
          if (rbx_ptr >= 0x10000ULL) {
            mach_vm_size_t got = 0;
            if (mach_vm_read_overwrite(mach_task_self(), static_cast<mach_vm_address_t>(rbx_ptr),
                                       64, reinterpret_cast<mach_vm_address_t>(wbuf), &got) == KERN_SUCCESS) {
              for (std::size_t i = 0; i < 64; ++i) {
                if (wbuf[i] == '\0') break;
                if (static_cast<unsigned char>(wbuf[i]) < 32U || static_cast<unsigned char>(wbuf[i]) > 126U) {
                  wbuf[i] = '\0';
                  break;
                }
              }
            }
          }
          std::size_t cmod = 0;
          std::uint64_t crel = caller_ra;
          for (std::size_t mi = 0; mi < executor->modules_.size(); ++mi) {
            const auto base = reinterpret_cast<std::uint64_t>(executor->modules_[mi].arena);
            if (caller_ra >= base && caller_ra < base + executor->modules_[mi].arena_size) {
              cmod = mi;
              crel = caller_ra - executor->modules_[mi].load_bias;
              break;
            }
          }
          if (cmod == 3U && crel == 0x3e5e9c3ULL) {
            const std::uint64_t r13_base = regs->r[13];
            const std::uint64_t r12_cnt = regs->r[12];
            std::uint32_t rw = static_cast<std::uint32_t>(r12_cnt);
            std::uint32_t rh = 1U;
            std::uint64_t caller_rbx = 0ULL;
            if (regs->r[5] >= 0x10020ULL) {
              mach_vm_size_t got = 0;
              if (mach_vm_read_overwrite(mach_task_self(), static_cast<mach_vm_address_t>(regs->r[5] - 24ULL),
                                         sizeof(caller_rbx), reinterpret_cast<mach_vm_address_t>(&caller_rbx),
                                         &got) == KERN_SUCCESS && caller_rbx >= 0x10000ULL) {
                std::int32_t wh[2] = {0, 0};
                if (mach_vm_read_overwrite(mach_task_self(), static_cast<mach_vm_address_t>(caller_rbx),
                                           sizeof(wh), reinterpret_cast<mach_vm_address_t>(wh),
                                           &got) == KERN_SUCCESS && wh[0] > 0 && wh[1] > 0 &&
                    static_cast<std::uint64_t>(wh[0]) * static_cast<std::uint64_t>(wh[1]) == r12_cnt) {
                  rw = static_cast<std::uint32_t>(wh[0]);
                  rh = static_cast<std::uint32_t>(wh[1]);
                }
              }
            }
            if (ps5_reproj_watch_update != nullptr && r13_base >= 0x10000ULL && r12_cnt > 0ULL && r12_cnt <= (16ULL << 20U)) {
              ps5_reproj_watch_update(r13_base, rw, rh);
            }
            const std::uint64_t sent_a = (r12_cnt > 0ULL) ? (r13_base + r12_cnt * 4ULL - 4ULL) : 0ULL;
            std::uint32_t sent_v = 0U;
            if (sent_a >= 0x10000ULL) {
              mach_vm_size_t got = 0;
              (void)mach_vm_read_overwrite(mach_task_self(), static_cast<mach_vm_address_t>(sent_a),
                                           sizeof(sent_v), reinterpret_cast<mach_vm_address_t>(&sent_v), &got);
            }
            const std::uint64_t cur_r14 = regs->r[14];
            if (cur_r14 != 0ULL && cur_r14 != s_dumped_r14 && (now_ms - s_wait_enter_ms) >= 3000) {
              s_dumped_r14 = cur_r14;
              ps5_reproj_dump_typea_snap(r13_base, rw, rh);
            }
            std::fprintf(stderr,
                         "[check1-wait] elapsed_ms=%lld wait_name=\"%s\" caller=m%zu:%#llx calls=%llu r14_start=%#llx r13=%#llx wh=%ux%u sentinel=%#llx sent_val=%#08x\n",
                         static_cast<long long>(now_ms), wbuf[0] != '\0' ? wbuf : "?", cmod,
                         static_cast<unsigned long long>(crel), static_cast<unsigned long long>(pair_hits),
                         static_cast<unsigned long long>(regs->r[14]), static_cast<unsigned long long>(r13_base),
                         rw, rh, static_cast<unsigned long long>(sent_a), sent_v);
          } else {
            std::fprintf(stderr,
                         "[check1-wait] elapsed_ms=%lld wait_name=\"%s\" caller=m%zu:%#llx calls=%llu r14_start=%#llx r12=%#llx r13=%#llx r15=%#llx\n",
                         static_cast<long long>(now_ms), wbuf[0] != '\0' ? wbuf : "?", cmod,
                         static_cast<unsigned long long>(crel), static_cast<unsigned long long>(pair_hits),
                         static_cast<unsigned long long>(regs->r[14]), static_cast<unsigned long long>(regs->r[12]),
                         static_cast<unsigned long long>(regs->r[13]), static_cast<unsigned long long>(regs->r[15]));
          }
          std::fflush(stderr);
        }
      }
    }
  }
  g_bbcpu_last_nid = meta != nullptr ? meta->nid : 0ULL;
  g_bbcpu_in_hle = true;
  g_bbcpu_worker_exit = false;
  regs->r[0] = static_cast<std::uint64_t>(executor->dispatch_thunk(meta, &args));
  g_bbcpu_in_hle = false;
  if (g_bbcpu_worker_exit) {
    g_bbcpu_worker_exit = false;
    if (const std::uint64_t stop = bbcpu_current_stop(); stop != 0ULL) {
      regs->rip = stop;
    }
  }
  return 1;
}
#endif

const std::vector<RosettaNidCallRecord>& FlatGuestExecutor::nid_calls() const noexcept {
  if (live_trace_) {
    return nid_calls_;
  }
  std::lock_guard<std::mutex> lock(nid_mu_);
  nid_calls_.clear();
  nid_to_record_idx_.clear();
  for (const auto& meta : thunk_metas_) {
    const std::uint64_t cnt = __atomic_load_n(&meta.fast_calls, __ATOMIC_RELAXED);
    if (cnt == 0ULL) {
      continue;
    }
    if (const auto it = nid_to_record_idx_.find(meta.nid); it != nid_to_record_idx_.end()) {
      nid_calls_[it->second].calls += static_cast<std::size_t>(cnt);
    } else {
      auto resolve_caller = [&](std::uint64_t ret, std::size_t& mod_out, std::uint64_t& rel_out) {
        mod_out = 0;
        rel_out = ret;
        for (std::size_t mi = 0; mi < modules_.size(); ++mi) {
          const auto base = reinterpret_cast<std::uint64_t>(modules_[mi].arena);
          if (ret >= base && ret < base + modules_[mi].arena_size) {
            mod_out = mi;
            rel_out = ret - modules_[mi].load_bias;
            break;
          }
        }
      };
      std::size_t caller_mod = 0, last_mod = 0;
      std::uint64_t caller_rel = 0, last_rel = 0;
      resolve_caller(meta.first_caller_ret, caller_mod, caller_rel);
      resolve_caller(__atomic_load_n(&meta.last_caller_ret, __ATOMIC_RELAXED), last_mod, last_rel);
      nid_to_record_idx_[meta.nid] = nid_calls_.size();
      nid_calls_.push_back(RosettaNidCallRecord{
          .nid = meta.nid,
          .library_name = meta.library_name,
          .raw_symbol = meta.raw_symbol,
          .handled_by_hle = meta.has_hle,
          .calls = static_cast<std::size_t>(cnt),
          .first_rdi = meta.first_rdi,
          .first_rsi = meta.first_rsi,
          .first_caller_mod = caller_mod,
          .first_caller_rel = caller_rel,
          .last_caller_mod = last_mod,
          .last_caller_rel = last_rel,
      });
    }
  }
  return nid_calls_;
}

void FlatGuestExecutor::clear_nid_calls() noexcept {
  std::lock_guard<std::mutex> lock(nid_mu_);
  nid_calls_.clear();
  nid_to_record_idx_.clear();
  for (auto& meta : thunk_metas_) {
    __atomic_store_n(&meta.fast_calls, 0ULL, __ATOMIC_RELAXED);
  }
}

void FlatGuestExecutor::stop_worker_threads() noexcept {
  shutting_down_.store(true, std::memory_order_release);
  std::vector<std::shared_ptr<TrackedGuestThread>> threads;
  {
    std::lock_guard<std::mutex> lock(threads_mu_);
    threads.swap(worker_threads_);
  }
#if PS5_ENABLE_BBCPU
  if (backend_ == ExecutorBackendKind::Arm64JitBbcpu) {
    bbcpu_set_stop(1);
    if (bound_hle_ != nullptr) {
      bound_hle_->request_shutdown();
    }
    for (const auto& t : threads) {
      (void)pthread_join(t->tid, nullptr);
    }
    return;
  }
#endif
#if defined(__x86_64__)
  for (const auto& t : threads) {
    if (!t->finished.load(std::memory_order_acquire)) {
      for (int i = 0; i < 20 && !t->finished.load(std::memory_order_acquire); ++i) {
        usleep(1000U);
      }
      if (!t->finished.load(std::memory_order_acquire)) {
        (void)pthread_kill(t->tid, SIGUSR1);
      }
    }
    (void)pthread_join(t->tid, nullptr);
  }
#else
  (void)threads;
#endif
}

void FlatGuestExecutor::dump_worker_snapshots() noexcept {
#if defined(__x86_64__)
  if (!live_trace_) {
    return;
  }
  std::vector<std::shared_ptr<TrackedGuestThread>> threads;
  {
    std::lock_guard<std::mutex> lock(threads_mu_);
    threads = worker_threads_;
  }
  for (const auto& t : threads) {
    if (!t->finished.load(std::memory_order_acquire)) {
      (void)pthread_kill(t->tid, SIGUSR2);
      usleep(2000U);
    }
  }
#elif PS5_ENABLE_BBCPU
  if (backend_ != ExecutorBackendKind::Arm64JitBbcpu) {
    return;
  }
  if (main_guest_active_.load(std::memory_order_acquire)) {
    (void)pthread_kill(main_guest_tid_, SIGUSR2);
    usleep(5000U);
  }
  std::vector<std::shared_ptr<TrackedGuestThread>> threads;
  {
    std::lock_guard<std::mutex> lock(threads_mu_);
    threads = worker_threads_;
  }
  for (const auto& t : threads) {
    if (!t->finished.load(std::memory_order_acquire)) {
      (void)pthread_kill(t->tid, SIGUSR2);
      usleep(3000U);
    }
  }
  usleep(20000U);
#endif
}

bool FlatGuestExecutor::spawn_guest_thread(std::uint64_t entry,
                                           std::uint64_t arg,
                                           std::uint64_t thread_block) noexcept {
#if !defined(__x86_64__) && !PS5_ENABLE_BBCPU
  (void)entry;
  (void)arg;
  (void)thread_block;
  return false;
#else
  if (shutting_down_.load(std::memory_order_acquire) || entry == 0ULL) {
    return false;
  }
  const bool use_bbcpu = (backend_ == ExecutorBackendKind::Arm64JitBbcpu);
#if PS5_ENABLE_BBCPU
  if (use_bbcpu && !bbcpu_is_guest(entry)) {
    return false;
  }
#endif
  if (!use_bbcpu && stack_tramp_page_ == nullptr) {
    return false;
  }
  if (live_trace_) {
    std::size_t entry_mod = 0;
    std::uint64_t entry_rel = entry;
    for (std::size_t mi = 0; mi < modules_.size(); ++mi) {
      const auto base = reinterpret_cast<std::uint64_t>(modules_[mi].arena);
      if (entry >= base && entry < base + modules_[mi].arena_size) {
        entry_mod = mi;
        entry_rel = entry - modules_[mi].load_bias;
        break;
      }
    }
    std::uint64_t inner_fn = 0ULL;
    if (entry_rel == 0x39790e0ULL && arg >= 0x10000ULL) {
      std::memcpy(&inner_fn, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg + 0x18ULL)),
                  sizeof(inner_fn));
    }
    std::size_t inner_mod = 0;
    std::uint64_t inner_rel = inner_fn;
    if (inner_fn != 0ULL) {
      for (std::size_t mi = 0; mi < modules_.size(); ++mi) {
        const auto base = reinterpret_cast<std::uint64_t>(modules_[mi].arena);
        if (inner_fn >= base && inner_fn < base + modules_[mi].arena_size) {
          inner_mod = mi;
          inner_rel = inner_fn - modules_[mi].load_bias;
          break;
        }
      }
    }
    std::fprintf(stderr, "    [THREAD] spawn entry=m%zu:0x%llx (0x%llx) arg=0x%llx inner=m%zu:0x%llx\n",
                 entry_mod,
                 static_cast<unsigned long long>(entry_rel),
                 static_cast<unsigned long long>(entry),
                 static_cast<unsigned long long>(arg),
                 inner_mod,
                 static_cast<unsigned long long>(inner_rel));
  }
  auto tracker = std::make_shared<TrackedGuestThread>();
  struct WorkerLaunchArgs {
    FlatGuestExecutor* exec = nullptr;
    std::uint64_t entry = 0ULL;
    std::uint64_t arg = 0ULL;
    std::uint64_t thread_block = 0ULL;
    std::uint64_t inner_rel = 0ULL;
    std::shared_ptr<TrackedGuestThread> tracker;
  };
  std::uint64_t tracked_rel = entry;
  for (std::size_t mi = 0; mi < modules_.size(); ++mi) {
    const auto base = reinterpret_cast<std::uint64_t>(modules_[mi].arena);
    if (entry >= base && entry < base + modules_[mi].arena_size) {
      tracked_rel = entry - modules_[mi].load_bias;
      break;
    }
  }
  if (tracked_rel == 0x39790e0ULL && arg >= 0x10000ULL) {
    std::uint64_t inner_fn = 0ULL;
    std::memcpy(&inner_fn, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg + 0x18ULL)),
                sizeof(inner_fn));
    for (std::size_t mi = 0; mi < modules_.size(); ++mi) {
      const auto base = reinterpret_cast<std::uint64_t>(modules_[mi].arena);
      if (inner_fn >= base && inner_fn < base + modules_[mi].arena_size) {
        tracked_rel = inner_fn - modules_[mi].load_bias;
        break;
      }
    }
  }
  tracker->inner_rel = tracked_rel;
  auto* ctx = new WorkerLaunchArgs{this, entry, arg, thread_block, tracked_rel, tracker};
  auto worker_fn = [](void* raw) -> void* {
    std::unique_ptr<WorkerLaunchArgs> launch(static_cast<WorkerLaunchArgs*>(raw));
    auto* exec = launch->exec;
    g_worker_inner_rel = launch->inner_rel;
#if defined(__x86_64__)
    std::array<std::uint8_t, 65536> alt_stack_mem{};
    stack_t alt_ss{};
    alt_ss.ss_sp = alt_stack_mem.data();
    alt_ss.ss_size = alt_stack_mem.size();
    alt_ss.ss_flags = 0;
    stack_t old_alt_ss{};
    const bool alt_ok = (sigaltstack(&alt_ss, &old_alt_ss) == 0);
#endif
    {
      sigset_t unblock{};
      sigemptyset(&unblock);
      sigaddset(&unblock, SIGUSR1);
      sigaddset(&unblock, SIGUSR2);
      (void)pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
    }

    ps5::hle_os::HleRuntime::set_thread_pthread_self(launch->thread_block);

    if (!init_variant2_tls_window(g_thread_tls.alloc, g_thread_tls.size, g_thread_tls.base)) {
#if defined(__x86_64__)
      if (alt_ok) {
        old_alt_ss.ss_flags = SS_DISABLE;
        (void)sigaltstack(&old_alt_ss, nullptr);
      }
#endif
      launch->tracker->finished.store(true, std::memory_order_release);
      return nullptr;
    }
    void* stack_mem = mmap(nullptr, kWorkerGuestStackBytes, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack_mem == MAP_FAILED) {
#if defined(__x86_64__)
      if (alt_ok) {
        old_alt_ss.ss_flags = SS_DISABLE;
        (void)sigaltstack(&old_alt_ss, nullptr);
      }
#endif
      launch->tracker->finished.store(true, std::memory_order_release);
      return nullptr;
    }

#if PS5_ENABLE_BBCPU
    if (exec->backend_ == ExecutorBackendKind::Arm64JitBbcpu) {
      if (!exec->shutting_down_.load(std::memory_order_acquire)) {
        g_worker_thread_active = true;
        active_bbcpu = exec;
        bbcpu_set_thread_pointer(g_thread_tls.base);
        const std::uint64_t args[1] = {launch->arg};
        (void)bbcpu_call_on_stack(launch->entry, 1, args, stack_mem, kWorkerGuestStackBytes);
        bbcpu_set_thread_pointer(0);
        active_bbcpu = nullptr;
        g_worker_thread_active = false;
      }
    } else
#endif
    {
#if defined(__x86_64__)
      g_worker_thread_active = true;
      g_signal_state.active = true;
      g_signal_state.executor = exec;
      if (sigsetjmp(g_signal_state.recovery_jmp, 1) == 0) {
        using StackSwitchFn = std::int64_t (*)(std::uint64_t fn,
                                               std::uint64_t arg0,
                                               std::uint64_t arg1,
                                               std::uint64_t stack_top);
        const std::uint64_t stack_top =
            (reinterpret_cast<std::uint64_t>(stack_mem) + kWorkerGuestStackBytes - 0x10000U) & ~0xFULL;
        (void)reinterpret_cast<StackSwitchFn>(exec->stack_tramp_page_)(
            launch->entry, launch->arg, 0ULL, stack_top);
      }
      g_signal_state.active = false;
      g_signal_state.executor = nullptr;
      g_worker_thread_active = false;
#endif
    }
    (void)munmap(stack_mem, kWorkerGuestStackBytes);
#if defined(__x86_64__)
    if (alt_ok) {
      old_alt_ss.ss_flags = SS_DISABLE;
      (void)sigaltstack(&old_alt_ss, nullptr);
    }
#endif
    launch->tracker->finished.store(true, std::memory_order_release);
    return nullptr;
  };

  std::lock_guard<std::mutex> lock(threads_mu_);
  if (shutting_down_.load(std::memory_order_acquire)) {
    delete ctx;
    return false;
  }
  pthread_t tid{};
  if (pthread_create(&tid, nullptr, +worker_fn, ctx) != 0) {
    delete ctx;
    return false;
  }
  tracker->tid = tid;
  worker_threads_.push_back(std::move(tracker));
  return true;
#endif
}

void FlatGuestExecutor::reset() noexcept {
  stop_worker_threads();
#if PS5_ENABLE_BBCPU
  if (owns_bbcpu_) {
    ps5::hle_os::set_agc_cb_callback_hook(nullptr, nullptr);
    bbcpu_clear_guest_code();
    bbcpu_thunks_.clear();
    owns_bbcpu_ = false;
    bbcpu_owned.clear(std::memory_order_release);
  }
#endif
  for (auto& mod : modules_) {
    if (mod.arena != nullptr) {
      (void)munmap(mod.arena, mod.arena_size);
    }
    if (mod.thunk_page != nullptr) {
      (void)munmap(mod.thunk_page, mod.thunk_page_size);
    }
    if (mod.data_stub_page != nullptr) {
      (void)munmap(mod.data_stub_page, mod.data_stub_page_size);
    }
  }
  modules_.clear();
  registered_code_ranges_.clear();
  for (const auto& slab : standalone_thunk_pages_) {
    if (slab.first != nullptr) {
      (void)munmap(slab.first, slab.second);
    }
  }
  standalone_thunk_pages_.clear();
  thunk_metas_.clear();
  {
    std::lock_guard<std::mutex> lock(regions_mu_);
    for (const auto& reg : guest_regions_) {
      if (reg.host_ptr != nullptr) {
        (void)munmap(reg.host_ptr, reg.size);
      }
    }
    guest_regions_.clear();
  }
  if (tls_alloc_ != nullptr) {
    (void)munmap(tls_alloc_, tls_alloc_size_);
    tls_alloc_ = nullptr;
    tls_alloc_size_ = 0;
  }
  tls_base_ = 0;
  if (guest_stack_alloc_ != nullptr) {
    (void)munmap(guest_stack_alloc_, guest_stack_size_);
    guest_stack_alloc_ = nullptr;
    guest_stack_size_ = 0;
  }
  if (stack_tramp_page_ != nullptr) {
    (void)munmap(stack_tramp_page_, stack_tramp_size_);
    stack_tramp_page_ = nullptr;
    stack_tramp_size_ = 0;
  }
  bound_hle_ = nullptr;
  {
    std::lock_guard<std::mutex> lock(nid_mu_);
    nid_calls_.clear();
    nid_to_record_idx_.clear();
  }
  trap_stats_ = {};
  last_fault_ = {};
  shutting_down_.store(false, std::memory_order_release);
}

void FlatGuestExecutor::register_guest_code_range(std::uint64_t guest_base, std::size_t size) noexcept {
  if (size > 0U) {
#if PS5_ENABLE_BBCPU
    if (backend_ == ExecutorBackendKind::Arm64JitBbcpu) {
      if (acquire_bbcpu()) {
        bbcpu_add_guest_code(guest_base, size);
      }
      return;
    }
#endif
    registered_code_ranges_.push_back(GuestCodeRange{.guest_base = guest_base, .size = size});
  }
}

void FlatGuestExecutor::set_tls_displacement(std::uint64_t tls_base) noexcept {
  tls_base_ = tls_base;
  trap_stats_.tls_base = tls_base;
}

std::expected<std::uint64_t, GuestExecutorError>
FlatGuestExecutor::install_nid_thunk(std::uint64_t got_slot_guest_va,
                                   ps5::hle_os::HleRuntime& hle,
                                   const NidThunkDesc& desc) noexcept {
#if !defined(__x86_64__) && !PS5_ENABLE_BBCPU
  (void)got_slot_guest_va;
  (void)hle;
  (void)desc;
  return std::unexpected(GuestExecutorError::NotX86HostProcess);
#else
  if (!supports_backend()) {
    return std::unexpected(GuestExecutorError::NotX86HostProcess);
  }
#if PS5_ENABLE_BBCPU
  if (!acquire_bbcpu()) {
    return std::unexpected(GuestExecutorError::BackendBusy);
  }
#endif
  bound_hle_ = &hle;
  void* raw_page = mmap(nullptr, kPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (raw_page == MAP_FAILED) {
    return std::unexpected(GuestExecutorError::ArenaAllocationFailed);
  }
  auto* page = static_cast<std::uint8_t*>(raw_page);
#if defined(__x86_64__)
  emit_shared_dispatcher(page, reinterpret_cast<std::uint64_t>(&rosetta_hle_dispatch_entry));
#endif

  ThunkSlotMeta meta;
  meta.nid = desc.nid;
  meta.library_name = std::string(desc.library_name);
  meta.raw_symbol = std::string(desc.raw_symbol);
  meta.stub_id = desc.stub_id;
  meta.has_hle = desc.has_hle;
  thunk_metas_.push_back(std::move(meta));
  const auto* meta_ptr = &thunk_metas_.back();

  std::uint8_t* thunk = page + kSharedDispatchReserve;
#if defined(__x86_64__)
  emit_slot_thunk(thunk,
                  reinterpret_cast<std::uint64_t>(meta_ptr),
                  reinterpret_cast<std::uint64_t>(page));
#else
  thunk[0] = 0xCC;  // INT3: call the registered HLE handler.
  thunk[1] = 0xC3;  // RET: resume the guest caller.
  std::memcpy(thunk + 8, &meta_ptr, sizeof(meta_ptr));
  std::memcpy(thunk + 16, &kBbcpuThunkMagic, sizeof(kBbcpuThunkMagic));
#endif
  const int prot = is_rosetta_host_build() ? PROT_READ | PROT_EXEC : PROT_READ;
  if (mprotect(page, kPageSize, prot) != 0) {
    thunk_metas_.pop_back();
    (void)munmap(page, kPageSize);
    return std::unexpected(GuestExecutorError::ProtectionFailed);
  }
  standalone_thunk_pages_.emplace_back(page, kPageSize);
  const std::uint64_t thunk_va = reinterpret_cast<std::uint64_t>(thunk);
#if PS5_ENABLE_BBCPU
  bbcpu_thunks_.emplace(thunk_va, meta_ptr);
  bbcpu_add_guest_code(thunk_va, 2);
#endif
  if (got_slot_guest_va != 0ULL) {
    const std::uint64_t host_slot = translate_guest_va(got_slot_guest_va);
    std::memcpy(reinterpret_cast<void*>(host_slot), &thunk_va, sizeof(thunk_va));
  }
  return thunk_va;
#endif
}

bool FlatGuestExecutor::ensure_tls_block() noexcept {
  if (tls_alloc_ != nullptr) {
    return true;
  }
  if (!init_variant2_tls_window(tls_alloc_, tls_alloc_size_, tls_base_)) {
    return false;
  }
  trap_stats_.tls_base = tls_base_;

#if defined(__x86_64__)
  std::uint64_t seed = 0;
  arc4random_buf(&seed, sizeof(seed));
  if (seed != 0ULL) {
    g_prng_state.store(seed, std::memory_order_relaxed);
  }
#endif

  if (guest_stack_alloc_ == nullptr) {
    void* gs = mmap(nullptr, kGuestStackBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (gs == MAP_FAILED) {
      return false;
    }
    guest_stack_alloc_ = static_cast<std::uint8_t*>(gs);
    guest_stack_size_ = kGuestStackBytes;
  }
  if (is_rosetta_host_build() && stack_tramp_page_ == nullptr) {
    void* st = mmap(nullptr, kPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (st == MAP_FAILED) {
      return false;
    }
    auto* p = static_cast<std::uint8_t*>(st);
#if defined(__x86_64__)
    // call_on_guest_stack(fn=rdi, arg0=rsi, arg1=rdx, stack_top=rcx)
    const std::array<std::uint8_t, 25> tramp = {
        0x55,                    // push rbp
        0x48, 0x89, 0xE5,        // mov rbp, rsp
        0x48, 0x89, 0xCC,        // mov rsp, rcx
        0x48, 0x89, 0xF8,        // mov rax, rdi
        0x48, 0x89, 0xF7,        // mov rdi, rsi
        0x48, 0x89, 0xD6,        // mov rsi, rdx
        0x31, 0xD2,              // xor edx, edx
        0x31, 0xC9,              // xor ecx, ecx
        0xFF, 0xD0,              // call rax
        0x48, 0x89, 0xEC,        // mov rsp, rbp
    };
    std::memcpy(p, tramp.data(), tramp.size());
    p[25] = 0x5DU;  // pop rbp
    p[26] = 0xC3U;  // ret
#else
    std::memset(p, 0, kPageSize);
#endif
    if (mprotect(p, kPageSize, PROT_READ | PROT_EXEC) != 0) {
      (void)munmap(p, kPageSize);
      return false;
    }
    stack_tramp_page_ = p;
    stack_tramp_size_ = kPageSize;
  }
  return true;
}

std::expected<std::uint64_t, RosettaError>
FlatGuestExecutor::map_guest_region(std::uint64_t requested_va, std::size_t size, int prot) noexcept {
  if (!supports_backend()) {
    return std::unexpected(RosettaError::NotX86HostProcess);
  }
  if (size == 0U) {
    return std::unexpected(RosettaError::EmptyImage);
  }
  const std::size_t aligned_sz = align_up(size, kPageSize);
  void* mapped = MAP_FAILED;
  bool relocated = false;

  if (requested_va != 0ULL && !is_reserved_macos_va(requested_va)) {
    void* hint = reinterpret_cast<void*>(requested_va & ~(static_cast<std::uint64_t>(kPageSize) - 1U));
    // Never pass MAP_FIXED so host stacks/Rosetta/dyld regions cannot be clobbered.
    mapped = mmap(hint, aligned_sz, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapped != MAP_FAILED && reinterpret_cast<std::uint64_t>(mapped) != reinterpret_cast<std::uint64_t>(hint)) {
      relocated = true;
    }
  } else {
    mapped = mmap(nullptr, aligned_sz, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
    relocated = (requested_va != 0ULL);
  }

  if (mapped == MAP_FAILED) {
    return std::unexpected(RosettaError::ArenaAllocationFailed);
  }

  const std::uint64_t host_va = reinterpret_cast<std::uint64_t>(mapped);
  {
    std::lock_guard<std::mutex> lock(regions_mu_);
    if (relocated) {
      ++trap_stats_.relocated_regions;
    }
    guest_regions_.push_back(GuestDynamicRegion{
        .requested_va = requested_va,
        .host_ptr = static_cast<std::uint8_t*>(mapped),
        .size = aligned_sz,
    });
  }
  return host_va;
}

std::uint64_t FlatGuestExecutor::translate_guest_va(std::uint64_t guest_va) const noexcept {
  std::lock_guard<std::mutex> lock(regions_mu_);
  for (const auto& reg : guest_regions_) {
    if (reg.requested_va != 0ULL && guest_va >= reg.requested_va &&
        guest_va < reg.requested_va + reg.size) {
      return reinterpret_cast<std::uint64_t>(reg.host_ptr) + (guest_va - reg.requested_va);
    }
  }
  return guest_va;
}

std::int64_t FlatGuestExecutor::dispatch_thunk(const ThunkSlotMeta* meta,
                                             const RosettaCallArgs* args) noexcept {
  if (meta == nullptr || args == nullptr) {
    return ps5::hle_os::kOrbisErrInvalidArg;
  }
  if (!live_trace_) {
    const std::uint64_t prev = __atomic_fetch_add(&meta->fast_calls, 1ULL, __ATOMIC_RELAXED);
    if (prev == 0ULL) {
      meta->first_rdi = args->rdi;
      meta->first_rsi = args->rsi;
      meta->first_caller_ret = args->caller_ret_addr;
    }
    __atomic_store_n(&meta->last_caller_ret, args->caller_ret_addr, __ATOMIC_RELAXED);
  } else {
    std::lock_guard<std::mutex> lock(nid_mu_);
    if (const auto it = nid_to_record_idx_.find(meta->nid); it != nid_to_record_idx_.end()) {
      const auto cnt = ++nid_calls_[it->second].calls;
      if (cnt == 1000000U) {
        std::size_t caller_mod = 0;
        std::uint64_t caller_rel = args->caller_ret_addr;
        for (std::size_t mi = 0; mi < modules_.size(); ++mi) {
          const auto base = reinterpret_cast<std::uint64_t>(modules_[mi].arena);
          if (args->caller_ret_addr >= base && args->caller_ret_addr < base + modules_[mi].arena_size) {
            caller_mod = mi;
            caller_rel = args->caller_ret_addr - modules_[mi].load_bias;
            break;
          }
        }
        std::fprintf(stderr, "    [LOOP] %s NID=0x%016llx (%s) hit 1000000 calls caller=m%zu:0x%llx rdi=0x%llx rsi=0x%llx\n",
                     meta->library_name.c_str(),
                     static_cast<unsigned long long>(meta->nid),
                     meta->raw_symbol.c_str(),
                     caller_mod,
                     static_cast<unsigned long long>(caller_rel),
                     static_cast<unsigned long long>(args->rdi),
                     static_cast<unsigned long long>(args->rsi));
      }
    } else {
      nid_to_record_idx_[meta->nid] = nid_calls_.size();
      std::size_t caller_mod = 0;
      std::uint64_t caller_rel = args->caller_ret_addr;
      for (std::size_t mi = 0; mi < modules_.size(); ++mi) {
        const auto base = reinterpret_cast<std::uint64_t>(modules_[mi].arena);
        if (args->caller_ret_addr >= base && args->caller_ret_addr < base + modules_[mi].arena_size) {
          caller_mod = mi;
          caller_rel = args->caller_ret_addr - modules_[mi].load_bias;
          break;
        }
      }
      nid_calls_.push_back(RosettaNidCallRecord{
          .nid = meta->nid,
          .library_name = meta->library_name,
          .raw_symbol = meta->raw_symbol,
          .handled_by_hle = meta->has_hle,
          .calls = 1U,
          .first_rdi = args->rdi,
          .first_rsi = args->rsi,
          .first_caller_mod = caller_mod,
          .first_caller_rel = caller_rel,
      });
      std::fprintf(stderr, "    [LIVE] %s NID=0x%016llx (%s) caller=m%zu:0x%llx rdi=0x%llx rsi=0x%llx rdx=0x%llx rcx=0x%llx r8=0x%llx r9=0x%llx [%s]\n",
                   meta->library_name.c_str(),
                   static_cast<unsigned long long>(meta->nid),
                   meta->raw_symbol.c_str(),
                   caller_mod,
                   static_cast<unsigned long long>(caller_rel),
                   static_cast<unsigned long long>(args->rdi),
                   static_cast<unsigned long long>(args->rsi),
                   static_cast<unsigned long long>(args->rdx),
                   static_cast<unsigned long long>(args->rcx),
                   static_cast<unsigned long long>(args->r8),
                   static_cast<unsigned long long>(args->r9),
                   meta->has_hle ? "HLE" : "TRACE-STUB");
    }
  }

  if (!meta->has_hle || bound_hle_ == nullptr) {
    return ps5::hle_os::kOrbisOk;
  }
  const std::uint64_t* stack_args_ptr =
      is_rosetta_host_build()
          ? &args->stack_arg0
          : (args->stack_arg0 != 0ULL
                 ? reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(args->stack_arg0))
                 : nullptr);
  const std::uint64_t* prev_stack =
      ps5::hle_os::HleRuntime::swap_thread_guest_stack_args(stack_args_ptr);
  const auto res = bound_hle_->invoke(meta->stub_id, args->rdi, args->rsi, args->rdx,
                                      args->rcx, args->r8, args->r9);
  (void)ps5::hle_os::HleRuntime::swap_thread_guest_stack_args(prev_stack);
  return res.has_value() ? *res : ps5::hle_os::kOrbisErrNotInitialized;
}

std::expected<RosettaLinkStats, RosettaError>
FlatGuestExecutor::load_and_link(const ps5::loader::LoadedImage& image,
                               ps5::hle_os::HleRuntime& hle) noexcept {
  reset();
  return load_module("main", image, hle, {}, nullptr);
}

std::expected<RosettaLinkStats, RosettaError>
FlatGuestExecutor::load_module(std::string_view module_name,
                             const ps5::loader::LoadedImage& image,
                             ps5::hle_os::HleRuntime& hle,
                             const std::unordered_map<std::uint64_t, std::uint64_t>& prx_exports,
                             std::unordered_map<std::uint64_t, std::uint64_t>* out_exports) noexcept {
  if (!supports_backend()) {
    return std::unexpected(RosettaError::NotX86HostProcess);
  }
  if (image.segments.empty()) {
    return std::unexpected(RosettaError::EmptyImage);
  }
#if PS5_ENABLE_BBCPU
  if (!acquire_bbcpu()) {
    return std::unexpected(RosettaError::BackendBusy);
  }
#endif
  if (!ensure_tls_block()) {
    return std::unexpected(RosettaError::ArenaAllocationFailed);
  }

  bound_hle_ = &hle;
  bound_hle_->host_pointers_valid = true;
  bound_hle_->guest_map_mem_user_data = this;
  bound_hle_->guest_map_mem_hook = [](void* ctx,
                                      std::uint64_t requested_va,
                                      std::size_t size,
                                      std::uint64_t& out_va) noexcept -> bool {
    auto res = static_cast<FlatGuestExecutor*>(ctx)->map_guest_region(requested_va, size, PROT_READ | PROT_WRITE);
    if (!res.has_value()) {
      return false;
    }
    out_va = *res;
    return true;
  };
#if defined(__x86_64__) || PS5_ENABLE_BBCPU
  bound_hle_->guest_pthread_user_data = this;
  bound_hle_->guest_pthread_create_hook = [](void* ctx,
                                             std::uint64_t entry,
                                             std::uint64_t arg,
                                             std::uint64_t thread_block) noexcept -> bool {
    return static_cast<FlatGuestExecutor*>(ctx)->spawn_guest_thread(entry, arg, thread_block);
  };
  bound_hle_->guest_pthread_exit_hook = [](void* /*ctx*/, std::uint64_t /*retval*/) noexcept {
#if PS5_ENABLE_BBCPU
    g_bbcpu_worker_exit = true;
#endif
#if defined(__x86_64__)
    if (g_worker_thread_active && g_signal_state.active) {
      g_signal_state.active = false;
      g_signal_state.executor = nullptr;
      siglongjmp(g_signal_state.recovery_jmp, 1);
    }
#endif
  };
#endif
#if PS5_ENABLE_BBCPU
  bound_hle_->guest_fiber_user_data = this;
  bound_hle_->guest_fiber_call_hook = [](void* ctx,
                                         std::uint64_t entry,
                                         std::uint64_t arg0,
                                         std::uint64_t arg1,
                                         std::uint64_t stack_addr,
                                         std::uint64_t stack_size) noexcept {
    if (!bbcpu_is_guest(entry)) {
      return;
    }
    auto* exec = static_cast<FlatGuestExecutor*>(ctx);
    bbcpu_set_thread_pointer(g_thread_tls.base != 0ULL ? g_thread_tls.base : exec->tls_base_);
    const std::uint64_t args[2] = {arg0, arg1};
    (void)bbcpu_call_on_stack(entry, 2, args,
                              reinterpret_cast<void*>(static_cast<std::uintptr_t>(stack_addr)),
                              static_cast<std::size_t>(stack_size));
  };
  bound_hle_->guest_fiber_cpu_swap_hook = [](void* /*ctx*/,
                                             std::vector<std::uint8_t>& save_state,
                                             const std::vector<std::uint8_t>* restore_state,
                                             bool starting_new_fiber) noexcept {
    save_state.resize(bbcpu_context_bytes());
    bbcpu_context_save(save_state.data());
    if (starting_new_fiber) {
      bbcpu_context_prepare_fiber();
    } else if (restore_state != nullptr && !restore_state->empty()) {
      bbcpu_context_restore(restore_state->data());
    }
  };
  bound_hle_->guest_call_user_data = this;
  bound_hle_->guest_call_hook = [](void* /*ctx*/,
                                   std::uint64_t fn,
                                   int arg_count,
                                   const std::uint64_t* args) noexcept -> std::uint64_t {
    if (!bbcpu_is_guest(fn)) {
      return 0ULL;
    }
    return bbcpu_call(static_cast<std::uintptr_t>(fn), arg_count, args);
  };
  ps5::hle_os::set_agc_cb_callback_hook(
      [](void* /*ctx*/, std::uint64_t callback_fn, std::uint64_t cb_ptr,
         std::uint32_t needed_dwords, std::uint64_t cb_user_data) noexcept -> bool {
        if (!bbcpu_is_guest(callback_fn)) {
          return false;
        }
        const std::uint64_t args[3] = {cb_ptr, needed_dwords, cb_user_data};
        return (bbcpu_call(static_cast<std::uintptr_t>(callback_fn), 3, args) & 0xFFULL) != 0ULL;
      },
      this);
#endif

  std::uint64_t min_vaddr = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t max_vaddr = 0;
  for (const auto& seg : image.segments) {
    if (seg.memory.empty()) {
      continue;
    }
    min_vaddr = std::min(min_vaddr, seg.vaddr);
    max_vaddr = std::max(max_vaddr, seg.vaddr + seg.memory.size());
  }
  if (max_vaddr <= min_vaddr) {
    return std::unexpected(RosettaError::EmptyImage);
  }

  const std::uint64_t aligned_min = min_vaddr & ~(static_cast<std::uint64_t>(kPageSize) - 1U);
  const std::size_t total_bytes = align_up(static_cast<std::size_t>(max_vaddr - aligned_min), kPageSize);

  void* raw_arena =
      mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (raw_arena == MAP_FAILED) {
    return std::unexpected(RosettaError::ArenaAllocationFailed);
  }

  LoadedModule mod;
  mod.name = std::string(module_name);
  mod.arena = static_cast<std::uint8_t*>(raw_arena);
  mod.arena_size = total_bytes;
  mod.min_vaddr = aligned_min;
  mod.load_bias = reinterpret_cast<std::uint64_t>(mod.arena) - mod.min_vaddr;

  const auto previous_thunk_count = thunk_metas_.size();
  auto cleanup_mod = [&]() {
    thunk_metas_.resize(previous_thunk_count);
    if (mod.arena != nullptr) {
      (void)munmap(mod.arena, mod.arena_size);
    }
    if (mod.thunk_page != nullptr) {
      (void)munmap(mod.thunk_page, mod.thunk_page_size);
    }
    if (mod.data_stub_page != nullptr) {
      (void)munmap(mod.data_stub_page, mod.data_stub_page_size);
    }
  };

  for (const auto& seg : image.segments) {
    if (seg.memory.empty()) {
      continue;
    }
    const std::size_t off = static_cast<std::size_t>(seg.vaddr - mod.min_vaddr);
    std::memcpy(mod.arena + off, seg.memory.data(), seg.memory.size());
  }

  mod.thunk_page_size = align_up(kSharedDispatchReserve + image.resolved_imports.size() * kThunkStride,
                                 kPageSize);
  void* raw_thunks =
      mmap(nullptr, mod.thunk_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (raw_thunks == MAP_FAILED) {
    cleanup_mod();
    return std::unexpected(RosettaError::ArenaAllocationFailed);
  }
  mod.thunk_page = static_cast<std::uint8_t*>(raw_thunks);

  mod.data_stub_page_size =
      align_up(std::max<std::size_t>(1U, image.resolved_imports.size()) * kDataStubStride, kPageSize);
  void* raw_data_stubs =
      mmap(nullptr, mod.data_stub_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (raw_data_stubs == MAP_FAILED) {
    cleanup_mod();
    return std::unexpected(RosettaError::ArenaAllocationFailed);
  }
  mod.data_stub_page = static_cast<std::uint8_t*>(raw_data_stubs);

#if defined(__x86_64__)
  emit_shared_dispatcher(mod.thunk_page, reinterpret_cast<std::uint64_t>(&rosetta_hle_dispatch_entry));
#endif

  RosettaLinkStats stats;
  stats.arena_base = reinterpret_cast<std::uint64_t>(mod.arena);
  stats.arena_size = mod.arena_size;

  std::unordered_map<std::uint32_t, std::uint64_t> sym_addr_cache;
  std::size_t next_thunk = 0;
  std::size_t next_data_stub = 0;

  auto resolve_import_target = [&](std::uint32_t sym_index, std::uint32_t rel_type,
                                   std::uint64_t& out_addr) -> bool {
    if (const auto cached = sym_addr_cache.find(sym_index); cached != sym_addr_cache.end()) {
      out_addr = cached->second;
      return true;
    }
    const auto imp_it = image.sym_to_import_idx.find(sym_index);
    if (imp_it == image.sym_to_import_idx.end()) {
      return false;
    }
    const auto& imp = image.resolved_imports[imp_it->second];

    // 1. Resolve against previously loaded PRX exports.
    if (const auto exp_it = prx_exports.find(imp.nid); exp_it != prx_exports.end()) {
      out_addr = exp_it->second;
      sym_addr_cache[sym_index] = out_addr;
      ++stats.prx_resolved;
      return true;
    }

    // 2. Non-function object symbols (STT_OBJECT) get a writable data stub slot rather than a jmp thunk.
    if (imp.sym_type == 1U && rel_type != ps5::loader::kRX86_64_JumpSlot) {
      std::uint8_t* data_ptr = mod.data_stub_page + (next_data_stub * kDataStubStride);
      ++next_data_stub;
      // Known __stack_chk_guard / canary import gets the active TLS canary value.
      if (imp.nid == 0x5ca45e82c1691299ULL) {
        const std::uint64_t canary = 0xCAFEBABEDEADBEEFULL;
        std::memcpy(data_ptr, &canary, sizeof(canary));
      }
      out_addr = reinterpret_cast<std::uint64_t>(data_ptr);
      sym_addr_cache[sym_index] = out_addr;
      ++stats.data_stubs_bound;
      return true;
    }

    // 3. Emit per-NID trampoline thunk calling shared dispatcher with all SysV args preserved.
    ThunkSlotMeta meta;
    meta.nid = imp.nid;
    meta.library_name = imp.library_name;
    meta.raw_symbol = imp.raw_symbol;
    if (auto hle_id = hle.resolve_nid(imp.library_name, imp.nid); hle_id.has_value()) {
      meta.has_hle = true;
      meta.stub_id = *hle_id;
      ++stats.hle_stubs_bound;
    } else {
      ++stats.trace_stubs_bound;
    }
    thunk_metas_.push_back(std::move(meta));
    const auto* meta_ptr = &thunk_metas_.back();

    std::uint8_t* thunk = mod.thunk_page + kSharedDispatchReserve + (next_thunk * kThunkStride);
    ++next_thunk;
#if defined(__x86_64__)
    emit_slot_thunk(thunk,
                    reinterpret_cast<std::uint64_t>(meta_ptr),
                    reinterpret_cast<std::uint64_t>(mod.thunk_page));
#elif PS5_ENABLE_BBCPU
    thunk[0] = 0xCC;
    thunk[1] = 0xC3;
    std::memcpy(thunk + 8, &meta_ptr, sizeof(meta_ptr));
    std::memcpy(thunk + 16, &kBbcpuThunkMagic, sizeof(kBbcpuThunkMagic));
#else
    (void)meta_ptr;
#endif
    out_addr = reinterpret_cast<std::uint64_t>(thunk);
    sym_addr_cache[sym_index] = out_addr;
    return true;
  };

  const std::uint64_t tls_mod_id =
      hle.register_tls_module(image.tls_template, image.tls_memsz, image.tls_align);

  auto patch_relocs = [&](const std::vector<ps5::loader::Elf64Rela>& relocs) -> bool {
    for (const auto& r : relocs) {
      if (r.offset < mod.min_vaddr || (r.offset - mod.min_vaddr) + 8U > mod.arena_size) {
        return false;
      }
      std::uint8_t* slot = mod.arena + (r.offset - mod.min_vaddr);
      if (r.type == ps5::loader::kRX86_64_Relative) {
        const std::uint64_t val =
            static_cast<std::uint64_t>(static_cast<std::int64_t>(mod.load_bias) + r.addend);
        std::memcpy(slot, &val, sizeof(val));
        ++stats.relative_relocs;
      } else if (r.type == ps5::loader::kRX86_64_DtpMod64) {
        std::memcpy(slot, &tls_mod_id, sizeof(tls_mod_id));
      } else if (r.type == ps5::loader::kRX86_64_DtpOff64 && r.sym_index == 0U) {
        const std::uint64_t val = static_cast<std::uint64_t>(r.addend);
        std::memcpy(slot, &val, sizeof(val));
      } else if (r.type == ps5::loader::kRX86_64_JumpSlot ||
                 r.type == ps5::loader::kRX86_64_GlobDat ||
                 r.type == ps5::loader::kRX86_64_64) {
        std::uint64_t target_addr = 0;
        if (resolve_import_target(r.sym_index, r.type, target_addr)) {
          const std::uint64_t val =
              static_cast<std::uint64_t>(static_cast<std::int64_t>(target_addr) + r.addend);
          std::memcpy(slot, &val, sizeof(val));
        }
      }
    }
    return true;
  };

  if (!patch_relocs(image.rela_entries) || !patch_relocs(image.jmprel_entries)) {
    cleanup_mod();
    return std::unexpected(RosettaError::LinkFailed);
  }

  // Relocate fixed VA planners targeting macOS's unavailable [0xFC0000000, 0x7000000000) window.
  constexpr std::array<std::uint8_t, 20> kPlannerRangePattern = {
      0x48, 0xBE, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
      0x48, 0xBA, 0x00, 0x00, 0x00, 0x00, 0xEC, 0x00, 0x00, 0x00,
  };
  for (const auto& seg : image.segments) {
    if ((seg.flags & 1U) == 0U || seg.memory.size() < kPlannerRangePattern.size()) {
      continue;
    }
    const std::size_t off = static_cast<std::size_t>(seg.vaddr - mod.min_vaddr);
    if (off + seg.memory.size() > mod.arena_size) {
      continue;
    }
    std::uint8_t* seg_ptr = mod.arena + off;
    const auto it = std::search(seg_ptr, seg_ptr + seg.memory.size(),
                                kPlannerRangePattern.begin(), kPlannerRangePattern.end());
    if (it != seg_ptr + seg.memory.size()) {
      it[6] = 0x70U;
      if (std::getenv("PS5_TRACE_MEMORY") != nullptr) {
        std::fprintf(stderr, "[memory] relocated fixed VA planner base 0x1000000000 -> 0x7000000000 at rel=0x%zx\n",
                     static_cast<std::size_t>(seg.vaddr + static_cast<std::size_t>(it - seg_ptr)));
      }
      break;
    }
  }

  const int thunk_prot = is_rosetta_host_build() ? PROT_READ | PROT_EXEC : PROT_READ;
  if (mprotect(mod.thunk_page, mod.thunk_page_size, thunk_prot) != 0) {
    cleanup_mod();
    return std::unexpected(RosettaError::ProtectionFailed);
  }

  std::vector<int> page_prots(mod.arena_size / kPageSize, 0);
  for (const auto& seg : image.segments) {
    if (seg.memory.empty()) {
      continue;
    }
    const std::uint64_t seg_page = seg.vaddr & ~(static_cast<std::uint64_t>(kPageSize) - 1U);
    const std::size_t off = static_cast<std::size_t>(seg_page - mod.min_vaddr);
    const std::size_t len = align_up(static_cast<std::size_t>(seg.vaddr - seg_page) + seg.memory.size(), kPageSize);
    int prot = PROT_READ;
    // PS5 FSELF .bss PT_LOAD headers can carry p_flags == 0; preserve RW for BSS and merge shared boundary pages.
    if (seg.flags == 0U || (seg.flags & 2U) != 0U) {
      prot |= PROT_WRITE;
    }
    if (is_rosetta_host_build() && (seg.flags & 1U) != 0U) {
      prot |= PROT_EXEC;
    }
    const std::size_t first_page = off / kPageSize;
    const std::size_t page_count = len / kPageSize;
    for (std::size_t p = first_page; p < first_page + page_count && p < page_prots.size(); ++p) {
      page_prots[p] |= prot;
    }
  }

  for (std::size_t p = 0; p < page_prots.size();) {
    if (page_prots[p] == 0) {
      ++p;
      continue;
    }
    const int prot = page_prots[p];
    std::size_t run_end = p + 1U;
    while (run_end < page_prots.size() && page_prots[run_end] == prot) {
      ++run_end;
    }
    if (mprotect(mod.arena + p * kPageSize, (run_end - p) * kPageSize, prot) != 0) {
      cleanup_mod();
      return std::unexpected(RosettaError::ProtectionFailed);
    }
    p = run_end;
  }

#if PS5_ENABLE_BBCPU
  for (const auto& seg : image.segments) {
    if (!seg.memory.empty() && (seg.flags & 1U) != 0U) {
      bbcpu_add_guest_code(mod.load_bias + seg.vaddr, seg.memory.size());
    }
  }
  if (next_thunk != 0U) {
    const auto base = reinterpret_cast<std::uint64_t>(mod.thunk_page) + kSharedDispatchReserve;
    bbcpu_add_guest_code(base, next_thunk * kThunkStride);
    for (std::size_t i = 0; i < next_thunk; ++i) {
      bbcpu_thunks_.emplace(base + i * kThunkStride, &thunk_metas_[previous_thunk_count + i]);
    }
  }
#endif

  if (out_exports != nullptr) {
    for (const auto& exp : image.exports) {
      (*out_exports)[exp.nid] = mod.load_bias + exp.vaddr;
    }
  }

  modules_.push_back(std::move(mod));
  trap_stats_.modules_loaded = modules_.size();
  return stats;
}

#if defined(__x86_64__)
namespace {

bool handle_fs_segment_fault(FlatGuestExecutor* exec,
                             std::uint64_t tls_base,
                             std::uint64_t tls_alloc_start,
                             std::uint64_t tls_alloc_end,
                             _STRUCT_X86_THREAD_STATE64& ss,
                             RosettaTrapStats& stats) noexcept {
  (void)exec;
  const std::uint8_t* rip = reinterpret_cast<const std::uint8_t*>(ss.__rip);
  const std::uint8_t* c = rip;

  bool has_fs = false;
  bool op66 = false;
  bool has_rex = false;
  bool rex_w = false;
  bool rex_r = false;
  bool rex_x = false;
  bool rex_b = false;

  for (std::size_t p = 0; p < 8U; ++p) {
    const std::uint8_t b = *c;
    if (b == 0x64U) {
      has_fs = true;
      ++c;
    } else if (b == 0x66U) {
      op66 = true;
      ++c;
    } else if (b == 0x65U || b == 0x67U || b == 0x26U || b == 0x2EU || b == 0x36U ||
               b == 0x3EU || b == 0xF0U || b == 0xF2U || b == 0xF3U) {
      ++c;
    } else if (b >= 0x40U && b <= 0x4FU) {
      has_rex = true;
      rex_w = (b & 0x08U) != 0U;
      rex_r = (b & 0x04U) != 0U;
      rex_x = (b & 0x02U) != 0U;
      rex_b = (b & 0x01U) != 0U;
      ++c;
      break;
    } else {
      break;
    }
  }

  if (!has_fs) {
    return false;
  }

  const std::uint8_t op = *c++;
  const std::size_t op_width = rex_w ? 8U : (op66 ? 2U : 4U);

  auto in_tls_range = [&](std::uint64_t addr, std::size_t w) noexcept {
    return addr >= tls_alloc_start && (addr + w) <= tls_alloc_end;
  };

  // moffs forms: A0/A1 (load AL/RAX from fs:[moffs64]), A2/A3 (store to fs:[moffs64])
  if (op >= 0xA0U && op <= 0xA3U) {
    std::uint64_t moffs = 0;
    std::memcpy(&moffs, c, 8U);
    c += 8U;
    const std::size_t w = (op == 0xA0U || op == 0xA2U) ? 1U : op_width;
    const std::uint64_t ea = tls_base + moffs;
    if (!in_tls_range(ea, w)) {
      return false;
    }
    if (op == 0xA0U || op == 0xA1U) {
      std::uint64_t v = 0;
      (void)read_mem_width(ea, w, v);
      write_gpr_width(ss, 0U, v, w, has_rex);
    } else {
      write_mem_width(ea, w, read_gpr_width(ss, 0U, w, has_rex));
    }
    ss.__rip = reinterpret_cast<std::uint64_t>(c);
    ++stats.fs_tls_traps;
    return true;
  }

  // Two-byte 0x0F opcodes: MOVZX (B6/B7), MOVSX (BE/BF)
  if (op == 0x0FU) {
    const std::uint8_t op2 = *c++;
    if (op2 == 0xB6U || op2 == 0xB7U || op2 == 0xBEU || op2 == 0xBFU) {
      const std::uint8_t modrm = *c++;
      const std::uint8_t reg = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      std::uint64_t offset = 0;
      bool rip_rel = false;
      if (!compute_modrm_ea(c, modrm, rex_x, rex_b, ss, 0U, offset, rip_rel) || rip_rel) {
        return false;
      }
      const std::size_t src_w = (op2 == 0xB6U || op2 == 0xBEU) ? 1U : 2U;
      const std::uint64_t ea = tls_base + offset;
      if (!in_tls_range(ea, src_w)) {
        return false;
      }
      std::uint64_t raw = 0;
      (void)read_mem_width(ea, src_w, raw);
      if (op2 == 0xBEU) {
        raw = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(raw)));
      } else if (op2 == 0xBFU) {
        raw = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int16_t>(raw)));
      }
      write_gpr_width(ss, reg, raw, op_width, has_rex);
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.fs_tls_traps;
      return true;
    }
    return false;
  }

  const std::uint8_t modrm = *c++;
  const std::uint8_t reg_raw = (modrm >> 3U) & 0x7U;
  const std::uint8_t reg = static_cast<std::uint8_t>(reg_raw | (rex_r ? 8U : 0U));
  std::size_t trailing_imm = 0;
  if (op == 0xC6U || op == 0x80U || op == 0x83U) {
    trailing_imm = 1U;
  } else if (op == 0xC7U || op == 0x81U) {
    trailing_imm = op66 && !rex_w ? 2U : 4U;
  }

  std::uint64_t offset = 0;
  bool rip_rel = false;
  if (!compute_modrm_ea(c, modrm, rex_x, rex_b, ss, trailing_imm, offset, rip_rel) || rip_rel) {
    return false;
  }
  const std::uint64_t ea = tls_base + offset;

  const std::size_t mem_w = (op == 0x88U || op == 0x8AU || op == 0xC6U || op == 0x80U) ? 1U : op_width;
  if (!in_tls_range(ea, mem_w)) {
    return false;
  }

  switch (op) {
    case 0x8AU:
    case 0x8BU: {  // mov reg, fs:[mem]
      std::uint64_t v = 0;
      (void)read_mem_width(ea, mem_w, v);
      write_gpr_width(ss, reg, v, mem_w, has_rex);
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.fs_tls_traps;
      return true;
    }
    case 0x88U:
    case 0x89U: {  // mov fs:[mem], reg
      write_mem_width(ea, mem_w, read_gpr_width(ss, reg, mem_w, has_rex));
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.fs_tls_traps;
      return true;
    }
    case 0xC6U:
    case 0xC7U: {  // mov fs:[mem], imm
      if (reg_raw != 0U) {
        return false;
      }
      std::uint64_t imm = 0;
      if (trailing_imm == 1U) {
        imm = *c++;
      } else if (trailing_imm == 2U) {
        std::uint16_t v16 = 0;
        std::memcpy(&v16, c, 2U);
        c += 2U;
        imm = v16;
      } else {
        std::int32_t v32 = 0;
        std::memcpy(&v32, c, 4U);
        c += 4U;
        imm = rex_w ? static_cast<std::uint64_t>(static_cast<std::int64_t>(v32))
                    : static_cast<std::uint64_t>(static_cast<std::uint32_t>(v32));
      }
      write_mem_width(ea, mem_w, imm);
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.fs_tls_traps;
      return true;
    }
    case 0x01U: case 0x03U:
    case 0x09U: case 0x0BU:
    case 0x21U: case 0x23U:
    case 0x29U: case 0x2BU:
    case 0x31U: case 0x33U:
    case 0x39U: case 0x3BU: {
      std::uint64_t mval = 0;
      (void)read_mem_width(ea, mem_w, mval);
      const std::uint64_t rval = read_gpr_width(ss, reg, mem_w, has_rex);
      const bool dir_reg_dst = (op & 0x02U) != 0U;
      const std::uint64_t lhs = dir_reg_dst ? rval : mval;
      const std::uint64_t rhs = dir_reg_dst ? mval : rval;
      const std::uint8_t base_op = op & 0x38U;
      std::uint64_t res = 0;
      bool write_dst = true;
      if (base_op == 0x00U) {
        res = lhs + rhs;
        update_flags_add(ss, lhs, rhs, mem_w);
      } else if (base_op == 0x08U) {
        res = lhs | rhs;
        update_flags_logic(ss, res, mem_w);
      } else if (base_op == 0x20U) {
        res = lhs & rhs;
        update_flags_logic(ss, res, mem_w);
      } else if (base_op == 0x28U) {
        res = lhs - rhs;
        update_flags_sub(ss, lhs, rhs, mem_w);
      } else if (base_op == 0x30U) {
        res = lhs ^ rhs;
        update_flags_logic(ss, res, mem_w);
      } else {  // CMP
        update_flags_sub(ss, lhs, rhs, mem_w);
        write_dst = false;
      }
      if (write_dst) {
        if (dir_reg_dst) {
          write_gpr_width(ss, reg, res, mem_w, has_rex);
        } else {
          write_mem_width(ea, mem_w, res);
        }
      }
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.fs_tls_traps;
      return true;
    }
    case 0x80U:
    case 0x81U:
    case 0x83U: {  // ALU fs:[mem], imm
      std::uint64_t imm = 0;
      if (trailing_imm == 1U) {
        imm = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(*c++)));
      } else if (trailing_imm == 2U) {
        std::uint16_t v16 = 0;
        std::memcpy(&v16, c, 2U);
        c += 2U;
        imm = v16;
      } else {
        std::int32_t v32 = 0;
        std::memcpy(&v32, c, 4U);
        c += 4U;
        imm = static_cast<std::uint64_t>(static_cast<std::int64_t>(v32));
      }
      std::uint64_t lhs = 0;
      (void)read_mem_width(ea, mem_w, lhs);
      std::uint64_t res = lhs;
      bool write_mem = true;
      if (reg_raw == 0U) {
        res = lhs + imm;
        update_flags_add(ss, lhs, imm, mem_w);
      } else if (reg_raw == 1U) {
        res = lhs | imm;
        update_flags_logic(ss, res, mem_w);
      } else if (reg_raw == 4U) {
        res = lhs & imm;
        update_flags_logic(ss, res, mem_w);
      } else if (reg_raw == 5U) {
        res = lhs - imm;
        update_flags_sub(ss, lhs, imm, mem_w);
      } else if (reg_raw == 6U) {
        res = lhs ^ imm;
        update_flags_logic(ss, res, mem_w);
      } else if (reg_raw == 7U) {
        update_flags_sub(ss, lhs, imm, mem_w);
        write_mem = false;
      } else {
        return false;
      }
      if (write_mem) {
        write_mem_width(ea, mem_w, res);
      }
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.fs_tls_traps;
      return true;
    }
    case 0xFFU: {
      std::uint64_t v = 0;
      (void)read_mem_width(ea, mem_w, v);
      if (reg_raw == 0U) {  // INC
        write_mem_width(ea, mem_w, v + 1U);
      } else if (reg_raw == 1U) {  // DEC
        write_mem_width(ea, mem_w, v - 1U);
      } else if (reg_raw == 6U && mem_w == 8U) {  // PUSH fs:[mem]
        ss.__rsp -= 8U;
        write_mem_width(ss.__rsp, 8U, v);
      } else {
        return false;
      }
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.fs_tls_traps;
      return true;
    }
    default:
      return false;
  }
}

bool handle_zen2_sigill(_STRUCT_X86_THREAD_STATE64& ss,
                        _STRUCT_X86_FLOAT_STATE64& fs,
                        RosettaTrapStats& stats) noexcept {
  const std::uint8_t* c = reinterpret_cast<const std::uint8_t*>(ss.__rip);

  // VEX ANDN (C4/C5): map=2, pp=0, op=0xF2
  if (c[0] == 0xC4U) {
    const std::uint8_t b1 = c[1];
    const std::uint8_t b2 = c[2];
    const std::uint8_t map = b1 & 0x1FU;
    const std::uint8_t pp = b2 & 0x3U;
    const std::uint8_t vex_op = c[3];
    if (map == 2U && pp == 0U && vex_op == 0xF2U) {
      const bool rex_r = ((b1 >> 7U) & 1U) == 0U;
      const bool rex_x = ((b1 >> 6U) & 1U) == 0U;
      const bool rex_b = ((b1 >> 5U) & 1U) == 0U;
      const bool rex_w = ((b2 >> 7U) & 1U) != 0U;
      const std::uint8_t vvvv = static_cast<std::uint8_t>((~(b2 >> 3U)) & 0xFU);
      c += 4;
      const std::uint8_t modrm = *c++;
      const std::uint8_t reg = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      const std::uint8_t mod = (modrm >> 6U) & 0x3U;
      const std::size_t w = rex_w ? 8U : 4U;
      std::uint64_t rhs = 0;
      if (mod == 3U) {
        rhs = read_gpr_width(ss, static_cast<std::uint8_t>((modrm & 0x7U) | (rex_b ? 8U : 0U)), w, true);
      } else {
        std::uint64_t ea = 0;
        bool rip_rel = false;
        if (!compute_modrm_ea(c, modrm, rex_x, rex_b, ss, 0U, ea, rip_rel)) {
          return false;
        }
        (void)read_mem_width(ea, w, rhs);
      }
      const std::uint64_t lhs = read_gpr_width(ss, vvvv, w, true);
      const std::uint64_t out = (~lhs) & rhs;
      write_gpr_width(ss, reg, out, w, true);
      update_flags_logic(ss, out, w);
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.zen2_sigill_traps;
      ++stats.andn_emulated;
      return true;
    }
    return false;
  }

  bool op66 = false;
  bool rep_f2 = false;
  bool rep_f3 = false;
  bool rex_w = false;
  bool rex_r = false;
  bool rex_x = false;
  bool rex_b = false;

  for (std::size_t p = 0; p < 6U; ++p) {
    const std::uint8_t b = *c;
    if (b == 0x66U) {
      op66 = true;
      ++c;
    } else if (b == 0xF2U) {
      rep_f2 = true;
      ++c;
    } else if (b == 0xF3U) {
      rep_f3 = true;
      ++c;
    } else if (b >= 0x40U && b <= 0x4FU) {
      rex_w = (b & 0x08U) != 0U;
      rex_r = (b & 0x04U) != 0U;
      rex_x = (b & 0x02U) != 0U;
      rex_b = (b & 0x01U) != 0U;
      ++c;
      break;
    } else {
      break;
    }
  }

  if (c[0] != 0x0FU) {
    return false;
  }
  const std::uint8_t op2 = c[1];
  c += 2;

  // RDSEED (0F C7 /7, no F3) or RDPID (F3 0F C7 /7)
  if (op2 == 0xC7U) {
    const std::uint8_t modrm = *c++;
    const std::uint8_t mod = (modrm >> 6U) & 0x3U;
    const std::uint8_t ext = (modrm >> 3U) & 0x7U;
    const std::uint8_t rm = static_cast<std::uint8_t>((modrm & 0x7U) | (rex_b ? 8U : 0U));
    if (mod == 3U && ext == 7U) {
      if (rep_f3) {
        write_gpr(ss, rm, 0ULL);  // RDPID -> CPU core 0
        ++stats.rdpid_emulated;
      } else {
        const std::size_t w = rex_w ? 8U : (op66 ? 2U : 4U);
        write_gpr_width(ss, rm, next_random_u64(), w, true);
        ss.__rflags &= ~((1ULL << 2U) | (1ULL << 4U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
        ss.__rflags |= 1ULL;  // CF = 1 (valid random)
        ++stats.rdseed_emulated;
      }
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.zen2_sigill_traps;
      return true;
    }
    return false;
  }

  // CLWB (66 0F AE /6, memory form)
  if (op2 == 0xAEU && op66) {
    const std::uint8_t modrm = *c++;
    const std::uint8_t mod = (modrm >> 6U) & 0x3U;
    const std::uint8_t ext = (modrm >> 3U) & 0x7U;
    if (mod != 3U && ext == 6U) {
      std::uint64_t ea = 0;
      bool rip_rel = false;
      if (!compute_modrm_ea(c, modrm, rex_x, rex_b, ss, 0U, ea, rip_rel)) {
        return false;
      }
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.zen2_sigill_traps;
      ++stats.clwb_emulated;
      return true;
    }
    return false;
  }

  // SSE4a EXTRQ (66 0F 78 /0 ib ib or 66 0F 79 /r) / INSERTQ (F2 0F 78 /r ib ib or F2 0F 79 /r)
  if ((op2 == 0x78U || op2 == 0x79U) && (op66 || rep_f2)) {
    const std::uint8_t modrm = *c++;
    const std::uint8_t mod = (modrm >> 6U) & 0x3U;
    if (mod != 3U) {
      return false;
    }
    const std::uint8_t reg = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
    const std::uint8_t rm = static_cast<std::uint8_t>((modrm & 0x7U) | (rex_b ? 8U : 0U));

    if (op66) {  // EXTRQ
      std::uint64_t src_lo = 0;
      std::uint8_t* dst_xmm = nullptr;
      std::uint8_t len = 0;
      std::uint8_t idx = 0;
      if (op2 == 0x78U) {
        len = (*c++) & 0x3FU;
        idx = (*c++) & 0x3FU;
        dst_xmm = xmm_ptr(fs, rm);
        std::memcpy(&src_lo, dst_xmm, 8U);
      } else {
        dst_xmm = xmm_ptr(fs, reg);
        std::memcpy(&src_lo, dst_xmm, 8U);
        std::uint16_t ctrl = 0;
        std::memcpy(&ctrl, xmm_ptr(fs, rm), 2U);
        len = static_cast<std::uint8_t>(ctrl & 0x3FU);
        idx = static_cast<std::uint8_t>((ctrl >> 8U) & 0x3FU);
      }
      const std::uint64_t mask = (len == 0U) ? ~0ULL : ((len >= 64U) ? ~0ULL : ((1ULL << len) - 1ULL));
      const std::uint64_t out_lo = (idx < 64U) ? ((src_lo >> idx) & mask) : 0ULL;
      std::memcpy(dst_xmm, &out_lo, 8U);
      std::memset(dst_xmm + 8U, 0, 8U);
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.zen2_sigill_traps;
      ++stats.extrq_emulated;
      return true;
    }

    if (rep_f2) {  // INSERTQ
      std::uint8_t* dst_xmm = xmm_ptr(fs, reg);
      const std::uint8_t* src_xmm = xmm_ptr(fs, rm);
      std::uint64_t dst_lo = 0;
      std::uint64_t src_lo = 0;
      std::memcpy(&dst_lo, dst_xmm, 8U);
      std::memcpy(&src_lo, src_xmm, 8U);
      std::uint8_t len = 0;
      std::uint8_t idx = 0;
      if (op2 == 0x78U) {
        len = (*c++) & 0x3FU;
        idx = (*c++) & 0x3FU;
      } else {
        std::uint16_t ctrl = 0;
        std::memcpy(&ctrl, src_xmm + 8U, 2U);
        len = static_cast<std::uint8_t>(ctrl & 0x3FU);
        idx = static_cast<std::uint8_t>((ctrl >> 8U) & 0x3FU);
      }
      const std::uint64_t raw_mask = (len == 0U) ? ~0ULL : ((1ULL << len) - 1ULL);
      const std::uint64_t shifted_mask = (idx < 64U) ? (raw_mask << idx) : 0ULL;
      const std::uint64_t inserted = (idx < 64U) ? ((src_lo & raw_mask) << idx) : 0ULL;
      const std::uint64_t out_lo = (dst_lo & ~shifted_mask) | inserted;
      std::memcpy(dst_xmm, &out_lo, 8U);
      ss.__rip = reinterpret_cast<std::uint64_t>(c);
      ++stats.zen2_sigill_traps;
      ++stats.extrq_emulated;
      return true;
    }
  }

  return false;
}

void rosetta_signal_handler(int sig, siginfo_t* info, void* ucontext_void) noexcept {
  if (!g_signal_state.active || g_signal_state.executor == nullptr || ucontext_void == nullptr) {
    _exit(128 + sig);
  }
  auto* uctx = static_cast<ucontext_t*>(ucontext_void);
  auto& ss = uctx->uc_mcontext->__ss;
  auto& fs = uctx->uc_mcontext->__fs;
  auto* exec = g_signal_state.executor;

  if (sig == SIGSEGV || sig == SIGBUS) {
    if (exec->handle_sigsegv_internal(&ss, info != nullptr ? info->si_addr : nullptr)) {
      return;
    }
  } else if (sig == SIGILL) {
    if (exec->handle_sigill_internal(&ss, &fs)) {
      return;
    }
  }

  if (sig == SIGUSR2) {
    std::uint64_t ret0 = 0ULL;
    if (ss.__rsp >= 0x10000ULL && (ss.__rsp & 0x7ULL) == 0ULL) {
      std::memcpy(&ret0, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(ss.__rsp)),
                  sizeof(ret0));
    }
    std::array<std::uint64_t, 6> bt{};
    std::uint64_t bp = ss.__rbp;
    for (std::size_t fi = 0; fi < bt.size(); ++fi) {
      if (bp < 0x10000ULL || (bp & 0x7ULL) != 0ULL) {
        break;
      }
      std::uint64_t pair[2]{};
      std::memcpy(pair, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(bp)), sizeof(pair));
      bt[fi] = pair[1];
      if (pair[0] <= bp || pair[0] - bp > 0x100000ULL) {
        break;
      }
      bp = pair[0];
    }
    (void)dprintf(STDERR_FILENO,
                  "    [WORKER_SNAP] inner=0x%llx rip=0x%llx ret0=0x%llx rsp=0x%llx rax=0x%llx rdi=0x%llx rsi=0x%llx r14=0x%llx bt=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]\n",
                  static_cast<unsigned long long>(g_worker_inner_rel),
                  static_cast<unsigned long long>(ss.__rip),
                  static_cast<unsigned long long>(ret0),
                  static_cast<unsigned long long>(ss.__rsp),
                  static_cast<unsigned long long>(ss.__rax),
                  static_cast<unsigned long long>(ss.__rdi),
                  static_cast<unsigned long long>(ss.__rsi),
                  static_cast<unsigned long long>(ss.__r14),
                  static_cast<unsigned long long>(bt[0]),
                  static_cast<unsigned long long>(bt[1]),
                  static_cast<unsigned long long>(bt[2]),
                  static_cast<unsigned long long>(bt[3]),
                  static_cast<unsigned long long>(bt[4]),
                  static_cast<unsigned long long>(bt[5]));
    return;
  }

  g_signal_state.active = false;
  if (sig == SIGUSR1) {
    if (exec->is_shutting_down()) {
      siglongjmp(g_signal_state.recovery_jmp, 1);
    }
    exec->record_unhandled_fault_internal(sig, info != nullptr ? info->si_addr : nullptr, &ss);
    const auto& f = exec->last_fault();
    const auto fs_cnt = exec->trap_stats().fs_tls_traps;
    (void)dprintf(STDERR_FILENO,
                  "    [WATCHDOG] sig=%d rip=0x%llx (mod=%zu rel=0x%llx) rax=0x%llx rdi=0x%llx rsi=0x%llx rsp=0x%llx fs_tls=%llu\n",
                  f.signal,
                  static_cast<unsigned long long>(f.rip),
                  f.module_index,
                  static_cast<unsigned long long>(f.module_rel_rip),
                  static_cast<unsigned long long>(f.rax),
                  static_cast<unsigned long long>(f.rdi),
                  static_cast<unsigned long long>(f.rsi),
                  static_cast<unsigned long long>(f.rsp),
                  static_cast<unsigned long long>(fs_cnt));
    _exit(0);
  }
  exec->record_unhandled_fault_internal(sig, info != nullptr ? info->si_addr : nullptr, &ss);
  {
    const auto& f = exec->last_fault();
    std::uint64_t ret0 = 0ULL;
    if (f.rsp >= 0x10000ULL && (f.rsp & 0x7ULL) == 0ULL) {
      std::memcpy(&ret0, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(f.rsp)),
                  sizeof(ret0));
    }
    (void)dprintf(STDERR_FILENO,
                  "    [FAULT] sig=%d addr=0x%llx rip=0x%llx (mod=%zu rel=0x%llx) ret0=0x%llx caller=m%zu:0x%llx rax=0x%llx rdi=0x%llx rsi=0x%llx rsp=0x%llx\n",
                  f.signal,
                  static_cast<unsigned long long>(f.fault_addr),
                  static_cast<unsigned long long>(f.rip),
                  f.module_index,
                  static_cast<unsigned long long>(f.module_rel_rip),
                  static_cast<unsigned long long>(ret0),
                  f.caller_module_index,
                  static_cast<unsigned long long>(f.caller_module_rel_rip),
                  static_cast<unsigned long long>(f.rax),
                  static_cast<unsigned long long>(f.rdi),
                  static_cast<unsigned long long>(f.rsi),
                  static_cast<unsigned long long>(f.rsp));
  }
  siglongjmp(g_signal_state.recovery_jmp, 1);
}

}  // namespace
#endif  // __x86_64__

std::expected<std::int64_t, RosettaError>
FlatGuestExecutor::call_guest_entry(std::uint64_t entry_vaddr,
                                  std::uint64_t arg0_rdi,
                                  std::uint64_t arg1_rsi) const noexcept {
  if (modules_.empty()) {
    return std::unexpected(RosettaError::InvalidEntryPoint);
  }
  return call_module_vaddr(modules_.size() - 1U, entry_vaddr, arg0_rdi, arg1_rsi);
}

std::expected<std::int64_t, RosettaError>
FlatGuestExecutor::call_module_vaddr(std::size_t module_index,
                                   std::uint64_t vaddr,
                                   std::uint64_t arg0_rdi,
                                   std::uint64_t arg1_rsi) const noexcept {
  if (!supports_backend()) {
    return std::unexpected(RosettaError::NotX86HostProcess);
  }
  if (module_index >= modules_.size()) {
    return std::unexpected(RosettaError::InvalidEntryPoint);
  }
  const auto& mod = modules_[module_index];
  if (mod.arena == nullptr || vaddr < mod.min_vaddr || (vaddr - mod.min_vaddr) >= mod.arena_size) {
    return std::unexpected(RosettaError::InvalidEntryPoint);
  }
  const std::uint64_t host_addr = mod.load_bias + vaddr;
#if PS5_ENABLE_BBCPU
  if (active_bbcpu != nullptr) {
    return std::unexpected(RosettaError::BackendBusy);
  }
  if (!bbcpu_is_guest(host_addr)) {
    return std::unexpected(RosettaError::InvalidEntryPoint);
  }
  last_fault_ = {};
  const_cast<FlatGuestExecutor*>(this)->shutting_down_.store(false, std::memory_order_release);
  bbcpu_set_stop(0);
  {
    sigset_t unblock{};
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGUSR2);
    (void)pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
  }
  const auto prev_main_tid = main_guest_tid_;
  const bool prev_main_active = main_guest_active_.load(std::memory_order_relaxed);
  const bool prev_is_main = g_bbcpu_is_main_thread;
  main_guest_tid_ = pthread_self();
  main_guest_active_.store(true, std::memory_order_release);
  g_bbcpu_is_main_thread = true;
  active_bbcpu = const_cast<FlatGuestExecutor*>(this);
  bbcpu_set_thread_pointer(tls_base_);
  const std::uint64_t args[] = {arg0_rdi, arg1_rsi};
  std::uint64_t result = 0;
  bool returned = true;
  if (dispatch_budget_ == 0ULL) {
    bbcpu_set_fast_dispatch(1);
    result = bbcpu_call_on_stack(host_addr, 2, args, guest_stack_alloc_, guest_stack_size_);
  } else {
    bbcpu_set_fast_dispatch(0);
    returned = bbcpu_call_on_stack_bounded(host_addr, 2, args, guest_stack_alloc_,
                                           guest_stack_size_, dispatch_budget_, &result);
  }
  bbcpu_set_thread_pointer(0);
  active_bbcpu = nullptr;
  g_bbcpu_is_main_thread = prev_is_main;
  main_guest_tid_ = prev_main_tid;
  main_guest_active_.store(prev_main_active, std::memory_order_release);
  bbcpu_report();
  if (!returned) {
    last_fault_.rip = bbcpu_guest_rip();
    for (std::size_t i = 0; i < modules_.size(); ++i) {
      const auto& candidate = modules_[i];
      const auto base = reinterpret_cast<std::uint64_t>(candidate.arena);
      if (last_fault_.rip >= base && last_fault_.rip - base < candidate.arena_size) {
        last_fault_.module_index = i;
        last_fault_.module_rel_rip = last_fault_.rip - candidate.load_bias;
        break;
      }
    }
    const_cast<FlatGuestExecutor*>(this)->stop_worker_threads();
    return std::unexpected(RosettaError::DispatchBudgetExhausted);
  }
  return static_cast<std::int64_t>(result);
#else
  return invoke_host_addr(host_addr, arg0_rdi, arg1_rsi);
#endif
}

std::expected<std::int64_t, RosettaError>
FlatGuestExecutor::invoke_host_addr(std::uint64_t host_addr,
                                  std::uint64_t arg0_rdi,
                                  std::uint64_t arg1_rsi) const noexcept {
#if !defined(__x86_64__)
  (void)host_addr;
  (void)arg0_rdi;
  (void)arg1_rsi;
  return std::unexpected(RosettaError::NotX86HostProcess);
#else
  static std::array<std::uint8_t, 65536> alt_stack_mem{};
  stack_t alt_ss{};
  alt_ss.ss_sp = alt_stack_mem.data();
  alt_ss.ss_size = alt_stack_mem.size();
  alt_ss.ss_flags = 0;
  stack_t old_alt_ss{};
  const bool alt_ok = (sigaltstack(&alt_ss, &old_alt_ss) == 0);

  g_active_rosetta_executor = const_cast<FlatGuestExecutor*>(this);
  struct sigaction sa{};
  sa.sa_sigaction = &rosetta_signal_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO | (alt_ok ? SA_ONSTACK : 0);

  struct sigaction old_segv{};
  struct sigaction old_bus{};
  struct sigaction old_ill{};
  struct sigaction old_usr1{};
  struct sigaction old_usr2{};
  (void)sigaction(SIGSEGV, &sa, &old_segv);
  (void)sigaction(SIGBUS, &sa, &old_bus);
  (void)sigaction(SIGILL, &sa, &old_ill);
  {
    sigset_t unblock{};
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGUSR1);
    sigaddset(&unblock, SIGUSR2);
    (void)pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
    (void)sigaction(SIGUSR1, &sa, &old_usr1);
    (void)sigaction(SIGUSR2, &sa, &old_usr2);
  }

  struct WatchdogCtx {
    std::atomic<bool> done{false};
    std::atomic<int> refs{2};
    pthread_t target_tid{};
    FlatGuestExecutor* exec = nullptr;
    unsigned wait_s = 0;
  };
  WatchdogCtx* wd_ctx = nullptr;
  if (timeout_seconds_ > 0U) {
    wd_ctx = new WatchdogCtx{};
    wd_ctx->target_tid = pthread_self();
    wd_ctx->exec = const_cast<FlatGuestExecutor*>(this);
    wd_ctx->wait_s = timeout_seconds_;
    auto wd_entry = [](void* arg) -> void* {
      auto* ctx = static_cast<WatchdogCtx*>(arg);
      for (unsigned i = 0; i < ctx->wait_s * 20U; ++i) {
        if (ctx->done.load(std::memory_order_acquire)) {
          break;
        }
        usleep(50000U);
      }
      if (!ctx->done.load(std::memory_order_acquire)) {
        if (ctx->exec != nullptr) {
          ctx->exec->dump_worker_snapshots();
        }
        (void)pthread_kill(ctx->target_tid, SIGUSR1);
      }
      if (ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
      }
      return nullptr;
    };
    pthread_t wd_thread{};
    if (pthread_create(&wd_thread, nullptr, +wd_entry, wd_ctx) == 0) {
      (void)pthread_detach(wd_thread);
    } else {
      delete wd_ctx;
      wd_ctx = nullptr;
    }
  }

  g_signal_state.active = true;
  g_signal_state.executor = const_cast<FlatGuestExecutor*>(this);

  std::int64_t ret_val = 0;
  volatile bool faulted = false;
  if (sigsetjmp(g_signal_state.recovery_jmp, 1) == 0) {
    if (stack_tramp_page_ != nullptr && guest_stack_alloc_ != nullptr) {
      using StackSwitchFn = std::int64_t (*)(std::uint64_t fn,
                                             std::uint64_t arg0,
                                             std::uint64_t arg1,
                                             std::uint64_t stack_top);
      const std::uint64_t stack_top =
          (reinterpret_cast<std::uint64_t>(guest_stack_alloc_) + guest_stack_size_ - 0x10000U) & ~0xFULL;
      ret_val = reinterpret_cast<StackSwitchFn>(stack_tramp_page_)(
          host_addr, arg0_rdi, arg1_rsi, stack_top);
    } else {
      using GuestEntryFn = std::int64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
      ret_val = reinterpret_cast<GuestEntryFn>(host_addr)(arg0_rdi, arg1_rsi, 0ULL, 0ULL);
    }
  } else {
    faulted = true;
  }

  if (wd_ctx != nullptr) {
    wd_ctx->done.store(true, std::memory_order_release);
    if (wd_ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete wd_ctx;
    }
  }

  g_signal_state.active = false;
  g_signal_state.executor = nullptr;

  bool has_live_workers = false;
  {
    std::vector<std::shared_ptr<TrackedGuestThread>> finished_threads;
    std::lock_guard<std::mutex> lock(threads_mu_);
    for (auto it = worker_threads_.begin(); it != worker_threads_.end();) {
      if ((*it)->finished.load(std::memory_order_acquire)) {
        finished_threads.push_back(std::move(*it));
        it = worker_threads_.erase(it);
      } else {
        ++it;
      }
    }
    has_live_workers = !worker_threads_.empty();
    for (const auto& ft : finished_threads) {
      (void)pthread_join(ft->tid, nullptr);
    }
  }

  if (!has_live_workers) {
    (void)sigaction(SIGUSR2, &old_usr2, nullptr);
    (void)sigaction(SIGUSR1, &old_usr1, nullptr);
    (void)sigaction(SIGSEGV, &old_segv, nullptr);
    (void)sigaction(SIGBUS, &old_bus, nullptr);
    (void)sigaction(SIGILL, &old_ill, nullptr);
    g_active_rosetta_executor = nullptr;
  }
  if (alt_ok) {
    old_alt_ss.ss_flags = SS_DISABLE;
    (void)sigaltstack(&old_alt_ss, nullptr);
  }

  if (faulted) {
    return std::unexpected(RosettaError::GuestFault);
  }
  return ret_val;
#endif
}

bool FlatGuestExecutor::handle_sigsegv_internal(void* ss_void, void* /*fault_addr*/) noexcept {
#if !defined(__x86_64__)
  (void)ss_void;
  return false;
#else
  auto& ss = *static_cast<_STRUCT_X86_THREAD_STATE64*>(ss_void);
  const std::uint64_t rip = ss.__rip;
  bool in_guest = false;
  for (const auto& mod : modules_) {
    const std::uint64_t base = reinterpret_cast<std::uint64_t>(mod.arena);
    if (rip >= base && rip < base + mod.arena_size) {
      in_guest = true;
      break;
    }
  }
  if (!in_guest) {
    for (const auto& range : registered_code_ranges_) {
      if (rip >= range.guest_base && rip < range.guest_base + range.size) {
        in_guest = true;
        break;
      }
    }
  }
  const std::uint8_t* active_tls_alloc = g_thread_tls.alloc != nullptr ? g_thread_tls.alloc : tls_alloc_;
  const std::size_t active_tls_size = g_thread_tls.alloc != nullptr ? g_thread_tls.size : tls_alloc_size_;
  const std::uint64_t active_tls_base = g_thread_tls.base != 0ULL ? g_thread_tls.base : tls_base_;
  if (!in_guest || active_tls_alloc == nullptr) {
    return false;
  }
  const std::uint64_t tls_start = reinterpret_cast<std::uint64_t>(active_tls_alloc);
  const std::uint64_t tls_end = tls_start + active_tls_size;
  const bool handled =
      handle_fs_segment_fault(this, active_tls_base, tls_start, tls_end, ss, trap_stats_);
  return handled;
#endif
}

bool FlatGuestExecutor::handle_sigill_internal(void* ss_void, void* fs_void) noexcept {
#if !defined(__x86_64__)
  (void)ss_void;
  (void)fs_void;
  return false;
#else
  auto& ss = *static_cast<_STRUCT_X86_THREAD_STATE64*>(ss_void);
  auto& fs = *static_cast<_STRUCT_X86_FLOAT_STATE64*>(fs_void);
  const std::uint64_t rip = ss.__rip;
  bool in_guest = false;
  for (const auto& mod : modules_) {
    const std::uint64_t base = reinterpret_cast<std::uint64_t>(mod.arena);
    if (rip >= base && rip < base + mod.arena_size) {
      in_guest = true;
      break;
    }
  }
  if (!in_guest) {
    for (const auto& range : registered_code_ranges_) {
      if (rip >= range.guest_base && rip < range.guest_base + range.size) {
        in_guest = true;
        break;
      }
    }
  }
  if (!in_guest) {
    return false;
  }
  return handle_zen2_sigill(ss, fs, trap_stats_);
#endif
}

void FlatGuestExecutor::record_unhandled_fault_internal(int sig,
                                                      void* fault_addr,
                                                      const void* ss_void) noexcept {
#if !defined(__x86_64__)
  (void)sig;
  (void)fault_addr;
  (void)ss_void;
#else
  const auto& ss = *static_cast<const _STRUCT_X86_THREAD_STATE64*>(ss_void);
  last_fault_ = {};
  last_fault_.signal = sig;
  last_fault_.rip = ss.__rip;
  last_fault_.fault_addr = reinterpret_cast<std::uint64_t>(fault_addr);
  last_fault_.rax = ss.__rax;
  last_fault_.rbx = ss.__rbx;
  last_fault_.rcx = ss.__rcx;
  last_fault_.rdx = ss.__rdx;
  last_fault_.rdi = ss.__rdi;
  last_fault_.rsi = ss.__rsi;
  last_fault_.rbp = ss.__rbp;
  last_fault_.rsp = ss.__rsp;
  for (std::size_t i = 0; i < modules_.size(); ++i) {
    const auto& mod = modules_[i];
    const std::uint64_t base = reinterpret_cast<std::uint64_t>(mod.arena);
    if (ss.__rip >= base && ss.__rip < base + mod.arena_size) {
      last_fault_.module_index = i;
      last_fault_.module_rel_rip = ss.__rip - mod.load_bias;
      const std::size_t avail = static_cast<std::size_t>((base + mod.arena_size) - ss.__rip);
      const std::size_t n = std::min<std::size_t>(avail, last_fault_.code_bytes.size());
      std::memcpy(last_fault_.code_bytes.data(), reinterpret_cast<const void*>(ss.__rip), n);
      break;
    }
  }
  // If stack is inside guest_stack_alloc_, try reading return address from [rbp + 8] or [rsp].
  if (guest_stack_alloc_ != nullptr) {
    const std::uint64_t gs_lo = reinterpret_cast<std::uint64_t>(guest_stack_alloc_);
    const std::uint64_t gs_hi = gs_lo + guest_stack_size_;
    std::uint64_t probe_va = 0ULL;
    if (ss.__rbp >= gs_lo && ss.__rbp + 16U <= gs_hi && ss.__rbp >= ss.__rsp && (ss.__rbp - ss.__rsp) < 4096U) {
      std::memcpy(&probe_va, reinterpret_cast<const void*>(ss.__rbp + 8U), 8U);
    } else if (ss.__rsp >= gs_lo && ss.__rsp + 8U <= gs_hi) {
      std::memcpy(&probe_va, reinterpret_cast<const void*>(ss.__rsp), 8U);
    }
    if (probe_va != 0ULL) {
      last_fault_.caller_rip = probe_va;
      for (std::size_t i = 0; i < modules_.size(); ++i) {
        const auto& mod = modules_[i];
        const std::uint64_t base = reinterpret_cast<std::uint64_t>(mod.arena);
        if (probe_va >= base && probe_va < base + mod.arena_size) {
          last_fault_.caller_module_index = i;
          last_fault_.caller_module_rel_rip = probe_va - mod.load_bias;
          break;
        }
      }
    }
  }
#endif
}

}  // namespace ps5::cpu_x86
