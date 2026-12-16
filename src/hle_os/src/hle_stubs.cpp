#include "ps5/hle_os/stubs.hpp"
#include "ps5/hle_os/agc_register_defaults.hpp"

#include <map>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <pthread.h>
#include <set>
#include <string>
#include <thread>
#include <time.h>
#include <unordered_map>
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

extern "C" __attribute__((weak)) void ps5_gpu_note_apr_write(std::uint64_t /*dst*/, std::uint64_t /*len*/, std::uint32_t /*fid*/) noexcept {}
extern "C" __attribute__((weak)) void ps5_gpu_set_submit_queue(std::uint32_t /*is_acb*/, std::uint64_t /*queue_id*/) noexcept {}

namespace ps5::hle_os {
namespace {

thread_local std::int32_t guest_errno = 0;
thread_local const std::uint64_t* g_tls_guest_stack_args = nullptr;
thread_local std::uint64_t g_tls_pthread_self = 0ULL;
thread_local std::unordered_map<std::uint64_t, std::uint64_t> g_tls_pthread_specific{};

std::atomic<std::uint64_t> g_next_tls_runtime_id{1ULL};
std::atomic<std::uint64_t> g_next_sync_runtime_id{1ULL};
std::mutex g_table_init_mu;

struct ThreadTlsCache {
  std::unordered_map<std::uint64_t, void*> blocks;
  ~ThreadTlsCache() {
    for (auto& [_, ptr] : blocks) {
      std::free(ptr);
    }
  }
};

thread_local ThreadTlsCache g_thread_tls_cache{};

constexpr std::uint32_t kSceFiberErrNull = 0x80590001U;
constexpr std::uint32_t kSceFiberErrAlignment = 0x80590002U;
constexpr std::uint32_t kSceFiberErrRange = 0x80590003U;
constexpr std::uint32_t kSceFiberErrInvalid = 0x80590004U;
constexpr std::uint32_t kSceFiberErrPermission = 0x80590005U;
constexpr std::uint32_t kSceFiberErrState = 0x80590006U;
constexpr std::uint64_t kFiberMagic = 0x5245424946355041ULL;
constexpr std::size_t kHostFiberStackBytes = 512U * 1024U;

enum class GuestFiberState : std::uint32_t {
  Idle = 1,
  Running = 2,
  Suspended = 3,
};

struct FiberRecord {
  std::uint64_t object_va = 0ULL;
  std::uint64_t entry = 0ULL;
  std::uint64_t arg_on_init = 0ULL;
  std::uint64_t guest_context = 0ULL;
  std::uint64_t guest_context_size = 0ULL;
  std::atomic<GuestFiberState> state{GuestFiberState::Idle};
  bool started = false;
  void* saved_sp = nullptr;
  void* host_stack = nullptr;
  std::size_t host_stack_size = 0U;
  std::vector<std::uint8_t> bbcpu_state;

  ~FiberRecord() {
    if (host_stack != nullptr && host_stack != reinterpret_cast<void*>(static_cast<std::uintptr_t>(guest_context))) {
      (void)munmap(host_stack, host_stack_size);
    }
  }
};

struct FiberTable {
  std::mutex mu;
  std::unordered_map<std::uint64_t, std::shared_ptr<FiberRecord>> entries;
};

constexpr std::uint32_t kSceKernelErrEbusy = 0x80020010U;
constexpr std::uint32_t kSceKernelErrEtimedout = 0x8002003cU;
constexpr std::int32_t kPosixEtimedout = 60;

struct SemaWaiter {
  std::int32_t requested;
  bool granted = false;
};

struct SemaState {
  std::deque<SemaWaiter*> waiting;
  std::int32_t count = 0;
  std::int32_t max_count = 1;
  // iter22 (grokie): bookkeeping for the stall dump (cheap; always on).
  std::string name;
  std::uint64_t create_caller = 0;
  std::uint64_t signals = 0, signal_units = 0, signal_rejected = 0, last_signal_caller = 0;
  std::uint64_t waits = 0, wait_units = 0, wait_timeouts = 0, polls_ok = 0, last_wait_caller = 0;
  std::int32_t last_rejected_signal = 0;
};

struct SemaTable {
  std::mutex mu;
  std::condition_variable cv;
  std::uint64_t next_handle = 0x10000ULL;
  std::unordered_map<std::uint64_t, SemaState> entries;
  bool shutting_down = false;
};

struct HostEventFlag {
  std::mutex mu;
  std::condition_variable cv;
  std::uint64_t pattern = 0ULL;
  bool deleted = false;
};

struct alignas(16) ScePthreadStubBlock {
  std::uint32_t tid = 0U;
  std::uint32_t state = 1U;
  std::uint64_t self_ptr = 0ULL;
  std::array<std::uint8_t, 512> rest{};
};

constexpr std::uint64_t kHostMutexMagic = 0x4D5458355053355FULL;
constexpr std::uint64_t kHostCondMagic = 0x434E44355053355FULL;
constexpr std::uint64_t kHostRwlockMagic = 0x52574C355053355FULL;

struct HostMutexRecord {
  std::uint64_t magic = kHostMutexMagic;
  pthread_mutex_t mtx{};
  bool ok = false;
  bool destroyed = false;

  explicit HostMutexRecord(int ptype) noexcept {
    pthread_mutexattr_t attr{};
    if (pthread_mutexattr_init(&attr) == 0) {
      (void)pthread_mutexattr_settype(&attr, ptype);
      ok = (pthread_mutex_init(&mtx, &attr) == 0);
      (void)pthread_mutexattr_destroy(&attr);
    } else {
      ok = (pthread_mutex_init(&mtx, nullptr) == 0);
    }
  }
  ~HostMutexRecord() {
    magic = 0ULL;
    if (ok) {
      (void)pthread_mutex_destroy(&mtx);
    }
  }
};

struct HostCondRecord {
  std::uint64_t magic = kHostCondMagic;
  pthread_cond_t cv{};
  bool ok = false;
  bool destroyed = false;

  HostCondRecord() noexcept { ok = (pthread_cond_init(&cv, nullptr) == 0); }
  ~HostCondRecord() {
    magic = 0ULL;
    if (ok) {
      (void)pthread_cond_destroy(&cv);
    }
  }
};

struct HostRwlockRecord {
  std::uint64_t magic = kHostRwlockMagic;
  pthread_rwlock_t rw{};
  bool ok = false;
  bool destroyed = false;

  HostRwlockRecord() noexcept { ok = (pthread_rwlock_init(&rw, nullptr) == 0); }
  ~HostRwlockRecord() {
    magic = 0ULL;
    if (ok) {
      (void)pthread_rwlock_destroy(&rw);
    }
  }
};

struct GuestKernelEvent {
  std::uint64_t ident = 0ULL;
  std::int16_t filter = 0;
  std::uint16_t flags = 0U;
  std::uint32_t fflags = 0U;
  std::int64_t data = 0LL;
  std::uint64_t udata = 0ULL;
};
static_assert(sizeof(GuestKernelEvent) == 32U);

constexpr std::int16_t kEvfiltUser = -11;
constexpr std::int16_t kEvfiltAmpr = -25;

struct HostEqueue {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<GuestKernelEvent> pending;
  std::unordered_map<std::uint64_t, std::uint64_t> ampr_udata;
  std::unordered_map<std::uint64_t, std::uint64_t> user_udata;
  bool deleted = false;
  bool watches_flips = false;
  std::uint64_t flip_udata = 0;
  std::uint32_t flip_event_count = 0;
};

struct GuestAmprCmdBuffer {
  std::uint16_t type = 0U;
  std::uint16_t recording = 0U;
  std::uint32_t offset = 0U;
  std::uint32_t num_commands = 0U;
  std::uint32_t size = 0U;
  std::uint64_t base = 0ULL;
};
static_assert(sizeof(GuestAmprCmdBuffer) == 0x18U);

enum class GuestAmprOp : std::uint32_t {
  ReadFile = 1U,
  WriteAddress = 2U,
  WaitOnAddress = 4U,
  WriteKernelEventQueue = 6U,
  AmmMap = 17U,
  AmmUnmap = 19U,
};

struct GuestAmprEncodedCmd {
  GuestAmprOp op = GuestAmprOp::WriteAddress;
  std::uint32_t arg_u32 = 0U;
  std::uint64_t a0 = 0ULL;
  std::uint64_t a1 = 0ULL;
  std::uint64_t a2 = 0ULL;
  std::uint64_t a3 = 0ULL;
};

template <typename T, std::size_t Capacity>
struct SyncSlab {
  static constexpr std::size_t kStride = (sizeof(T) + 63U) & ~std::size_t{63U};
  std::uint8_t* base = nullptr;
  std::uint64_t base_addr = 0ULL;
  std::uint64_t end_addr = 0ULL;
  std::atomic<std::size_t> next_index{0U};

  SyncSlab() noexcept {
    void* mem = mmap(nullptr, Capacity * kStride, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem != MAP_FAILED) {
      base = static_cast<std::uint8_t*>(mem);
      base_addr = reinterpret_cast<std::uintptr_t>(base);
      end_addr = base_addr + Capacity * kStride;
    }
  }
  ~SyncSlab() {
    if (base != nullptr) {
      const std::size_t count =
          std::min<std::size_t>(next_index.load(std::memory_order_relaxed), Capacity);
      for (std::size_t i = 0; i < count; ++i) {
        reinterpret_cast<T*>(base + i * kStride)->~T();
      }
      (void)munmap(base, Capacity * kStride);
    }
  }

  template <typename... Args>
  std::shared_ptr<T> make_shared(Args&&... args) noexcept {
    if (base != nullptr) {
      const std::size_t idx = next_index.fetch_add(1U, std::memory_order_relaxed);
      if (idx < Capacity) {
        T* ptr = new (base + idx * kStride) T(std::forward<Args>(args)...);
        return std::shared_ptr<T>(ptr, [](T*) noexcept {});
      }
    }
    return std::make_shared<T>(std::forward<Args>(args)...);
  }

  T* fast_get(std::uint64_t handle) const noexcept {
    if (handle >= base_addr && handle < end_addr && ((handle - base_addr) % kStride) == 0ULL) {
      auto* rec = reinterpret_cast<T*>(static_cast<std::uintptr_t>(handle));
      if (!rec->destroyed) {
        return rec;
      }
    }
    return nullptr;
  }
};

struct LinkedGuestModule {
  std::string path;
  ModuleExports exports;
};

// Opt-in counters: no per-call logging, clock reads, or diagnostic mutexes.
// Rows are never recycled, preserving lifecycle history for reused guest addresses.
// A row belongs to one host thread/object/operation; snapshots are approximate
// while that thread runs, but completed snapshots retain exact cumulative totals.
bool sync_counters_on() noexcept {
  static const bool enabled = [] {
    const char* value = std::getenv("PS5_SYNC_COUNTERS");
    return value != nullptr && std::strcmp(value, "0") != 0;
  }();
  return enabled;
}

const char* sync_counter_op(HleStubId id) noexcept {
  switch (id) {
    case HleStubId::KernelCreateSema: return "sema_create";
    case HleStubId::KernelDeleteSema: return "sema_delete";
    case HleStubId::KernelSignalSema: return "sema_signal";
    case HleStubId::KernelPollSema: return "sema_poll";
    case HleStubId::KernelWaitSema: return "sema_wait";
    case HleStubId::KernelCreateEventFlag: return "evf_create";
    case HleStubId::KernelDeleteEventFlag: return "evf_delete";
    case HleStubId::KernelSetEventFlag: return "evf_set";
    case HleStubId::KernelClearEventFlag: return "evf_clear";
    case HleStubId::KernelWaitEventFlag: return "evf_wait";
    case HleStubId::KernelPollEventFlag: return "evf_poll";
    case HleStubId::KernelPthreadCondInit: return "cond_init";
    case HleStubId::KernelPthreadCondDestroy: return "cond_destroy";
    case HleStubId::KernelPthreadCondSignal: return "cond_signal";
    case HleStubId::KernelPthreadCondBroadcast: return "cond_broadcast";
    case HleStubId::KernelPthreadCondWait: return "cond_wait";
    case HleStubId::KernelPthreadCondTimedwait: return "cond_timedwait";
    case HleStubId::PosixCondTimedwait: return "cond_posix_timedwait";
    default: return nullptr;
  }
}

// iter11: defined after the PS5_TRACE_THREADS helpers; dump-time only.
std::string diag_label_for_self(std::uint64_t self);
bool diag_on() noexcept;

struct SyncCounterRow {
  std::atomic<unsigned> ready{0}; // 0 empty, 1 publishing, 2 immutable key ready
  std::uint64_t object = 0, thread = 0;
  std::uint64_t guest_self = 0;  // iter11: guest pthread self at row creation (name lookup at dump)
  HleStubId op{};
  std::atomic<std::uint64_t> calls{0}, ok{0}, errors{0};
  std::atomic<std::uint64_t> a1{0}, a2{0}, output_handle{0};
  std::atomic<std::int64_t> last_rc{0};
};

struct SyncCounters {
  std::array<SyncCounterRow, 8192> rows{};
  std::atomic<std::uint64_t> dropped{0};

  SyncCounterRow* begin(HleStubId op, std::uint64_t object,
                        std::uint64_t a1, std::uint64_t a2) noexcept {
    const auto tid = reinterpret_cast<std::uintptr_t>(pthread_self());
    std::uint64_t hash = object ^ (tid >> 4) ^ (static_cast<std::uint64_t>(op) * 0x9e3779b97f4a7c15ULL);
    hash ^= hash >> 33;
    for (std::size_t n = 0; n < rows.size(); ++n) {
      auto& r = rows[(hash + n) % rows.size()];
      unsigned state = r.ready.load(std::memory_order_acquire);
      if (state == 0) {
        if (r.ready.compare_exchange_strong(state, 1, std::memory_order_acq_rel)) {
          r.object = object;
          r.thread = tid;
          r.guest_self = g_tls_pthread_self;
          r.op = op;
          r.ready.store(2, std::memory_order_release);
          state = 2;
        }
      }
      if (state != 2 || r.object != object || r.thread != tid || r.op != op) continue;
      r.a1.store(a1, std::memory_order_relaxed);
      r.a2.store(a2, std::memory_order_relaxed);
      r.calls.fetch_add(1, std::memory_order_relaxed);
      return &r;
    }
    dropped.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }

  void dump(std::FILE* out) const noexcept {
    std::fprintf(out, "=== SYNC COUNTERS (cumulative, per host thread; live snapshot; dropped=%llu) ===\n",
                 static_cast<unsigned long long>(dropped.load(std::memory_order_relaxed)));
    for (const auto& r : rows) {
      if (r.ready.load(std::memory_order_acquire) != 2) continue;
      const auto ok = r.ok.load(std::memory_order_relaxed);
      const auto errors = r.errors.load(std::memory_order_relaxed);
      const auto calls = r.calls.load(std::memory_order_relaxed);
      std::fprintf(out, "  tid=%#llx%s op=%s obj=%#llx calls=%llu ok=%llu errors=%llu pending=%llu a1=%#llx a2=%#llx rc=%lld output=%#llx\n",
                   static_cast<unsigned long long>(r.thread), diag_label_for_self(r.guest_self).c_str(),
                   sync_counter_op(r.op),
                   static_cast<unsigned long long>(r.object), static_cast<unsigned long long>(calls),
                   static_cast<unsigned long long>(ok), static_cast<unsigned long long>(errors),
                   static_cast<unsigned long long>(calls >= ok + errors ? calls - ok - errors : 0),
                   static_cast<unsigned long long>(r.a1.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(r.a2.load(std::memory_order_relaxed)),
                   static_cast<long long>(r.last_rc.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(r.output_handle.load(std::memory_order_relaxed)));
    }
  }
};

struct SyncTable {
  std::unique_ptr<SyncCounters> counters = sync_counters_on() ? std::make_unique<SyncCounters>() : nullptr;
  std::mutex modules_mu;
  std::vector<LinkedGuestModule> modules{1};  // handle 0 is the main executable
  std::uint64_t runtime_id = 0ULL;
  std::mutex mu;
  std::mutex vm_mu;
  std::mutex umtx_mu;
  std::condition_variable umtx_cv;
  std::uint64_t next_mutexattr = 0x20000ULL;
  std::unordered_map<std::uint64_t, int> attr_types;
  SyncSlab<HostMutexRecord, 65536> mutex_slab;
  SyncSlab<HostCondRecord, 32768> cond_slab;
  SyncSlab<HostRwlockRecord, 16384> rwlock_slab;
  std::unordered_map<std::uint64_t, std::shared_ptr<HostMutexRecord>> mutex_by_handle;
  std::unordered_map<std::uint64_t, std::shared_ptr<HostMutexRecord>> mutex_by_guest_addr;
  std::unordered_map<std::uint64_t, std::shared_ptr<HostCondRecord>> cond_by_handle;
  std::unordered_map<std::uint64_t, std::shared_ptr<HostCondRecord>> cond_by_guest_addr;
  std::unordered_map<std::uint64_t, std::shared_ptr<HostRwlockRecord>> rwlock_by_handle;
  std::unordered_map<std::uint64_t, std::shared_ptr<HostRwlockRecord>> rwlock_by_guest_addr;
  std::vector<std::shared_ptr<HostMutexRecord>> retired_mutexes;
  std::vector<std::shared_ptr<HostCondRecord>> retired_conds;
  std::vector<std::shared_ptr<HostRwlockRecord>> retired_rwlocks;
  bool user_initialized = false;
  bool login_pending = false;
  std::uint64_t next_key = 1ULL;
  std::deque<ScePthreadStubBlock> created_threads;
  std::uint32_t next_tid = 100002U;
  std::uint64_t next_equeue = 0x30000ULL;
  std::unordered_map<std::uint64_t, std::shared_ptr<HostEqueue>> equeues;
  std::uint64_t next_event_flag = 0x40000ULL;
  std::unordered_map<std::uint64_t, std::shared_ptr<HostEventFlag>> event_flags;
  std::uint32_t next_apr_id = 1U;
  std::unordered_map<std::string, std::uint32_t> apr_path_to_id;
  std::unordered_map<std::uint32_t, int> apr_id_to_fd;
  std::unordered_map<std::uint64_t, std::vector<GuestAmprEncodedCmd>> ampr_queues;
  std::unordered_map<std::uint64_t, std::uint64_t> ampr_base_to_cb;
  struct AmprWorkerQueue {
    struct Job {
      std::vector<GuestAmprEncodedCmd> cmds;
      std::size_t cursor = 0U;
      std::uint32_t id = 0U;
    };
    std::mutex submit_mu;
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable done_cv;
    std::deque<Job> pending;
    std::set<std::uint32_t> outstanding;
    std::uint32_t next_id = 1U;
    bool running = false;
    bool started = false;
    bool stop = false;
    std::thread worker;

    ~AmprWorkerQueue() {
      {
        std::lock_guard<std::mutex> lock(mu);
        stop = true;
      }
      cv.notify_all();
      done_cv.notify_all();
      if (worker.joinable()) {
        worker.join();
      }
    }
  };
  AmprWorkerQueue amm_worker;
  AmprWorkerQueue apr_worker;
  struct VideoOutFlipRegistration {
    std::uint64_t equeue = 0ULL;
    std::int32_t handle = 0;
    std::uint64_t udata = 0ULL;
  };
  std::vector<VideoOutFlipRegistration> flip_events;
  std::atomic<std::uint64_t> vblank_count{1ULL};
  std::atomic<std::int64_t> last_flip_arg{0};
  std::atomic<std::uint64_t> last_flip_time_us{0ULL};
  std::atomic<bool> shutting_down{false};
  struct ActiveWait {
    const char* kind = "";
    std::uint64_t target = 0ULL;
    std::uint64_t a1 = 0ULL;
    std::uint64_t a2 = 0ULL;
    bool has_timeout = false;
  };
  std::mutex wait_mu;
  std::unordered_map<std::uint64_t, ActiveWait> active_waits;
  struct AprReadNote {
    std::uint32_t file_id = 0U;
    std::uint64_t offset = 0ULL;
    std::uint64_t size = 0ULL;
    std::uint64_t dst = 0ULL;
    std::size_t done = 0U;
  };
  std::array<AprReadNote, 16> recent_reads{};
  std::atomic<std::uint64_t> recent_reads_idx{0ULL};
};

struct ScopedWaitTrack {
  SyncTable* sync = nullptr;
  std::uint64_t tid = 0ULL;
  ScopedWaitTrack(SyncTable* s, const char* kind, std::uint64_t target,
                  std::uint64_t a1, std::uint64_t a2, bool has_timeout) noexcept
      : sync(s) {
    if (sync != nullptr) {
      tid = reinterpret_cast<std::uintptr_t>(pthread_self());
      std::lock_guard<std::mutex> lk(sync->wait_mu);
      sync->active_waits[tid] = SyncTable::ActiveWait{kind, target, a1, a2, has_timeout};
    }
  }
  ~ScopedWaitTrack() {
    if (sync != nullptr) {
      std::lock_guard<std::mutex> lk(sync->wait_mu);
      sync->active_waits.erase(tid);
    }
  }
};

bool ampr_wait_satisfied(std::uint32_t compare,
                         std::uint64_t value,
                         std::uint64_t reference) noexcept {
  constexpr std::uint64_t kSign = 1ULL << 63U;
  switch (compare) {
    case 0U:
      return value == reference;
    case 1U:
      return value > reference;
    case 2U:
      return value < reference;
    case 3U:
      return value != reference;
    case 4U:
      return (value - reference) < kSign;
    case 5U:
      return (value ^ kSign) > (reference ^ kSign);
    case 6U:
      return (value ^ kSign) < (reference ^ kSign);
    default:
      return true;
  }
}

// iter25: live AMM mappings (va -> size, direct-memory phys or UINT64_MAX for anonymous). Guarded
// by sync->vm_mu.
struct AmmLive { std::uint64_t size; std::uint64_t phys; };
std::map<std::uint64_t, AmmLive> g_amm_live;

std::size_t execute_ampr_cmds(HleRuntime& rt,
                              SyncTable* sync,
                              const std::vector<GuestAmprEncodedCmd>& cmds,
                              std::size_t start_idx,
                              bool allow_defer) noexcept {
  for (std::size_t idx = start_idx; idx < cmds.size(); ++idx) {
    const auto& cmd = cmds[idx];
    switch (cmd.op) {
      case GuestAmprOp::AmmMap: {
        std::lock_guard<std::mutex> lock(sync->vm_mu);
        std::uint64_t addr = cmd.a0;
        const std::uint64_t sz = (cmd.a1 + 16383ULL) & ~16383ULL;
        if (sz > 0ULL) {
          // iter25: a re-map of a live AMM range first drops the old pages + budget.
          if (const auto old = g_amm_live.find(cmd.a0); old != g_amm_live.end()) {
            (void)rt.vm.unmap_to_reserved(old->first, old->second.size, old->second.phys);
            if (old->second.phys != UINT64_MAX) rt.libkernel.release_direct_memory(old->second.phys);
            g_amm_live.erase(old);
          }
          auto region = rt.libkernel.allocate_direct_memory(sz, 16384ULL);
          bool mapped = false;
          if (region.has_value()) {
            mapped = rt.vm.map_direct(addr, sz, 0x33U, true, 16384ULL, region->phys_addr,
                                      region->size, 0ULL);
            if (!mapped) {
              std::uint64_t reserve_addr = cmd.a0;
              if (rt.vm.reserve(reserve_addr, sz, true, 16384ULL)) {
                addr = cmd.a0;
                mapped = rt.vm.map_direct(addr, sz, 0x33U, true, 16384ULL, region->phys_addr,
                                          region->size, 0ULL);
              }
            }
          }
          if (std::getenv("PS5_TRACE_MEMORY") != nullptr) {
            std::fprintf(stderr, "[memory] amm map address=%#llx size=%#llx mapped=%d\n",
                         static_cast<unsigned long long>(cmd.a0),
                         static_cast<unsigned long long>(sz), mapped ? 1 : 0);
          }
          std::uint64_t live_phys = mapped ? region->phys_addr : UINT64_MAX;
          if (!mapped && region.has_value()) {
            rt.libkernel.release_direct_memory(region->phys_addr);
          }
          if (!mapped) {
            // iter25: direct-memory budget exhausted (AMM maps were never freed, so Wolverine's
            // streaming ran it dry after ~5 min and the DAT1 parser hit PROT_NONE pages:
            // SIGBUS at 0xb1291d0000). Back the range with anonymous pages instead.
            mapped = rt.vm.map_anonymous_fixed(cmd.a0, sz);
            static std::atomic<int> s_amm_fallback{0};
            if (s_amm_fallback.fetch_add(1) < 6) {
              std::fprintf(stderr, "[amm] map fallback address=%#llx size=%#llx dmem=%d anon=%d live=%zu\n",
                           static_cast<unsigned long long>(cmd.a0), static_cast<unsigned long long>(sz),
                           region.has_value() ? 1 : 0, mapped ? 1 : 0, g_amm_live.size());
            }
          }
          if (!mapped && rt.guest_map_mem_hook != nullptr) {
            std::uint64_t out_va = 0ULL;
            (void)rt.guest_map_mem_hook(rt.guest_map_mem_user_data, cmd.a0,
                                        static_cast<std::size_t>(sz), out_va);
          }
          if (mapped) g_amm_live[cmd.a0] = AmmLive{sz, live_phys};
        }
        break;
      }
      case GuestAmprOp::ReadFile: {
        int native_fd = -1;
        {
          std::lock_guard<std::mutex> lock(sync->vm_mu);
          if (const auto it = sync->apr_id_to_fd.find(cmd.arg_u32);
              it != sync->apr_id_to_fd.end()) {
            native_fd = rt.app_files.native_fd(it->second);
          }
        }
        if (native_fd >= 0 && cmd.a0 != 0ULL && cmd.a1 > 0ULL) {
          std::size_t done = 0U;
          auto* dst = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(cmd.a0));
          while (done < cmd.a1) {
            const ssize_t n =
                ::pread(native_fd, dst + done, static_cast<std::size_t>(cmd.a1 - done),
                        static_cast<off_t>(cmd.a2 + done));
            if (n <= 0) {
              break;
            }
            done += static_cast<std::size_t>(n);
          }
          const std::uint64_t slot = sync->recent_reads_idx.fetch_add(1ULL, std::memory_order_relaxed) % 16ULL;
          sync->recent_reads[slot] = SyncTable::AprReadNote{cmd.arg_u32, cmd.a2, cmd.a1, cmd.a0, done};
          if (done > 0U && ps5_gpu_note_apr_write != nullptr) {
            ps5_gpu_note_apr_write(cmd.a0, static_cast<std::uint64_t>(done), cmd.arg_u32);
          }
        }
        break;
      }
      case GuestAmprOp::WriteAddress: {
        if (cmd.a0 != 0ULL) {
          auto* p = reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(cmd.a0));
          __atomic_store_n(p, cmd.a1, __ATOMIC_RELEASE);
        }
        break;
      }
      case GuestAmprOp::WriteKernelEventQueue: {
        std::shared_ptr<HostEqueue> eq;
        {
          std::lock_guard<std::mutex> lock(sync->mu);
          if (const auto it = sync->equeues.find(cmd.a0); it != sync->equeues.end()) {
            eq = it->second;
          }
        }
        if (eq) {
          std::lock_guard<std::mutex> qlock(eq->mu);
          std::uint64_t udata = 0ULL;
          if (const auto uit = eq->ampr_udata.find(cmd.a1); uit != eq->ampr_udata.end()) {
            udata = uit->second;
          }
          eq->pending.push_back(GuestKernelEvent{
              .ident = cmd.a1,
              .filter = kEvfiltAmpr,
              .flags = 0U,
              .fflags = 0U,
              .data = static_cast<std::int64_t>(cmd.a2),
              .udata = udata,
          });
          eq->cv.notify_all();
        }
        break;
      }
      case GuestAmprOp::WaitOnAddress: {
        if (cmd.a0 != 0ULL) {
          const auto* p =
              reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(cmd.a0));
          auto is_ready = [&]() noexcept {
            const std::uint64_t cur = __atomic_load_n(p, __ATOMIC_ACQUIRE);
            return ampr_wait_satisfied(cmd.arg_u32, cur, cmd.a1);
          };
          if (!is_ready()) {
            if (allow_defer) {
              if (std::getenv("PS5_TRACE_MEMORY") != nullptr) {
                std::fprintf(stderr,
                             "[memory] ampr defer wait addr=%#llx cmp=%u ref=%#llx cur=%#llx\n",
                             static_cast<unsigned long long>(cmd.a0), cmd.arg_u32,
                             static_cast<unsigned long long>(cmd.a1),
                             static_cast<unsigned long long>(__atomic_load_n(p, __ATOMIC_ACQUIRE)));
              }
              return idx;
            }
            const auto wait_start = std::chrono::steady_clock::now();
            bool reported_stall = false;
            while (!is_ready() && !sync->shutting_down.load(std::memory_order_acquire)) {
              (void)::usleep(50);
              if (!reported_stall &&
                  std::chrono::steady_clock::now() - wait_start > std::chrono::seconds(2)) {
                reported_stall = true;
                std::fprintf(stderr,
                             "[ampr-wait] STALLED >2s addr=%#llx cmp=%u ref=%#llx cur=%#llx\n",
                             static_cast<unsigned long long>(cmd.a0), cmd.arg_u32,
                             static_cast<unsigned long long>(cmd.a1),
                             static_cast<unsigned long long>(__atomic_load_n(p, __ATOMIC_ACQUIRE)));
              }
            }
          }
        }
        break;
      }
      case GuestAmprOp::AmmUnmap: {
        // iter25: real unmap. Release every live AMM mapping that starts inside the range and
        // fits in it (partial unmaps of a mapping are left mapped, as before).
        static const bool s_amm_unmap = [] {
          const char* e = std::getenv("PS5_AMM_UNMAP");
          return e == nullptr || e[0] != '0';
        }();
        if (!s_amm_unmap) break;
        std::lock_guard<std::mutex> lock(sync->vm_mu);
        const std::uint64_t lo = cmd.a0;
        const std::uint64_t len = (cmd.a1 + 16383ULL) & ~16383ULL;
        for (auto it = g_amm_live.lower_bound(lo); it != g_amm_live.end() && it->first - lo < len;) {
          if (it->first + it->second.size > lo + len) { ++it; continue; }
          (void)rt.vm.unmap_to_reserved(it->first, it->second.size, it->second.phys);
          if (it->second.phys != UINT64_MAX) rt.libkernel.release_direct_memory(it->second.phys);
          it = g_amm_live.erase(it);
        }
        break;
      }
    }
  }
  return cmds.size();
}

inline HostMutexRecord* fast_mutex_lookup(SyncTable* sync,
                                          std::uint64_t mutex_ptr,
                                          bool host_pointers_valid,
                                          GuestReadU64Hook read_hook) noexcept {
  if (!host_pointers_valid || read_hook != nullptr || mutex_ptr < 0x10000ULL) {
    return nullptr;
  }
  std::uint64_t handle = 0ULL;
  std::memcpy(&handle, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(mutex_ptr)),
              sizeof(handle));
  return sync->mutex_slab.fast_get(handle);
}

inline HostCondRecord* fast_cond_lookup(SyncTable* sync,
                                        std::uint64_t cond_ptr,
                                        bool host_pointers_valid,
                                        GuestReadU64Hook read_hook) noexcept {
  if (!host_pointers_valid || read_hook != nullptr || cond_ptr < 0x10000ULL) {
    return nullptr;
  }
  std::uint64_t handle = 0ULL;
  std::memcpy(&handle, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(cond_ptr)),
              sizeof(handle));
  return sync->cond_slab.fast_get(handle);
}

inline HostRwlockRecord* fast_rwlock_lookup(SyncTable* sync,
                                            std::uint64_t rwlock_ptr,
                                            bool host_pointers_valid,
                                            GuestReadU64Hook read_hook) noexcept {
  if (!host_pointers_valid || read_hook != nullptr || rwlock_ptr < 0x10000ULL) {
    return nullptr;
  }
  std::uint64_t handle = 0ULL;
  std::memcpy(&handle, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(rwlock_ptr)),
              sizeof(handle));
  return sync->rwlock_slab.fast_get(handle);
}

std::atomic<SyncTable*> g_last_sync_table_ptr{nullptr};
std::atomic<std::uint32_t> g_inflight_kernel_reads{0U};
std::atomic<std::uint64_t> g_total_kernel_reads{0ULL};

SyncTable* ensure_sync_table(std::shared_ptr<void>& slot) noexcept {
  if (void* p = slot.get(); p != nullptr) {
    return static_cast<SyncTable*>(p);
  }
  std::lock_guard<std::mutex> lock(g_table_init_mu);
  if (!slot) {
    auto tbl = std::make_shared<SyncTable>();
    tbl->runtime_id = g_next_sync_runtime_id.fetch_add(1ULL, std::memory_order_relaxed);
    slot = std::move(tbl);
  }
  auto* ptr = static_cast<SyncTable*>(slot.get());
  g_last_sync_table_ptr.store(ptr, std::memory_order_release);
  return ptr;
}

// gemini 31o-r42 / 32u (Claude Round 42 & Round 99): live flip-submit, last-flip-thread, prompt & pad-press hooks.
struct LastFlipThreadState {
  std::atomic<std::uint64_t> host_tid{0};
  std::atomic<std::uint16_t> stub{0};
  std::atomic<bool> in_call{false};
  std::atomic<std::uint64_t> a0{0};
  std::atomic<std::uint64_t> a1{0};
  std::atomic<std::uint64_t> calls{0};
  std::atomic<std::int64_t> rc{0};
  std::mutex sync_mu;
  std::shared_ptr<void> sync_slot;
};
LastFlipThreadState& last_flip_thread_state() noexcept {
  static LastFlipThreadState* s = new LastFlipThreadState();
  return *s;
}
static std::atomic<std::uint64_t> g_pad_first_press_ms{0ULL};
static std::atomic<std::uint32_t> g_prompt_active_flip{0U};
static std::atomic<std::uint64_t> g_last_vo_flip_count{0ULL};
struct LiveKbdPadState {
  std::atomic<std::uint32_t> buttons{0U};
  std::atomic<std::uint8_t> lx{0x80U};
  std::atomic<std::uint8_t> ly{0x80U};
  std::atomic<std::uint8_t> l2{0U};
  std::atomic<std::uint8_t> r2{0U};
};
static LiveKbdPadState g_kbd_pad{};

extern "C" {
std::atomic<std::uint64_t> ps5_vo_submit_flip_calls{0};  // NOLINT
std::atomic<std::uint64_t> ps5_vo_submit_flip_rejects{0};  // NOLINT
std::atomic<std::uint64_t> ps5_vo_flip_done_events{0};  // NOLINT
std::uint64_t ps5_hle_pad_first_press_ms() noexcept {
  return g_pad_first_press_ms.load(std::memory_order_relaxed);
}
std::uint32_t ps5_hle_prompt_active_flip() noexcept {
  return g_prompt_active_flip.load(std::memory_order_relaxed);
}
void ps5_hle_note_prompt_active(std::uint32_t flip) noexcept {
  std::uint32_t expected = 0U;
  if (g_prompt_active_flip.compare_exchange_strong(expected, flip, std::memory_order_relaxed)) {
    std::fprintf(stderr, "[prompt-active] f%u Screen Reader 2-layer prompt detected\n", flip);
  }
}
void ps5_hle_set_kbd_pad_state(std::uint32_t buttons, std::uint8_t lx, std::uint8_t ly,
                               std::uint8_t l2, std::uint8_t r2,
                               const char* key_label, bool pressed) noexcept {
  g_kbd_pad.buttons.store(buttons, std::memory_order_relaxed);
  g_kbd_pad.lx.store(lx, std::memory_order_relaxed);
  g_kbd_pad.ly.store(ly, std::memory_order_relaxed);
  g_kbd_pad.l2.store(l2, std::memory_order_relaxed);
  g_kbd_pad.r2.store(r2, std::memory_order_relaxed);
  if (pressed && key_label != nullptr) {
    if (buttons != 0U && g_pad_first_press_ms.load(std::memory_order_relaxed) == 0ULL) {
      const auto now_ep_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
      std::uint64_t z = 0ULL;
      (void)g_pad_first_press_ms.compare_exchange_strong(z, now_ep_ms, std::memory_order_relaxed);
    }
    std::fprintf(stderr, "[kbd-pad] f%llu key=%s buttons=%#x lstick=(%u,%u) l2=%u r2=%u\n",
                 static_cast<unsigned long long>(g_last_vo_flip_count.load(std::memory_order_relaxed)),
                 key_label, buttons, static_cast<unsigned>(lx), static_cast<unsigned>(ly),
                 static_cast<unsigned>(l2), static_cast<unsigned>(r2));
    std::fflush(stderr);
  }
}
}

OrbisResult dispatch_flip_and_events(VideoOutStub& video_out,
                                     std::shared_ptr<void>& sync_slot,
                                     const LibKernelStub& libkernel,
                                     VideoOutFlipHook flip_hook,
                                     void* flip_user_data,
                                     std::int32_t handle,
                                     std::uint32_t buffer_index,
                                     std::int64_t flip_arg) noexcept {
  ps5_vo_submit_flip_calls.fetch_add(1, std::memory_order_relaxed);
  {
    auto& lfs = last_flip_thread_state();
    const std::uint64_t htid = reinterpret_cast<std::uintptr_t>(pthread_self());
    if (lfs.host_tid.load(std::memory_order_relaxed) != htid) {
      lfs.host_tid.store(htid, std::memory_order_relaxed);
    }
    if (sync_slot != nullptr) {
      std::lock_guard<std::mutex> lk(lfs.sync_mu);
      if (lfs.sync_slot == nullptr) lfs.sync_slot = sync_slot;
    }
  }
  const auto rc = video_out.submit_flip(handle, buffer_index);
  if (rc != kOrbisOk) {
    ps5_vo_submit_flip_rejects.fetch_add(1, std::memory_order_relaxed);
  }
  static const bool kFlipDiag = (std::getenv("PS5_FLIP_DIAG") != nullptr && std::atoi(std::getenv("PS5_FLIP_DIAG")) != 0);
  const std::uint64_t fnow = video_out.flip_count();
  g_last_vo_flip_count.store(fnow, std::memory_order_relaxed);
  if (kFlipDiag && fnow >= 810ULL) {
    static std::atomic<std::uint32_t> s_fc_logs{0U};
    if (s_fc_logs.fetch_add(1U, std::memory_order_relaxed) < 40U) {
      std::fprintf(stderr, "[flip-call] f%llu rc=%#x handle=%d buf=%u arg=%#llx host=%p\n",
                   static_cast<unsigned long long>(fnow), static_cast<unsigned>(rc), handle,
                   buffer_index, static_cast<unsigned long long>(flip_arg), static_cast<void*>(pthread_self()));
    }
  }
  // grokie iter13: PS5_TRACE_LATE=<flip> arms the GPU-completion/flip ring after that flip;
  // rejected flips are always recorded once armed (and the first 16 logged when the env is set).
  static const std::uint64_t s_late_flip = [] {
    const char* v = std::getenv("PS5_TRACE_LATE");
    return v != nullptr ? std::strtoull(v, nullptr, 10) : 0ULL;
  }();
  if (s_late_flip != 0ULL) {
    static std::atomic<std::uint64_t> s_flips{0}, s_rejects{0};
    if (rc != kOrbisOk) {
      if (s_rejects.fetch_add(1, std::memory_order_relaxed) < 16U) {
        std::fprintf(stderr, "[trace-late] flip REJECTED rc=%#x handle=%d index=%u arg=%#llx after %llu flips\n",
                     static_cast<unsigned>(rc), handle, buffer_index, static_cast<unsigned long long>(flip_arg),
                     static_cast<unsigned long long>(s_flips.load()));
      }
      agc_trace_late_note(0x1001U, static_cast<std::uint64_t>(static_cast<std::uint32_t>(handle)), buffer_index,
                          static_cast<std::uint64_t>(flip_arg), static_cast<std::uint32_t>(rc));
    } else {
      const std::uint64_t f = s_flips.fetch_add(1, std::memory_order_relaxed) + 1;
      if (f >= s_late_flip) agc_trace_late_arm();
      if (agc_trace_late_armed())
        agc_trace_late_note(0x1000U, static_cast<std::uint64_t>(static_cast<std::uint32_t>(handle)), buffer_index,
                            static_cast<std::uint64_t>(flip_arg), static_cast<std::uint32_t>(f));
    }
  }
  if (rc != kOrbisOk) {
    return rc;
  }
  const auto slot = video_out.buffer_slot(buffer_index);
  if (flip_hook != nullptr) {
    flip_hook(flip_user_data, buffer_index, slot, flip_arg);
  }
  auto* sync = ensure_sync_table(sync_slot);
  sync->last_flip_arg.store(flip_arg, std::memory_order_relaxed);
  sync->last_flip_time_us.store(libkernel.get_process_time_us(), std::memory_order_relaxed);
  std::vector<std::pair<std::shared_ptr<HostEqueue>, std::uint64_t>> notify_eqs;
  {
    std::lock_guard<std::mutex> lock(sync->mu);
    for (const auto& reg : sync->flip_events) {
      if (reg.handle == handle) {
        if (const auto it = sync->equeues.find(reg.equeue); it != sync->equeues.end()) {
          notify_eqs.emplace_back(it->second, reg.udata);
        }
      }
    }
  }
  for (const auto& [eq, udata] : notify_eqs) {
    std::lock_guard<std::mutex> qlock(eq->mu);
    eq->pending.push_back(GuestKernelEvent{
        .ident = 0ULL,
        .filter = -13,
        .flags = 0U,
        .fflags = 0U,
        .data = flip_arg,
        .udata = udata,
    });
    const std::size_t qsz = eq->pending.size();
    ps5_vo_flip_done_events.fetch_add(1, std::memory_order_relaxed);
    eq->cv.notify_all();
    if (kFlipDiag && fnow >= 810ULL) {
      static std::atomic<std::uint32_t> s_eqp_logs{0U};
      if (s_eqp_logs.fetch_add(1U, std::memory_order_relaxed) < 32U) {
        std::fprintf(stderr, "[flip-eq-push] f%llu eq=%p pending_after=%zu data=%#llx udata=%#llx\n",
                     static_cast<unsigned long long>(fnow), static_cast<void*>(eq.get()), qsz,
                     static_cast<unsigned long long>(flip_arg), static_cast<unsigned long long>(udata));
      }
    }
  }
  return rc;
}

SemaTable* ensure_sema_table(std::shared_ptr<void>& slot) noexcept {
  std::lock_guard<std::mutex> lock(g_table_init_mu);
  if (!slot) {
    slot = std::make_shared<SemaTable>();
  }
  return static_cast<SemaTable*>(slot.get());
}

FiberTable* ensure_fiber_table(std::shared_ptr<void>& slot) noexcept {
  std::lock_guard<std::mutex> lock(g_table_init_mu);
  if (!slot) {
    slot = std::make_shared<FiberTable>();
  }
  return static_cast<FiberTable*>(slot.get());
}

bool read_guest_u64(bool host_pointers_valid,
                    GuestReadU64Hook read_hook,
                    void* mem_ctx,
                    std::uint64_t addr,
                    std::uint64_t& out) noexcept {
  if (addr == 0ULL) {
    return false;
  }
  if (read_hook != nullptr) {
    return read_hook(mem_ctx, addr, out);
  }
  if (host_pointers_valid) {
    std::memcpy(&out, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(addr)), sizeof(out));
    return true;
  }
  return false;
}

bool write_guest_u64(bool host_pointers_valid,
                     GuestWriteU64Hook write_hook,
                     void* mem_ctx,
                     std::uint64_t addr,
                     std::uint64_t value) noexcept {
  if (addr == 0ULL) {
    return false;
  }
  if (write_hook != nullptr) {
    return write_hook(mem_ctx, addr, value);
  }
  if (host_pointers_valid) {
    std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(addr)), &value, sizeof(value));
    return true;
  }
  return false;
}

std::shared_ptr<HostMutexRecord> resolve_or_create_mutex(SyncTable* sync,
                                                         std::uint64_t mutex_ptr,
                                                         int default_ptype,
                                                         bool host_pointers_valid,
                                                         GuestReadU64Hook read_hook,
                                                         GuestWriteU64Hook write_hook,
                                                         void* mem_ctx,
                                                         bool create_if_missing) noexcept {
  std::uint64_t handle = 0ULL;
  if (!read_guest_u64(host_pointers_valid, read_hook, mem_ctx, mutex_ptr, handle)) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(sync->mu);
  if (handle != 0ULL) {
    if (const auto it = sync->mutex_by_handle.find(handle); it != sync->mutex_by_handle.end()) {
      return it->second;
    }
  }
  if (const auto git = sync->mutex_by_guest_addr.find(mutex_ptr);
      git != sync->mutex_by_guest_addr.end()) {
    return git->second;
  }
  if (!create_if_missing) {
    return nullptr;
  }
  auto rec = sync->mutex_slab.make_shared(default_ptype);
  if (!rec->ok) {
    return nullptr;
  }
  const std::uint64_t new_handle = reinterpret_cast<std::uintptr_t>(rec.get());
  sync->mutex_by_handle.emplace(new_handle, rec);
  sync->mutex_by_guest_addr.emplace(mutex_ptr, rec);
  (void)write_guest_u64(host_pointers_valid, write_hook, mem_ctx, mutex_ptr, new_handle);
  return rec;
}

std::shared_ptr<HostCondRecord> resolve_or_create_cond(SyncTable* sync,
                                                       std::uint64_t cond_ptr,
                                                       bool host_pointers_valid,
                                                       GuestReadU64Hook read_hook,
                                                       GuestWriteU64Hook write_hook,
                                                       void* mem_ctx,
                                                       bool create_if_missing) noexcept {
  std::uint64_t handle = 0ULL;
  if (!read_guest_u64(host_pointers_valid, read_hook, mem_ctx, cond_ptr, handle)) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(sync->mu);
  if (handle != 0ULL) {
    if (const auto it = sync->cond_by_handle.find(handle); it != sync->cond_by_handle.end()) {
      return it->second;
    }
  }
  if (const auto git = sync->cond_by_guest_addr.find(cond_ptr);
      git != sync->cond_by_guest_addr.end()) {
    return git->second;
  }
  if (!create_if_missing) {
    return nullptr;
  }
  auto rec = sync->cond_slab.make_shared();
  if (!rec->ok) {
    return nullptr;
  }
  const std::uint64_t new_handle = reinterpret_cast<std::uintptr_t>(rec.get());
  sync->cond_by_handle.emplace(new_handle, rec);
  sync->cond_by_guest_addr.emplace(cond_ptr, rec);
  (void)write_guest_u64(host_pointers_valid, write_hook, mem_ctx, cond_ptr, new_handle);
  return rec;
}

std::shared_ptr<HostRwlockRecord> resolve_or_create_rwlock(SyncTable* sync,
                                                           std::uint64_t rwlock_ptr,
                                                           bool host_pointers_valid,
                                                           GuestReadU64Hook read_hook,
                                                           GuestWriteU64Hook write_hook,
                                                           void* mem_ctx,
                                                           bool create_if_missing) noexcept {
  std::uint64_t handle = 0ULL;
  if (!read_guest_u64(host_pointers_valid, read_hook, mem_ctx, rwlock_ptr, handle)) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(sync->mu);
  if (handle != 0ULL) {
    if (const auto it = sync->rwlock_by_handle.find(handle); it != sync->rwlock_by_handle.end()) {
      return it->second;
    }
  }
  if (const auto git = sync->rwlock_by_guest_addr.find(rwlock_ptr);
      git != sync->rwlock_by_guest_addr.end()) {
    return git->second;
  }
  if (!create_if_missing) {
    return nullptr;
  }
  auto rec = sync->rwlock_slab.make_shared();
  if (!rec->ok) {
    return nullptr;
  }
  const std::uint64_t new_handle = reinterpret_cast<std::uintptr_t>(rec.get());
  sync->rwlock_by_handle.emplace(new_handle, rec);
  sync->rwlock_by_guest_addr.emplace(rwlock_ptr, rec);
  (void)write_guest_u64(host_pointers_valid, write_hook, mem_ctx, rwlock_ptr, new_handle);
  return rec;
}

constexpr std::uint32_t kUmtxOpWait = 2U;
constexpr std::uint32_t kUmtxOpWake = 3U;
constexpr std::uint32_t kUmtxOpWaitUint = 11U;
constexpr std::uint32_t kUmtxOpWaitUintPrivate = 15U;
constexpr std::uint32_t kUmtxOpWakePrivate = 16U;
constexpr std::uint32_t kUmtxAbstimeFlag = 0x01U;

struct GuestUmtxTime {
  std::int64_t sec;
  std::int64_t nsec;
  std::uint32_t flags;
  std::uint32_t clockid;
};

struct ThreadFiberState {
  FiberRecord* current = nullptr;
  FiberRecord* pending_suspend = nullptr;
  void* thread_sp = nullptr;
  std::uint64_t transfer = 0ULL;
  HleRuntime* active_runtime = nullptr;
  std::vector<std::uint8_t> thread_bbcpu;
};

thread_local ThreadFiberState g_thread_fiber{};

extern "C" void ps5_fiber_swap_stack(void** save_sp, void* target_sp) noexcept;
extern "C" void ps5_fiber_trampoline_entry() noexcept;

#if defined(__APPLE__) && defined(__x86_64__)
__asm__(
    ".text\n"
    ".globl _ps5_fiber_swap_stack\n"
    "_ps5_fiber_swap_stack:\n"
    "  pushq %rbp\n"
    "  pushq %rbx\n"
    "  pushq %r12\n"
    "  pushq %r13\n"
    "  pushq %r14\n"
    "  pushq %r15\n"
    "  movq %rsp, (%rdi)\n"
    "  movq %rsi, %rsp\n"
    "  popq %r15\n"
    "  popq %r14\n"
    "  popq %r13\n"
    "  popq %r12\n"
    "  popq %rbx\n"
    "  popq %rbp\n"
    "  retq\n");
#elif defined(__APPLE__) && defined(__aarch64__)
__asm__(
    ".text\n"
    ".globl _ps5_fiber_swap_stack\n"
    ".p2align 2\n"
    "_ps5_fiber_swap_stack:\n"
    "  sub sp, sp, #160\n"
    "  stp x19, x20, [sp, #0]\n"
    "  stp x21, x22, [sp, #16]\n"
    "  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n"
    "  stp x27, x28, [sp, #64]\n"
    "  stp x29, x30, [sp, #80]\n"
    "  stp d8,  d9,  [sp, #96]\n"
    "  stp d10, d11, [sp, #112]\n"
    "  stp d12, d13, [sp, #128]\n"
    "  stp d14, d15, [sp, #144]\n"
    "  mov x2, sp\n"
    "  str x2, [x0]\n"
    "  mov sp, x1\n"
    "  ldp x19, x20, [sp, #0]\n"
    "  ldp x21, x22, [sp, #16]\n"
    "  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n"
    "  ldp x27, x28, [sp, #64]\n"
    "  ldp x29, x30, [sp, #80]\n"
    "  ldp d8,  d9,  [sp, #96]\n"
    "  ldp d10, d11, [sp, #112]\n"
    "  ldp d12, d13, [sp, #128]\n"
    "  ldp d14, d15, [sp, #144]\n"
    "  add sp, sp, #160\n"
    "  ret\n");
#endif

void complete_pending_fiber_suspend() noexcept {
  if (g_thread_fiber.pending_suspend != nullptr) {
    g_thread_fiber.pending_suspend->state = GuestFiberState::Suspended;
    g_thread_fiber.pending_suspend = nullptr;
  }
}

void prepare_fiber_initial_stack(FiberRecord* fiber) noexcept {
  const auto end = reinterpret_cast<std::uintptr_t>(fiber->host_stack) + fiber->host_stack_size;
  const std::uintptr_t top = end & ~std::uintptr_t{15};
#if defined(__x86_64__)
  auto* frame = reinterpret_cast<std::uint64_t*>(top - 64U);
  std::memset(frame, 0, 64U);
  frame[6] = reinterpret_cast<std::uintptr_t>(&ps5_fiber_trampoline_entry);
  fiber->saved_sp = frame;
#elif defined(__aarch64__)
  auto* frame = reinterpret_cast<std::uint64_t*>(top - 160U);
  std::memset(frame, 0, 160U);
  frame[11] = reinterpret_cast<std::uintptr_t>(&ps5_fiber_trampoline_entry);
  fiber->saved_sp = frame;
#endif
  fiber->started = false;
}

extern "C" void ps5_fiber_trampoline_entry() noexcept {
  complete_pending_fiber_suspend();
  FiberRecord* self = g_thread_fiber.current;
  HleRuntime* rt = g_thread_fiber.active_runtime;
  if (self != nullptr && rt != nullptr && self->entry != 0ULL) {
    self->started = true;
    const std::uint64_t arg_on_run = g_thread_fiber.transfer;
    if (rt->guest_fiber_call_hook != nullptr) {
      rt->guest_fiber_call_hook(rt->guest_fiber_user_data, self->entry, self->arg_on_init,
                                arg_on_run, self->guest_context, self->guest_context_size);
    } else if (rt->host_pointers_valid) {
      using FiberEntryFn = void (*)(std::uint64_t, std::uint64_t);
      reinterpret_cast<FiberEntryFn>(static_cast<std::uintptr_t>(self->entry))(self->arg_on_init,
                                                                                arg_on_run);
    }
  }
  if (self != nullptr) {
    self->state = GuestFiberState::Idle;
    self->started = false;
  }
  g_thread_fiber.current = nullptr;
  g_thread_fiber.pending_suspend = nullptr;
  g_thread_fiber.transfer = 0ULL;
  if (rt != nullptr && rt->guest_fiber_cpu_swap_hook != nullptr && self != nullptr) {
    rt->guest_fiber_cpu_swap_hook(rt->guest_fiber_user_data, self->bbcpu_state,
                                  &g_thread_fiber.thread_bbcpu, false);
  }
  ps5_fiber_swap_stack(&self->saved_sp, g_thread_fiber.thread_sp);
}

constexpr std::uint64_t kMaxDirectMemoryBytes = 16ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr std::array<std::uint8_t, 16> kSceNidHashKey = {
    0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1,
    0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30,
};

std::uint32_t rotl32(std::uint32_t v, unsigned bits) noexcept {
  return (v << bits) | (v >> (32U - bits));
}

bool is_power_of_two(std::uint64_t v) noexcept {
  return v != 0 && (v & (v - 1U)) == 0;
}

}  // namespace

std::uint64_t compute_ps5_nid(std::string_view symbol_name) noexcept {
  std::vector<std::uint8_t> msg;
  msg.reserve(symbol_name.size() + kSceNidHashKey.size() + 72U);
  for (char ch : symbol_name) {
    msg.push_back(static_cast<std::uint8_t>(ch));
  }
  msg.insert(msg.end(), kSceNidHashKey.begin(), kSceNidHashKey.end());

  const std::uint64_t bit_len = static_cast<std::uint64_t>(msg.size()) * 8ULL;
  msg.push_back(0x80U);
  while ((msg.size() % 64U) != 56U) {
    msg.push_back(0x00U);
  }
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFU));
  }

  std::uint32_t h0 = 0x67452301U;
  std::uint32_t h1 = 0xEFCDAB89U;
  std::uint32_t h2 = 0x98BADCFEU;
  std::uint32_t h3 = 0x10325476U;
  std::uint32_t h4 = 0xC3D2E1F0U;

  for (std::size_t off = 0; off < msg.size(); off += 64U) {
    std::uint32_t w[80]{};
    for (std::size_t t = 0; t < 16U; ++t) {
      const std::size_t b = off + t * 4U;
      w[t] = (static_cast<std::uint32_t>(msg[b + 0]) << 24U) |
             (static_cast<std::uint32_t>(msg[b + 1]) << 16U) |
             (static_cast<std::uint32_t>(msg[b + 2]) << 8U) |
             static_cast<std::uint32_t>(msg[b + 3]);
    }
    for (std::size_t t = 16U; t < 80U; ++t) {
      w[t] = rotl32(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1U);
    }

    std::uint32_t a = h0;
    std::uint32_t b = h1;
    std::uint32_t c = h2;
    std::uint32_t d = h3;
    std::uint32_t e = h4;
    for (std::size_t t = 0; t < 80U; ++t) {
      std::uint32_t f = 0;
      std::uint32_t k = 0;
      if (t < 20U) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999U;
      } else if (t < 40U) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1U;
      } else if (t < 60U) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCU;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6U;
      }
      const std::uint32_t temp = rotl32(a, 5U) + f + e + k + w[t];
      e = d;
      d = c;
      c = rotl32(b, 30U);
      b = a;
      a = temp;
    }
    h0 += a;
    h1 += b;
    h2 += c;
    h3 += d;
    h4 += e;
  }

  const std::uint64_t raw_be = (static_cast<std::uint64_t>(h0) << 32U) | static_cast<std::uint64_t>(h1);
  // Sony NID integers pack the first 8 SHA-1 digest bytes in little-endian order
  // relative to the 11-character base64 string representation decoded MSB-first.
  std::uint64_t swapped = 0;
  for (unsigned b = 0; b < 8U; ++b) {
    swapped = (swapped << 8U) | ((raw_be >> (b * 8U)) & 0xFFULL);
  }
  return swapped;
}

OrbisResult LibKernelStub::get_sdk_version(std::uint32_t& out_version) const noexcept {
  out_version = 0x05000000U;
  return kOrbisOk;
}

OrbisResult LibKernelStub::usleep(std::uint32_t /*microseconds*/) const noexcept {
  return kOrbisOk;
}

std::expected<DirectMemoryRegion, HleError>
LibKernelStub::allocate_direct_memory(std::uint64_t size, std::uint64_t alignment,
                                      std::uint64_t search_begin, std::uint64_t search_end) noexcept {
  if (size == 0 || search_begin >= search_end ||
      (alignment != 0 && !is_power_of_two(alignment))) {
    return std::unexpected(HleError::InvalidArgument);
  }
  if (size > kMaxDirectMemoryBytes - total_allocated_bytes_) {
    return std::unexpected(HleError::OutOfMemory);
  }

  const std::uint64_t eff_align = (alignment == 0) ? 0x4000ULL : alignment;
  const std::uint64_t begin = next_phys_addr_ > search_begin ? next_phys_addr_ : search_begin;
  if (begin > UINT64_MAX - (eff_align - 1U)) {
    return std::unexpected(HleError::OutOfMemory);
  }
  const std::uint64_t aligned = (begin + eff_align - 1U) & ~(eff_align - 1U);
  if (aligned >= search_end || size > search_end - aligned) {
    return std::unexpected(HleError::OutOfMemory);
  }
  next_phys_addr_ = aligned + size;
  total_allocated_bytes_ += size;
  allocations_.push_back({.phys_addr = aligned, .size = size});
  return allocations_.back();
}

void LibKernelStub::release_direct_memory(std::uint64_t phys_addr) noexcept {
  for (auto it = allocations_.begin(); it != allocations_.end(); ++it) {
    if (it->phys_addr == phys_addr) {
      total_allocated_bytes_ -= std::min(total_allocated_bytes_, it->size);
      allocations_.erase(it);
      return;
    }
  }
}

const DirectMemoryRegion* LibKernelStub::allocation_at(std::uint64_t offset) const noexcept {
  for (const auto& region : allocations_) {
    if (offset >= region.phys_addr && offset - region.phys_addr < region.size) return &region;
  }
  return nullptr;
}

std::uint64_t LibKernelStub::get_process_time_us() const noexcept {
#if defined(__APPLE__)
  struct ClockScale {
    std::uint32_t numerator;
    std::uint64_t denominator;
    std::uint64_t ticks_per_us;
  };
  static const ClockScale scale = [] {
    mach_timebase_info_data_t timebase{};
    mach_timebase_info(&timebase);
    const std::uint64_t denominator = 1000ULL * timebase.denom;
    const auto ticks_per_us = denominator % timebase.numer == 0 ? denominator / timebase.numer : 0;
    return ClockScale{timebase.numer, denominator, ticks_per_us};
  }();
  const std::uint64_t ticks = mach_absolute_time();
  // Apple Silicon's 125/3 ns timebase is exactly 24 ticks per microsecond.
  if (scale.ticks_per_us) return ticks / scale.ticks_per_us;
  return static_cast<std::uint64_t>(
      (static_cast<unsigned __int128>(ticks) * scale.numerator) / scale.denominator);
#else
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(now).count());
#endif
}

std::expected<std::int32_t, HleError> VideoOutStub::open() noexcept {
  opened_ = true;
  return 1;
}

OrbisResult VideoOutStub::register_buffers(std::int32_t handle,
                                           std::uint32_t buffer_count,
                                           std::uint32_t width,
                                           std::uint32_t height) noexcept {
  if (!opened_ || handle != 1) {
    return kOrbisErrNotInitialized;
  }
  if (buffer_count == 0 || width == 0 || height == 0) {
    return kOrbisErrInvalidArg;
  }
  buffer_count_ = buffer_count;
  width_ = width;
  height_ = height;
  return kOrbisOk;
}

OrbisResult VideoOutStub::register_buffers2(std::int32_t handle, std::uint32_t set,
                                            std::uint32_t first, std::uint32_t count,
                                            std::uint32_t width, std::uint32_t height) noexcept {
  if (!valid_handle(handle)) return -2144796661;
  if (set >= buffer_sets_.size() || first >= 16 || count == 0 || count > 16 - first)
    return -2144796662;
  if (width == 0 || height == 0) return -2144796671;
  const auto mask = ((1U << count) - 1U) << first;
  for (auto slots : buffer_sets_) {
    if ((mask & slots) != 0) return -2144796656;
  }
  if (buffer_sets_[set]) return -2144796656;
  buffer_sets_[set] = mask;
  width_ = width;
  height_ = height;
  return kOrbisOk;
}

OrbisResult VideoOutStub::submit_flip(std::int32_t handle, std::uint32_t buffer_index) noexcept {
  if (!opened_ || handle != 1) {
    return kOrbisErrNotInitialized;
  }
  const auto slots = buffer_sets_[0] | buffer_sets_[1] | buffer_sets_[2] | buffer_sets_[3];
  if (slots ? (buffer_index >= 16 || !(slots & (1U << buffer_index))) : buffer_index >= buffer_count_) {
    return kOrbisErrInvalidArg;
  }
  active_buffer_index_ = buffer_index;
  ++flip_count_;
  return kOrbisOk;
}

OrbisResult PadStub::init() noexcept {
  initialized_ = true;
  return kOrbisOk;
}

std::expected<std::int32_t, HleError> PadStub::open(std::int32_t user_id) noexcept {
  if (user_id < 0) {
    return std::unexpected(HleError::InvalidArgument);
  }
  initialized_ = true;
  opened_ = true;
  return 1;
}

void PadStub::set_synthetic_buttons(std::uint32_t buttons) noexcept {
  current_state_.buttons = buttons;
}

std::expected<PadState, HleError> PadStub::read_state(std::int32_t handle) const noexcept {
  if (!initialized_ || !opened_ || handle != 1) {
    return std::unexpected(HleError::NotInitialized);
  }
  return current_state_;
}

OrbisResult AudioOutStub::init() noexcept {
  initialized_ = true;
  return kOrbisOk;
}

std::expected<std::int32_t, HleError> AudioOutStub::open() noexcept {
  initialized_ = true;
  opened_ = true;
  return 1;
}

OrbisResult AudioOutStub::output(std::int32_t handle, std::uint32_t sample_count) noexcept {
  if (!initialized_ || !opened_ || handle != 1) {
    return kOrbisErrNotInitialized;
  }
  total_samples_ += sample_count;
  return kOrbisOk;
}

OrbisResult SysmoduleStub::load_module(std::uint16_t module_id) noexcept {
  if (!is_loaded(module_id)) {
    loaded_modules_.push_back(module_id);
  }
  return kOrbisOk;
}

bool SysmoduleStub::is_loaded(std::uint16_t module_id) const noexcept {
  for (std::uint16_t id : loaded_modules_) {
    if (id == module_id) {
      return true;
    }
  }
  return false;
}

OrbisResult AgcStub::initialize() noexcept {
  initialized_ = true;
  return kOrbisOk;
}

OrbisResult AgcStub::submit_dcb(std::uint64_t /*dcb_addr*/, std::uint32_t size_bytes) noexcept {
  if (!initialized_ || size_bytes == 0) {
    return kOrbisErrNotInitialized;
  }
  ++dcb_submissions_;
  return kOrbisOk;
}

void HleRuntime::register_module_exports(std::string guest_path, ModuleExports exports) noexcept {
  auto* sync = ensure_sync_table(sync_table);
  std::lock_guard lock(sync->modules_mu);
  guest_path = std::filesystem::path(guest_path).lexically_normal().native();
  if (guest_path == "/app0/eboot.bin") {
    sync->modules[0] = {std::move(guest_path), std::move(exports)};
    return;
  }
  for (auto& module : sync->modules) {
    if (module.path == guest_path) {
      module.exports = std::move(exports);
      return;
    }
  }
  sync->modules.push_back({std::move(guest_path), std::move(exports)});
}

OrbisResult HleRuntime::initialize() noexcept {
  if (!audio_out2) audio_out2 = std::make_shared<AudioOut2Hle>();
  (void)ensure_sync_table(sync_table);
  if (!video_out.open().has_value()) {
    return kOrbisErrNotInitialized;
  }
  if (pad.init() != kOrbisOk || !pad.open(0).has_value()) {
    return kOrbisErrNotInitialized;
  }
  if (audio_out.init() != kOrbisOk || !audio_out.open().has_value()) {
    return kOrbisErrNotInitialized;
  }
  if (agc.initialize() != kOrbisOk) {
    return kOrbisErrNotInitialized;
  }
  return kOrbisOk;
}

namespace {
std::atomic<int> g_savedata_pending_type5{0};
std::atomic<std::int32_t> g_savedata_event_user{0};
}  // namespace

bool HleRuntime::is_library_supported(std::string_view library_name) noexcept {
  return library_name == "libkernel" ||
         library_name == "libScePosix" ||
         library_name == "libSceVideoOut" ||
         library_name == "libSceVideoOutVrrStatus" ||
         library_name == "libScePad" ||
         library_name == "libSceAudioOut" ||
         library_name == "libSceAudioOut2" ||
         library_name == "libSceAgc" ||
         library_name == "libSceAgcDriver" ||
         library_name == "libSceUserService" ||
         library_name == "libSceSaveData" ||
         library_name == "libSceSaveData_native" ||
         library_name == "libSceSystemService" ||
         library_name == "libSceSysmodule" ||
         library_name == "libScePlayGo" ||
         library_name == "libSceRtc" ||
         library_name == "libSceNpManager" ||
         library_name == "libSceNpEntitlementAccess";
}

const std::vector<NidBinding>& HleRuntime::builtin_nids() noexcept {
  static const std::vector<NidBinding> kBindings = []() {
    std::vector<NidBinding> list = {
        {0x0F4B5A1200000001ULL, "libkernel", "sceKernelGetSdkVersion", HleStubId::KernelGetSdkVersion},
        {0x0F4B5A1200000002ULL, "libkernel", "sceKernelUsleep", HleStubId::KernelUsleep},
        {0x2A103C4400000001ULL, "libSceVideoOut", "sceVideoOutOpen", HleStubId::VideoOutOpen},
        {0x2A103C4400000002ULL, "libSceVideoOut", "sceVideoOutSubmitFlip", HleStubId::VideoOutSubmitFlip},
        {0x7C88192000000001ULL, "libScePad", "scePadOpen", HleStubId::PadOpen},
        {0x7C88192000000002ULL, "libScePad", "scePadReadState", HleStubId::PadReadState},
        {0x9B31441000000001ULL, "libSceAudioOut", "sceAudioOutOpen", HleStubId::AudioOutOpen},
        {0x9B31441000000002ULL, "libSceAudioOut", "sceAudioOutOutput", HleStubId::AudioOutOutput},
        {0x44C8210000000001ULL, "libSceGnmDriver", "sceGnmSubmitCommandBuffers", HleStubId::GnmSubmitCommandBuffers},
        {0x55A0120000000001ULL, "libSceSysmodule", "sceSysmoduleLoadModule", HleStubId::SysmoduleLoadModule},
        {0x66B1300000000001ULL, "libSceAgcDriver", "sceAgcDriverSubmit", HleStubId::AgcSubmitDcb},
    };
    auto add_sha1 = [&](std::string_view lib, std::string_view sym, HleStubId id) {
      list.push_back(NidBinding{compute_ps5_nid(sym), lib, sym, id});
    };
    auto add_posix_and_kernel = [&](std::string_view sym, HleStubId id) {
      add_sha1("libkernel", sym, id);
      add_sha1("libScePosix", sym, id);
    };
    add_sha1("libkernel", "sceKernelGetSdkVersion", HleStubId::KernelGetSdkVersion);
    add_sha1("libkernel", "sceKernelGetCompiledSdkVersion", HleStubId::KernelGetSdkVersion);
    add_sha1("libkernel", "sceKernelUsleep", HleStubId::KernelUsleep);
    add_posix_and_kernel("usleep", HleStubId::KernelUsleep);
    add_sha1("libkernel", "sceKernelGetProcessTime", HleStubId::KernelGetProcessTime);
    add_sha1("libkernel", "sceKernelGetProcessTimeCounter", HleStubId::KernelGetProcessTimeCounter);
    add_sha1("libkernel", "sceKernelGetProcessTimeCounterFrequency", HleStubId::KernelGetProcessTimeCounterFrequency);
    add_sha1("libkernel", "sceKernelReadTsc", HleStubId::KernelReadTsc);
    add_sha1("libkernel", "sceKernelGetTscFrequency", HleStubId::KernelGetTscFrequency);
    add_sha1("libkernel", "sceKernelGetPageSize", HleStubId::KernelGetPageSize);
    add_sha1("libkernel", "sceKernelAllocateDirectMemory", HleStubId::KernelAllocateDirectMemory);
    add_sha1("libkernel", "sceKernelMapDirectMemory", HleStubId::KernelMapDirectMemory);
    add_sha1("libkernel", "sceKernelMapNamedDirectMemory", HleStubId::KernelMapDirectMemory);
    add_sha1("libkernel", "sceKernelReleaseDirectMemory", HleStubId::KernelReturnOk);
    add_sha1("libkernel", "sceKernelMprotect", HleStubId::KernelReturnOk);
    add_sha1("libkernel", "sceKernelGetProcParam", HleStubId::KernelGetProcParam);
    add_posix_and_kernel("scePthreadSelf", HleStubId::KernelPthreadSelf);
    add_posix_and_kernel("pthread_self", HleStubId::KernelPthreadSelf);
    add_posix_and_kernel("scePthreadCreate", HleStubId::KernelPthreadCreate);
    add_posix_and_kernel("pthread_create", HleStubId::KernelPthreadCreate);
    add_posix_and_kernel("scePthreadExit", HleStubId::KernelPthreadExit);
    add_posix_and_kernel("pthread_exit", HleStubId::KernelPthreadExit);
    add_posix_and_kernel("__error", HleStubId::KernelErrnoPtr);
    add_sha1("libkernel", "sceKernelDebugRaiseException", HleStubId::KernelDebugRaiseException);
    add_sha1("libkernel", "sceKernelDebugRaiseExceptionOnReleaseMode", HleStubId::KernelDebugRaiseException);
    add_posix_and_kernel("scePthreadAttrGetaffinity", HleStubId::KernelPthreadAttrGetaffinity);
    add_posix_and_kernel("scePthreadAttrGet", HleStubId::KernelReturnOk);
    add_posix_and_kernel("scePthreadSetaffinity", HleStubId::KernelReturnOk);
    add_posix_and_kernel("scePthreadGetaffinity", HleStubId::KernelPthreadAttrGetaffinity);
    add_posix_and_kernel("scePthreadSetName", HleStubId::KernelPthreadSetName);
    add_posix_and_kernel("scePthreadRename", HleStubId::KernelPthreadSetName);
    add_sha1("libkernel", "sceKernelSetVirtualRangeName", HleStubId::KernelReturnOk);
    add_sha1("libkernel", "sceKernelConfiguredFlexibleMemorySize",
             HleStubId::KernelAvailableFlexibleMemorySize);
    add_sha1("libkernel", "sceKernelAvailableFlexibleMemorySize",
             HleStubId::KernelAvailableFlexibleMemorySize);
    add_sha1("libkernel", "sceKernelAvailableDirectMemorySize",
             HleStubId::KernelAvailableDirectMemorySize);
    add_sha1("libkernel", "sceKernelOpen", HleStubId::KernelOpen);
    add_sha1("libkernel", "sceKernelRead", HleStubId::KernelRead);
    add_sha1("libkernel", "sceKernelPread", HleStubId::KernelPread);
    add_sha1("libkernel", "sceKernelLseek", HleStubId::KernelLseek);
    add_sha1("libkernel", "sceKernelClose", HleStubId::KernelClose);
    add_sha1("libkernel", "sceKernelFsync", HleStubId::KernelFsync);
    add_sha1("libkernel", "sceKernelWrite", HleStubId::KernelWrite);
    add_posix_and_kernel("lseek", HleStubId::PosixLseek);
    add_posix_and_kernel("close", HleStubId::PosixClose);
    add_posix_and_kernel("fsync", HleStubId::PosixFsync);
    add_sha1("libkernel", "sceKernelLoadStartModule", HleStubId::KernelLoadStartModule);
    add_sha1("libkernel", "sceKernelDlsym", HleStubId::KernelDlsym);
    add_sha1("libkernel", "sceKernelGetModuleInfo", HleStubId::KernelGetModuleInfo);
    add_sha1("libkernel", "_sceKernelRtldSetApplicationHeapAPI", HleStubId::KernelReturnOk);
    add_sha1("libkernel", "sceKernelGetSanitizerMallocReplaceExternal", HleStubId::KernelReturnOk);
    add_sha1("libkernel", "sceKernelGetDirectMemorySize", HleStubId::KernelGetDirectMemorySize);
    add_sha1("libkernel", "sceKernelMapFlexibleMemory", HleStubId::KernelMapFlexibleMemory);
    add_sha1("libkernel", "sceKernelMapNamedFlexibleMemory", HleStubId::KernelMapFlexibleMemory);
    add_sha1("libkernel", "sceKernelReserveVirtualRange", HleStubId::KernelReserveVirtualRange);
    add_sha1("libkernel", "sceKernelBatchMap", HleStubId::KernelBatchMap);
    add_sha1("libkernel", "sceKernelBatchMap2", HleStubId::KernelBatchMap);
    add_sha1("libkernel", "sceKernelMunmap", HleStubId::KernelReturnOk);
    add_sha1("libkernel", "sceKernelQueryMemoryProtection", HleStubId::KernelQueryMemoryProtection);
    add_sha1("libkernel", "sceKernelVirtualQuery", HleStubId::KernelVirtualQuery);
    add_sha1("libSceLibcInternalExt", "sceLibcHeapGetTraceInfo", HleStubId::LibcHeapGetTraceInfo);
    add_sha1("libSceSystemService", "sceSystemServiceParamGetInt", HleStubId::KernelSystemParamGetInt);
    add_sha1("libSceSystemService", "sceSystemServiceGetDisplaySafeAreaInfo",
             HleStubId::SystemServiceGetDisplaySafeAreaInfo);
    add_sha1("libSceSystemService", "sceSystemServiceGetHdrToneMapLuminance",
             HleStubId::SystemServiceGetHdrToneMapLuminance);
    add_sha1("libSceSystemService", "sceSystemServiceGetStatus",
             HleStubId::SystemServiceGetStatus);
    add_sha1("libSceSystemService", "sceSystemServiceGetNoticeScreenSkipFlag",
             HleStubId::SystemServiceGetNoticeScreenSkipFlag);
    add_sha1("libSceSystemService", "sceSystemServiceHideSplashScreen",
             HleStubId::KernelReturnOk);
    add_sha1("libkernel", "sceKernelGettimeofday", HleStubId::KernelGettimeofday);
    add_posix_and_kernel("gettimeofday", HleStubId::KernelGettimeofday);
    add_sha1("libkernel", "sceKernelGetOperationMode", HleStubId::KernelReturnOk);
    add_sha1("libkernel", "sceKernelUuidCreate", HleStubId::KernelUuidCreate);
    add_sha1("libScePlayGo", "scePlayGoInitialize", HleStubId::KernelReturnOk);
    add_sha1("libScePlayGo", "scePlayGoTerminate", HleStubId::KernelReturnOk);
    add_sha1("libScePlayGo", "scePlayGoOpen", HleStubId::PlayGoOpen);
    add_sha1("libScePlayGo", "scePlayGoClose", HleStubId::KernelReturnOk);
    add_sha1("libScePlayGo", "scePlayGoGetLocus", HleStubId::PlayGoGetLocus);
    add_sha1("libScePlayGo", "scePlayGoGetToDoList", HleStubId::PlayGoGetToDoList);
    add_sha1("libScePlayGo", "scePlayGoGetProgress", HleStubId::PlayGoGetProgress);
    add_sha1("libScePlayGo", "scePlayGoGetEta", HleStubId::PlayGoGetEta);
    add_sha1("libScePlayGo", "scePlayGoGetInstallChunkId", HleStubId::PlayGoGetChunkId);
    add_sha1("libScePlayGo", "scePlayGoGetChunkId", HleStubId::PlayGoGetChunkId);
    add_sha1("libScePlayGo", "scePlayGoGetLanguageMask", HleStubId::PlayGoGetLanguageMask);
    add_sha1("libScePlayGo", "scePlayGoGetInstallSpeed", HleStubId::PlayGoGetInstallSpeed);
    add_sha1("libScePlayGo", "scePlayGoPrefetch", HleStubId::KernelReturnOk);
    add_sha1("libScePlayGo", "scePlayGoSetInstallSpeed", HleStubId::KernelReturnOk);
    add_sha1("libScePlayGo", "scePlayGoSetLanguageMask", HleStubId::KernelReturnOk);
    add_sha1("libScePlayGo", "scePlayGoSetToDoList", HleStubId::KernelReturnOk);
    add_sha1("libSceRtc", "sceRtcGetCurrentClockLocalTime", HleStubId::RtcGetCurrentClockLocalTime);
    add_sha1("libSceRtc", "sceRtcGetCurrentClockUtc", HleStubId::RtcGetCurrentClockUtc);
    add_sha1("libSceRtc", "sceRtcGetCurrentClock", HleStubId::RtcGetCurrentClockUtc);
    add_sha1("libSceRtc", "sceRtcGetCurrentTick", HleStubId::RtcGetCurrentTick);
    add_sha1("libSceRtc", "sceRtcGetCurrentNetworkTick", HleStubId::RtcGetCurrentTick);
    add_sha1("libSceRtc", "sceRtcGetDayOfWeek", HleStubId::RtcGetDayOfWeek);
    add_sha1("libSceRtc", "sceRtcGetTickResolution", HleStubId::RtcGetTickResolution);
    add_sha1("libSceUserService", "sceUserServiceGetUserName", HleStubId::UserServiceGetUserName);
    add_sha1("libSceUserService", "sceUserServiceGetGamePresets", HleStubId::UserServiceGetGamePresets);
    add_sha1("libSceUserService", "sceUserServiceGetAccessibilityVibration",
             HleStubId::UserServiceGetAccessibilitySetting);
    add_sha1("libSceUserService", "sceUserServiceGetAccessibilityTriggerEffect",
             HleStubId::UserServiceGetAccessibilitySetting);
    add_sha1("libSceNpManager", "sceNpCheckCallback", HleStubId::KernelReturnOk);
    add_sha1("libSceNpManager", "sceNpHasSignedUp", HleStubId::NpHasSignedUp);
    add_sha1("libSceNpManager", "sceNpGetAccountCountryA", HleStubId::NpGetAccountCountryA);
    add_sha1("libSceNpEntitlementAccess", "sceNpEntitlementAccessInitialize", HleStubId::KernelReturnOk);
    add_sha1("libSceNpEntitlementAccess", "sceNpEntitlementAccessDeleteRequest", HleStubId::KernelReturnOk);
    add_sha1("libSceNpEntitlementAccess", "sceNpEntitlementAccessGetSkuFlag",
             HleStubId::NpEntitlementAccessGetSkuFlag);
    add_sha1("libSceNpEntitlementAccess", "sceNpEntitlementAccessGetAddcontEntitlementInfoList",
             HleStubId::NpEntitlementAccessGetAddcontList);
    add_sha1("libSceNpEntitlementAccess", "sceNpEntitlementAccessRequestUnifiedEntitlementInfoList",
             HleStubId::NpReturnSignedOut);
    add_sha1("libSceNpEntitlementAccess", "sceNpEntitlementAccessPollUnifiedEntitlementInfoList",
             HleStubId::NpReturnSignedOut);
    add_sha1("libSceAppContent", "sceAppContentAppParamGetInt", HleStubId::KernelSystemParamGetInt);
    add_posix_and_kernel("scePthreadMutexInit", HleStubId::KernelPthreadMutexInit);
    add_posix_and_kernel("pthread_mutex_init", HleStubId::KernelPthreadMutexInit);
    add_posix_and_kernel("scePthreadMutexattrInit", HleStubId::KernelPthreadMutexattrInit);
    add_posix_and_kernel("pthread_mutexattr_init", HleStubId::KernelPthreadMutexattrInit);
    add_posix_and_kernel("scePthreadMutexattrSetprotocol", HleStubId::KernelPthreadMutexattrSetprotocol);
    add_posix_and_kernel("pthread_mutexattr_setprotocol", HleStubId::KernelPthreadMutexattrSetprotocol);
    add_posix_and_kernel("scePthreadMutexattrSettype", HleStubId::KernelPthreadMutexattrSettype);
    add_posix_and_kernel("pthread_mutexattr_settype", HleStubId::KernelPthreadMutexattrSettype);
    add_posix_and_kernel("scePthreadMutexattrDestroy", HleStubId::KernelPthreadMutexattrDestroy);
    add_posix_and_kernel("pthread_mutexattr_destroy", HleStubId::KernelPthreadMutexattrDestroy);
    add_posix_and_kernel("scePthreadMutexDestroy", HleStubId::KernelPthreadMutexDestroy);
    add_posix_and_kernel("pthread_mutex_destroy", HleStubId::KernelPthreadMutexDestroy);
    add_posix_and_kernel("scePthreadMutexLock", HleStubId::KernelPthreadMutexLock);
    add_posix_and_kernel("pthread_mutex_lock", HleStubId::KernelPthreadMutexLock);
    add_posix_and_kernel("scePthreadMutexTrylock", HleStubId::KernelPthreadMutexTrylock);
    add_posix_and_kernel("pthread_mutex_trylock", HleStubId::KernelPthreadMutexTrylock);
    add_posix_and_kernel("scePthreadMutexUnlock", HleStubId::KernelPthreadMutexUnlock);
    add_posix_and_kernel("pthread_mutex_unlock", HleStubId::KernelPthreadMutexUnlock);
    add_posix_and_kernel("scePthreadCondInit", HleStubId::KernelPthreadCondInit);
    add_posix_and_kernel("pthread_cond_init", HleStubId::KernelPthreadCondInit);
    add_posix_and_kernel("scePthreadCondWait", HleStubId::KernelPthreadCondWait);
    add_posix_and_kernel("pthread_cond_wait", HleStubId::KernelPthreadCondWait);
    add_posix_and_kernel("scePthreadCondTimedwait", HleStubId::KernelPthreadCondTimedwait);
    add_posix_and_kernel("pthread_cond_timedwait", HleStubId::PosixCondTimedwait);
    add_posix_and_kernel("scePthreadCondSignal", HleStubId::KernelPthreadCondSignal);
    add_posix_and_kernel("pthread_cond_signal", HleStubId::KernelPthreadCondSignal);
    add_posix_and_kernel("scePthreadCondBroadcast", HleStubId::KernelPthreadCondBroadcast);
    add_posix_and_kernel("pthread_cond_broadcast", HleStubId::KernelPthreadCondBroadcast);
    add_posix_and_kernel("scePthreadCondDestroy", HleStubId::KernelPthreadCondDestroy);
    add_posix_and_kernel("pthread_cond_destroy", HleStubId::KernelPthreadCondDestroy);
    add_posix_and_kernel("scePthreadRwlockInit", HleStubId::KernelPthreadRwlockInit);
    add_posix_and_kernel("pthread_rwlock_init", HleStubId::KernelPthreadRwlockInit);
    add_posix_and_kernel("scePthreadRwlockRdlock", HleStubId::KernelPthreadRwlockRdlock);
    add_posix_and_kernel("pthread_rwlock_rdlock", HleStubId::KernelPthreadRwlockRdlock);
    add_posix_and_kernel("scePthreadRwlockWrlock", HleStubId::KernelPthreadRwlockWrlock);
    add_posix_and_kernel("pthread_rwlock_wrlock", HleStubId::KernelPthreadRwlockWrlock);
    add_posix_and_kernel("scePthreadRwlockUnlock", HleStubId::KernelPthreadRwlockUnlock);
    add_posix_and_kernel("pthread_rwlock_unlock", HleStubId::KernelPthreadRwlockUnlock);
    add_posix_and_kernel("scePthreadRwlockDestroy", HleStubId::KernelPthreadRwlockDestroy);
    add_posix_and_kernel("pthread_rwlock_destroy", HleStubId::KernelPthreadRwlockDestroy);
    add_posix_and_kernel("scePthreadKeyCreate", HleStubId::KernelPthreadKeyCreate);
    add_posix_and_kernel("pthread_key_create", HleStubId::KernelPthreadKeyCreate);
    add_posix_and_kernel("scePthreadSetspecific", HleStubId::KernelPthreadSetspecific);
    add_posix_and_kernel("pthread_setspecific", HleStubId::KernelPthreadSetspecific);
    add_posix_and_kernel("scePthreadGetspecific", HleStubId::KernelPthreadGetspecific);
    add_posix_and_kernel("pthread_getspecific", HleStubId::KernelPthreadGetspecific);
    add_posix_and_kernel("scePthreadGetthreadid", HleStubId::KernelPthreadGetthreadid);
    add_sha1("libkernel", "_umtx_op", HleStubId::KernelUmtxOp);
    add_sha1("libkernel", "__tls_get_addr", HleStubId::KernelTlsGetAddr);
    add_sha1("libkernel", "sceKernelCreateSema", HleStubId::KernelCreateSema);
    add_sha1("libkernel", "sceKernelSignalSema", HleStubId::KernelSignalSema);
    add_sha1("libkernel", "sceKernelPollSema", HleStubId::KernelPollSema);
    add_sha1("libkernel", "sceKernelWaitSema", HleStubId::KernelWaitSema);
    add_sha1("libkernel", "sceKernelDeleteSema", HleStubId::KernelDeleteSema);
    add_sha1("libkernel", "sceKernelCreateEventFlag", HleStubId::KernelCreateEventFlag);
    add_sha1("libkernel", "sceKernelWaitEventFlag", HleStubId::KernelWaitEventFlag);
    add_sha1("libkernel", "sceKernelPollEventFlag", HleStubId::KernelPollEventFlag);
    add_sha1("libkernel", "sceKernelSetEventFlag", HleStubId::KernelSetEventFlag);
    add_sha1("libkernel", "sceKernelClearEventFlag", HleStubId::KernelClearEventFlag);
    add_sha1("libkernel", "sceKernelDeleteEventFlag", HleStubId::KernelDeleteEventFlag);
    add_posix_and_kernel("scePthreadOnce", HleStubId::KernelPthreadOnce);
    add_posix_and_kernel("pthread_once", HleStubId::KernelPthreadOnce);
    for (const std::string_view sym : {
             std::string_view{"scePthreadAttrInit"},
             std::string_view{"scePthreadAttrDestroy"},
             std::string_view{"scePthreadAttrSetinheritsched"},
             std::string_view{"scePthreadAttrSetschedparam"},
             std::string_view{"scePthreadAttrSetschedpolicy"},
             std::string_view{"scePthreadAttrSetaffinity"},
             std::string_view{"scePthreadAttrSetstacksize"},
             std::string_view{"scePthreadAttrSetguardsize"},
             std::string_view{"scePthreadAttrSetdetachstate"},
             std::string_view{"scePthreadSetprio"},
             std::string_view{"scePthreadJoin"},
             std::string_view{"scePthreadDetach"},
             std::string_view{"scePthreadRwlockattrInit"},
             std::string_view{"scePthreadRwlockattrDestroy"},
         }) {
      add_posix_and_kernel(sym, HleStubId::KernelReturnOk);
    }
    add_sha1("libSceVideoOut", "sceVideoOutAddFlipEvent", HleStubId::VideoOutAddFlipEvent);
    add_sha1("libSceVideoOut", "sceVideoOutGetVblankStatus", HleStubId::VideoOutGetVblankStatus);
    add_sha1("libSceVideoOut", "sceVideoOutGetOutputStatus", HleStubId::VideoOutGetOutputStatus);
    add_sha1("libSceVideoOut", "sceVideoOutSetBufferAttribute2", HleStubId::VideoOutSetBufferAttribute2);
    add_sha1("libSceVideoOut", "sceVideoOutSubmitChangeBufferAttribute2",
             HleStubId::VideoOutSubmitChangeBufferAttribute2);
    add_sha1("libSceVideoOut", "sceVideoOutIsOutputSupported", HleStubId::VideoOutIsOutputSupported);
    add_sha1("libSceVideoOut", "sceVideoOutInitializeOutputOptions", HleStubId::VideoOutInitializeOutputOptions);
    add_sha1("libSceVideoOut", "sceVideoOutAllowOutputResolutionWqhdDetection",
             HleStubId::KernelReturnOk);
    add_sha1("libSceVideoOut", "sceVideoOutAddVrrStatusFlagsPrivilege",
             HleStubId::KernelReturnOk);
    add_sha1("libSceVideoOutVrrStatus", "sceVideoOutAddVrrStatusFlagsPrivilege",
             HleStubId::KernelReturnOk);
    add_sha1("libSceVideoOut", "sceVideoOutConfigureOutput", HleStubId::KernelReturnOk);
    add_sha1("libSceVideoOut", "sceVideoOutSetFlipMaster", HleStubId::KernelReturnOk);
    add_sha1("libSceVideoOut", "sceVideoOutClearFlipMaster", HleStubId::KernelReturnOk);
    add_sha1("libSceUserService", "sceUserServiceInitialize", HleStubId::UserServiceInitialize);
    add_sha1("libSceUserService", "sceUserServiceTerminate", HleStubId::UserServiceTerminate);
    add_sha1("libSceUserService", "sceUserServiceGetEvent", HleStubId::UserServiceGetEvent);
    add_sha1("libSceUserService", "sceUserServiceGetEventVsh", HleStubId::UserServiceGetEvent);
    add_sha1("libSceSaveData", "sceSaveDataInitialize3", HleStubId::KernelReturnOk);
    add_sha1("libSceSaveData", "sceSaveDataInitialize2", HleStubId::KernelReturnOk);
    add_sha1("libSceSaveData", "sceSaveDataDirNameSearch", HleStubId::SaveDataDirNameSearch);
    add_sha1("libSceSaveData_native", "sceSaveDataInitialize3", HleStubId::KernelReturnOk);
    add_sha1("libSceSaveData_native", "sceSaveDataInitialize2", HleStubId::KernelReturnOk);
    add_sha1("libSceSaveData_native", "sceSaveDataDirNameSearch", HleStubId::SaveDataDirNameSearch);
    // grokie iter20: savedata async event plumbing. The Wolverine savedata worker (m3:0x3f90a80)
    // calls NID 2mfSRGdshtk (name unresolved; async, completes with event type 5) and then polls
    // sceSaveDataGetEventResult with NO sleep unless it returns 0x809F0018 (no event). The old
    // trace-stub returned 0 with a zeroed event (type 0) -> 3 billion calls / 120 s on one core.
    for (std::string_view lib : {std::string_view("libSceSaveData"), std::string_view("libSceSaveData_native")}) {
      add_sha1(lib, "sceSaveDataGetEventResult", HleStubId::SaveDataGetEventResult);
      list.push_back(NidBinding{0xda67d244676c86d9ULL, lib, "2mfSRGdshtk", HleStubId::SaveDataAsyncPrepare2mfS});
      add_sha1(lib, "sceSaveDataMount3", HleStubId::SaveDataMount3);
    }
    add_sha1("libSceAgc", "sceAgcDcbWriteData", HleStubId::AgcDcbWriteData);
    add_sha1("libSceAgc", "sceAgcAcbWriteData", HleStubId::AgcAcbWriteData);
    add_sha1("libSceAgc", "sceAgcDcbEventWrite", HleStubId::AgcDcbEventWrite);
    add_sha1("libSceAgc", "sceAgcAcbEventWrite", HleStubId::AgcAcbEventWrite);
    add_sha1("libSceAgc", "sceAgcQueueEndOfPipeActionPatchAddress", HleStubId::AgcQueueEopPatchAddress);
    add_sha1("libSceAgc", "sceAgcWriteDataPatchSetAddressOrOffset", HleStubId::AgcWriteDataPatchAddress);
    add_sha1("libSceAgc", "sceAgcAsyncWriteDataPatchSetAddressOrOffset", HleStubId::AgcWriteDataPatchAddress);
    add_sha1("libSceAgc", "sceAgcDcbWaitRegMem", HleStubId::AgcDcbWaitRegMem);
    add_sha1("libSceAgc", "sceAgcAcbWaitRegMem", HleStubId::AgcAcbWaitRegMem);
    add_sha1("libSceAgc", "sceAgcWaitRegMemPatchAddress", HleStubId::AgcWaitRegMemPatchAddress);
    add_sha1("libSceAgc", "sceAgcDcbDmaData", HleStubId::AgcDcbDmaData);
    add_sha1("libSceAgc", "sceAgcAcbDmaData", HleStubId::AgcAcbDmaData);
    add_sha1("libSceAgc", "sceAgcAcbDispatchIndirect",
             std::getenv("PS5_ACB_DISPATCH_INDIRECT_LEGACY") != nullptr ? HleStubId::AgcDcbDispatchIndirect
                                                                       : HleStubId::AgcAcbDispatchIndirect);
    add_sha1("libSceAgc", "sceAgcDcbStallCommandBufferParser", HleStubId::AgcCbAllocNop2);
    add_sha1("libSceAgcDriver", "sceAgcDriverSubmitAcb", HleStubId::AgcDriverSubmitAcb);
    add_sha1("libSceAgcDriver", "sceAgcDriverSubmitMultiAcbs", HleStubId::AgcDriverSubmitMultiAcbs);
    add_sha1("libSceUserService", "sceUserServiceGetInitialUser", HleStubId::UserServiceGetInitialUser);
    add_sha1("libSceUserService", "sceUserServiceGetLoginUserIdList", HleStubId::UserServiceGetLoginUserIdList);
    add_sha1("libSceVideoOut", "sceVideoOutOpen", HleStubId::VideoOutOpen);
    add_sha1("libSceVideoOut", "sceVideoOutRegisterBuffers", HleStubId::VideoOutRegisterBuffers);
    add_sha1("libSceVideoOut", "sceVideoOutRegisterBuffers2", HleStubId::VideoOutRegisterBuffers2);
    add_sha1("libSceVideoOut", "sceVideoOutSubmitFlip", HleStubId::VideoOutSubmitFlip);
    add_sha1("libSceVideoOut", "sceVideoOutGetFlipStatus", HleStubId::VideoOutGetFlipStatus);
    add_sha1("libSceVideoOut", "sceVideoOutIsFlipPending", HleStubId::VideoOutIsFlipPending);
    add_sha1("libSceVideoOut", "sceVideoOutSetFlipRate", HleStubId::KernelReturnOk);
    add_sha1("libScePad", "scePadInit", HleStubId::PadInit);
    add_sha1("libScePad", "scePadOpen", HleStubId::PadOpen);
    add_sha1("libScePad", "scePadReadState", HleStubId::PadReadState);
    add_sha1("libScePad", "scePadRead", HleStubId::PadRead);
    add_sha1("libScePad", "scePadGetControllerInformation", HleStubId::PadGetControllerInformation);
    add_sha1("libScePad", "scePadGetHandle", HleStubId::PadGetHandle);
    add_sha1("libScePad", "scePadSetLightBar", HleStubId::KernelReturnOk);
    add_sha1("libScePad", "scePadResetLightBar", HleStubId::KernelReturnOk);
    add_sha1("libScePad", "scePadResetOrientation", HleStubId::KernelReturnOk);
    add_sha1("libScePad", "scePadSetMotionSensorState", HleStubId::KernelReturnOk);
    add_sha1("libScePad", "scePadSetTiltCorrectionState", HleStubId::KernelReturnOk);
    add_sha1("libScePad", "scePadSetAngularVelocityDeadbandState", HleStubId::KernelReturnOk);
    add_sha1("libScePad", "scePadSetVibration", HleStubId::KernelReturnOk);
    add_sha1("libScePad", "scePadSetVibrationMode", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut", "sceAudioOutInit", HleStubId::AudioOutInit);
    add_sha1("libSceAudioOut", "sceAudioOutOpen", HleStubId::AudioOutOpen);
    add_sha1("libSceAudioOut", "sceAudioOutOutput", HleStubId::AudioOutOutput);
    add_sha1("libScePad", "scePadSetTriggerEffect", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut2", "sceAudioOut2Initialize", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut2", "sceAudioOut2InitializeEx", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut2", "sceAudioOut2Terminate", HleStubId::AudioOut2Terminate);
    add_sha1("libSceAudioOut2", "sceAudioOut2Set3DLatency", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut2", "sceAudioOut2MasteringInit", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut2", "sceAudioOut2MasteringSetParam", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut2", "sceAudioOut2ContextQueryMemory", HleStubId::AudioOut2ContextQueryMemory);
    add_sha1("libSceAudioOut2", "sceAudioOut2ContextCreate", HleStubId::AudioOut2ContextCreate);
    add_sha1("libSceAudioOut2", "sceAudioOut2ContextDestroy", HleStubId::AudioOut2ContextDestroy);
    add_sha1("libSceAudioOut2", "sceAudioOut2ContextResetParam", HleStubId::AudioOut2ContextResetParam);
    add_sha1("libSceAudioOut2", "sceAudioOut2ContextSetAttributes", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut2", "sceAudioOut2ContextGetQueueLevel", HleStubId::AudioOut2ContextGetQueueLevel);
    add_sha1("libSceAudioOut2", "sceAudioOut2ContextPush", HleStubId::AudioOut2ContextPush);
    add_sha1("libSceAudioOut2", "sceAudioOut2ContextAdvance", HleStubId::AudioOut2ContextAdvance);
    add_sha1("libSceAudioOut2", "sceAudioOut2UserCreate", HleStubId::AudioOut2UserCreate);
    add_sha1("libSceAudioOut2", "sceAudioOut2UserDestroy", HleStubId::KernelReturnOk);
    add_sha1("libSceAudioOut2", "sceAudioOut2PortCreate", HleStubId::AudioOut2PortCreate);
    add_sha1("libSceAudioOut2", "sceAudioOut2PortDestroy", HleStubId::AudioOut2PortDestroy);
    add_sha1("libSceAudioOut2", "sceAudioOut2PortGetState", HleStubId::AudioOut2PortGetState);
    add_sha1("libSceAudioOut2", "sceAudioOut2PortSetAttributes", HleStubId::AudioOut2PortSetAttributes);
    add_sha1("libSceAudioOut2", "sceAudioOut2GetSpeakerInfo", HleStubId::AudioOut2GetSpeakerInfo);
    add_sha1("libSceSysmodule", "sceSysmoduleLoadModule", HleStubId::SysmoduleLoadModule);
    add_sha1("libSceAgcDriver", "sceAgcDriverSubmit", HleStubId::AgcSubmitDcb);
    add_sha1("libSceAgcDriver", "sceAgcDriverSubmitDcb", HleStubId::AgcSubmitDcbPacket);
    add_sha1("libSceAgcDriver", "sceAgcDriverAgrSubmitDcb", HleStubId::AgcSubmitDcbPacket);
    add_sha1("libSceAgcDriver", "sceAgcDriverSubmitMultiDcbs", HleStubId::AgcSubmitMultiDcbs);
    add_sha1("libSceAgcDriver", "sceAgcDriverAgrSubmitMultiDcbs", HleStubId::AgcSubmitMultiDcbs);
    add_sha1("libSceAgcDriver", "sceAgcDriverQueryResourceRegistrationUserMemoryRequirements",
             HleStubId::AgcDriverQueryResourceMemReqs);
    add_sha1("libSceAgcDriver", "sceAgcDriverSetTFRing", HleStubId::KernelReturnOk);
    add_sha1("libSceAgcDriver", "sceAgcDriverSetHsOffchipParam", HleStubId::KernelReturnOk);
    add_sha1("libSceAgcDriver", "sceAgcDriverRegisterOwner", HleStubId::KernelReturnOk);
    add_sha1("libSceAgcDriver", "sceAgcDriverRegisterResource", HleStubId::KernelReturnOk);
    add_sha1("libSceAgc", "sceAgcInitialize", HleStubId::KernelReturnOk);
    add_sha1("libSceAgc", "sceAgcInit", HleStubId::KernelReturnOk);
    list.push_back(NidBinding{0xdb72d1512bd8bb53ULL, "libSceAgc", "23LRUSvYu1M",
                              HleStubId::KernelReturnOk});  // sceAgcInit_0090
    add_sha1("libSceAgc", "sceAgcSuspendPoint", HleStubId::KernelReturnOk);
    add_sha1("libSceAgc", "sceAgcGetRegisterDefaults", HleStubId::AgcGetRegisterDefaults);
    add_sha1("libSceAgc", "sceAgcGetRegisterDefaultsInternal",
             HleStubId::AgcGetRegisterDefaultsInternal);
    add_sha1("libSceAgc", "sceAgcGetRegisterDefaults2", HleStubId::AgcGetRegisterDefaults2);
    add_sha1("libSceAgc", "sceAgcGetRegisterDefaults2Internal",
             HleStubId::AgcGetRegisterDefaults2Internal);
    add_sha1("libSceAgc", "sceAgcGetIsTrinityMode", HleStubId::AgcGetIsTrinityMode);
    add_sha1("libSceAgc", "sceAgcCreateShader", HleStubId::AgcCreateShader);
    add_sha1("libSceAgc", "sceAgcGetDataPacketPayloadAddress",
             HleStubId::AgcGetDataPacketPayloadAddress);
    list.push_back(NidBinding{0x57ef94801b50867dULL, "libSceAgc", "V++UgBtQhn0",
                              HleStubId::AgcGetDataPacketPayloadAddress});
    add_sha1("libSceAgc", "sceAgcCbSetShRegisterRangeDirect",
             HleStubId::AgcCbSetShRegisterRangeDirect);
    add_sha1("libSceAgc", "sceAgcCbSetUcRegisterRangeDirect",
             HleStubId::AgcCbSetUcRegisterRangeDirect);
    add_sha1("libSceAgc", "sceAgcDcbSetShRegistersIndirect",
             HleStubId::AgcDcbSetShRegistersIndirect);
    add_sha1("libSceAgc", "sceAgcGetFusedShaderSize_0080", HleStubId::AgcGetFusedShaderSize);  // dolOmWH+huQ
    add_sha1("libSceAgc", "sceAgcFuseShaderHalves_0200", HleStubId::AgcFuseShaderHalves);      // fd5Bp5tGTgo
    add_sha1("libSceAgc", "sceAgcDcbSetCxRegistersIndirect",
             HleStubId::AgcDcbSetCxRegistersIndirect);
    add_sha1("libSceAgc", "sceAgcDcbSetUcRegistersIndirect",
             HleStubId::AgcDcbSetUcRegistersIndirect);
    add_sha1("libSceAgc", "sceAgcSetShRegIndirectPatchSetAddress",
             HleStubId::AgcPatchIndirectAddress);
    add_sha1("libSceAgc", "sceAgcSetCxRegIndirectPatchSetAddress",
             HleStubId::AgcPatchIndirectAddress);
    add_sha1("libSceAgc", "sceAgcSetUcRegIndirectPatchSetAddress",
             HleStubId::AgcPatchIndirectAddress);
    add_sha1("libSceAgc", "sceAgcSetShRegIndirectPatchAddRegisters",
             HleStubId::AgcPatchIndirectAddRegisters);
    add_sha1("libSceAgc", "sceAgcSetCxRegIndirectPatchAddRegisters",
             HleStubId::AgcPatchIndirectAddRegisters);
    add_sha1("libSceAgc", "sceAgcSetUcRegIndirectPatchAddRegisters",
             HleStubId::AgcPatchIndirectAddRegisters);
    add_sha1("libSceAgc", "sceAgcSetShRegIndirectPatchSetNumRegisters",
             HleStubId::AgcPatchIndirectSetNumRegisters);
    add_sha1("libSceAgc", "sceAgcSetCxRegIndirectPatchSetNumRegisters",
             HleStubId::AgcPatchIndirectSetNumRegisters);
    add_sha1("libSceAgc", "sceAgcSetUcRegIndirectPatchSetNumRegisters",
             HleStubId::AgcPatchIndirectSetNumRegisters);
    add_sha1("libSceAgc", "sceAgcDcbResetQueue", HleStubId::AgcCbAllocNop2);
    add_sha1("libSceAgc", "sceAgcAcbResetQueue", HleStubId::AgcCbAllocNop2);
    add_sha1("libSceAgc", "sceAgcDcbPushMarker", HleStubId::AgcCbAllocNop0);
    add_sha1("libSceAgc", "sceAgcDcbPopMarker", HleStubId::AgcCbAllocNop0);
    add_sha1("libSceAgc", "sceAgcDcbPushMarkerSpan", HleStubId::AgcCbAllocNop0);
    add_sha1("libSceAgc", "sceAgcAcbPushMarker", HleStubId::AgcCbAllocNop0);
    add_sha1("libSceAgc", "sceAgcAcbPopMarker", HleStubId::AgcCbAllocNop0);
    add_sha1("libSceAgc", "sceAgcDcbAcquireMem", HleStubId::AgcCbAllocNop8);
    add_sha1("libSceAgc", "sceAgcAcbAcquireMem", HleStubId::AgcCbAllocNop8);
    add_sha1("libSceAgc", "sceAgcCbReleaseMem", HleStubId::AgcCbReleaseMem);
    add_sha1("libSceAgc", "sceAgcCbDispatch", HleStubId::AgcCbDispatch);
    add_sha1("libSceAgc", "sceAgcCbNop", HleStubId::AgcCbAllocNop2);
    add_sha1("libSceAgc", "sceAgcSetNop", HleStubId::AgcSetNop);
    add_sha1("libSceAgc", "sceAgcCbSetShRegisterRangeDirectGetSize",
             HleStubId::AgcCbSetShRegisterRangeDirectGetSize);
    add_sha1("libSceAgc", "sceAgcCbSetShRegistersDirect", HleStubId::AgcCbSetShRegistersDirect);
    add_sha1("libSceAgc", "sceAgcDcbDrawIndexAuto", HleStubId::AgcDcbDrawIndexAuto);
    add_sha1("libSceAgc", "sceAgcDcbDrawIndex", HleStubId::AgcDcbDrawIndex);
    add_sha1("libSceAgc", "sceAgcDcbDrawIndexOffset", HleStubId::AgcDcbDrawIndexOffset);
    add_sha1("libSceAgc", "sceAgcDcbSetIndexBuffer", HleStubId::AgcDcbSetIndexBuffer);
    add_sha1("libSceAgc", "sceAgcDcbSetIndexCount", HleStubId::AgcDcbSetIndexCount);
    add_sha1("libSceAgc", "sceAgcDcbSetIndexSize", HleStubId::AgcDcbSetIndexSize);
    add_sha1("libSceAgc", "sceAgcDcbSetBaseIndirectArgs", HleStubId::AgcDcbSetBaseIndirectArgs);
    add_sha1("libSceAgc", "sceAgcDcbDrawIndirect", HleStubId::AgcDcbDrawIndirect);
    add_sha1("libSceAgc", "sceAgcDcbDrawIndexIndirect", HleStubId::AgcDcbDrawIndexIndirect);
    add_sha1("libSceAgc", "sceAgcDcbDrawIndirectMulti", HleStubId::AgcDcbDrawIndirectMulti);
    add_sha1("libSceAgc", "sceAgcDcbDrawIndexIndirectMulti",
             HleStubId::AgcDcbDrawIndexIndirectMulti);
    add_sha1("libSceAgc", "sceAgcCreateInterpolantMapping_10000",
             HleStubId::AgcCreateInterpolantMapping10000);  // dbOlWdppb4o
    add_sha1("libSceAgc", "sceAgcCreateInterpolantMapping_0100",
             HleStubId::AgcCreateInterpolantMapping0100);
    add_sha1("libSceAgc", "sceAgcUpdateInterpolantMapping_10000",
             HleStubId::AgcUpdateInterpolantMapping10000);
    add_sha1("libSceAgc", "sceAgcUpdateInterpolantMapping_0100",
             HleStubId::AgcUpdateInterpolantMapping0100);
    add_sha1("libSceAgc", "sceAgcCreatePrimState", HleStubId::AgcCreatePrimState);  // D9sr1xGUriE
    add_sha1("libSceAgc", "sceAgcUpdatePrimState", HleStubId::AgcUpdatePrimState);  // Y3ymLfZ1384
    add_sha1("libSceAgc", "sceAgcDcbSetNumInstances", HleStubId::AgcDcbSetNumInstances);
    add_sha1("libSceAgc", "sceAgcDcbDispatchIndirect", HleStubId::AgcDcbDispatchIndirect);
    add_sha1("libSceAgc", "sceAgcDcbSetFlip", HleStubId::AgcDcbSetFlip);
    add_sha1("libSceAgc", "sceAgcDcbWaitUntilSafeForRendering",
             HleStubId::AgcDcbWaitUntilSafeForRendering);
    list.push_back(NidBinding{0xfca47359e915d76dULL, "libSceAgc", "-KRzWekV120",
                              HleStubId::AgcCbAllocNop2});
    add_sha1("libSceAppContent", "sceAppContentInitialize", HleStubId::KernelReturnOk);
    add_sha1("libSceNet", "sceNetPoolCreate", HleStubId::KernelReturnPositiveHandle);
    add_sha1("libSceSsl", "sceSslInit", HleStubId::KernelReturnPositiveHandle);
    add_sha1("libSceHttp", "sceHttpInit", HleStubId::KernelReturnPositiveHandle);
    add_sha1("libSceHttp", "sceHttpCreateTemplate", HleStubId::KernelReturnPositiveHandle);
    add_sha1("libSceAmpr", "sceAmprAmmGetVirtualAddressRanges",
             HleStubId::AmprAmmGetVirtualAddressRanges);
    add_sha1("libSceAmpr", "sceAmprAmmGiveDirectMemory", HleStubId::AmprAmmGiveDirectMemory);
    add_posix_and_kernel("clock_gettime", HleStubId::PosixClockGettime);
    add_sha1("libkernel", "sceKernelClockGettime", HleStubId::PosixClockGettime);
    add_sha1("libkernel", "sceKernelCreateEqueue", HleStubId::KernelCreateEqueue);
    add_sha1("libkernel", "sceKernelDeleteEqueue", HleStubId::KernelDeleteEqueue);
    add_sha1("libkernel", "sceKernelWaitEqueue", HleStubId::KernelWaitEqueue);
    add_sha1("libkernel", "sceKernelAddUserEvent", HleStubId::KernelAddUserEvent);
    add_sha1("libkernel", "sceKernelAddUserEventEdge", HleStubId::KernelAddUserEvent);
    add_sha1("libkernel", "sceKernelDeleteUserEvent", HleStubId::KernelDeleteUserEvent);
    add_sha1("libkernel", "sceKernelTriggerUserEvent", HleStubId::KernelTriggerUserEvent);
    add_sha1("libkernel", "sceKernelAddAmprEvent", HleStubId::KernelAddAmprEvent);
    add_sha1("libkernel", "sceKernelAddAmprSystemEvent", HleStubId::KernelAddAmprEvent);
    add_sha1("libkernel", "sceKernelDeleteAmprEvent", HleStubId::KernelDeleteAmprEvent);
    add_sha1("libkernel", "sceKernelDeleteAmprSystemEvent", HleStubId::KernelDeleteAmprEvent);
    add_sha1("libkernel", "sceKernelGetEventId", HleStubId::KernelGetEventId);
    add_sha1("libkernel", "sceKernelGetEventData", HleStubId::KernelGetEventData);
    add_sha1("libkernel", "sceKernelGetEventFflags", HleStubId::KernelGetEventFflags);
    add_sha1("libkernel", "sceKernelGetEventFilter", HleStubId::KernelGetEventFilter);
    add_sha1("libkernel", "sceKernelGetEventError", HleStubId::KernelGetEventError);
    add_sha1("libkernel", "sceKernelGetEventUserData", HleStubId::KernelGetEventUserData);
    add_sha1("libSceAmpr", "sceAmprCommandBufferSetBuffer", HleStubId::AmprCommandBufferSetBuffer);
    add_sha1("libSceAmpr", "sceAmprCommandBufferReset", HleStubId::AmprCommandBufferReset);
    add_sha1("libSceAmpr", "sceAmprCommandBufferGetSize", HleStubId::AmprCommandBufferGetSize);
    add_sha1("libSceAmpr", "sceAmprCommandBufferGetCurrentOffset",
             HleStubId::AmprCommandBufferGetCurrentOffset);
    add_sha1("libSceAmpr", "sceAmprCommandBufferGetNumCommands",
             HleStubId::AmprCommandBufferGetNumCommands);
    add_sha1("libSceAmpr", "sceAmprCommandBufferGetBufferBaseAddress",
             HleStubId::AmprCommandBufferGetBufferBaseAddress);
    add_sha1("libSceAmpr", "sceAmprCommandBufferWriteAddress_04_00",
             HleStubId::AmprCommandBufferWriteAddress);
    add_sha1("libSceAmpr", "sceAmprCommandBufferWriteAddressOnCompletion",
             HleStubId::AmprCommandBufferWriteAddress);
    add_sha1("libSceAmpr", "sceAmprCommandBufferWriteKernelEventQueue_04_00",
             HleStubId::AmprCommandBufferWriteKernelEventQueue);
    add_sha1("libSceAmpr", "sceAmprCommandBufferWriteKernelEventQueueOnCompletion",
             HleStubId::AmprCommandBufferWriteKernelEventQueue);
    add_sha1("libSceAmpr", "sceAmprCommandBufferWaitOnAddress_04_00",
             HleStubId::AmprCommandBufferWaitOnAddress);
    add_sha1("libSceAmpr", "sceAmprCommandBufferWaitOnAddress",
             HleStubId::AmprCommandBufferWaitOnAddress);
    add_sha1("libSceAmpr", "sceAmprCommandBufferSetMarker", HleStubId::KernelReturnOk);
    add_sha1("libSceAmpr", "sceAmprAmmCommandBufferMap", HleStubId::AmprAmmCommandBufferMap);
    add_sha1("libSceAmpr", "sceAmprAmmCommandBufferMapDirect", HleStubId::AmprAmmCommandBufferMap);
    add_sha1("libSceAmpr", "sceAmprAmmCommandBufferUnmap", HleStubId::AmprAmmCommandBufferUnmap);
    add_sha1("libSceAmpr", "sceAmprAmmSubmitCommandBuffer", HleStubId::AmprAmmSubmitCommandBuffer);
    add_sha1("libSceAmpr", "sceAmprAprCommandBufferConstructor", HleStubId::KernelReturnOk);
    add_sha1("libSceAmpr", "sceAmprAprCommandBufferDestructor", HleStubId::KernelReturnOk);
    add_sha1("libSceAmpr", "sceAmprAprCommandBufferReadFile", HleStubId::AmprAprCommandBufferReadFile);
    add_sha1("libkernel", "sceKernelAprResolveFilepathsToIds",
             HleStubId::KernelAprResolveFilepathsToIds);
    add_sha1("libkernel", "sceKernelAprResolveFilepathsToIdsAndFileSizes",
             HleStubId::KernelAprResolveFilepathsToIdsAndFileSizes);
    add_sha1("libkernel", "sceKernelAprGetFileSize", HleStubId::KernelAprGetFileSize);
    add_sha1("libkernel", "sceKernelAprSubmitCommandBuffer",
             HleStubId::KernelAprSubmitCommandBuffer);
    add_sha1("libkernel", "sceKernelAprSubmitCommandBufferAndGetId",
             HleStubId::KernelAprSubmitCommandBufferAndGetId);
    add_sha1("libkernel", "sceKernelAprSubmitCommandBufferAndGetResult",
             HleStubId::KernelAprSubmitCommandBufferAndGetResult);
    add_sha1("libkernel", "sceKernelAprWaitCommandBuffer", HleStubId::KernelAprWaitCommandBuffer);
    add_sha1("libSceFiber", "_sceFiberInitializeImpl", HleStubId::FiberInitialize);
    add_sha1("libSceFiber", "sceFiberInitialize", HleStubId::FiberInitialize);
    add_sha1("libSceFiber", "_sceFiberInitializeWithInternalOptionImpl", HleStubId::FiberInitialize);
    add_sha1("libSceFiber", "sceFiberFinalize", HleStubId::FiberFinalize);
    add_sha1("libSceFiber", "sceFiberRun", HleStubId::FiberRun);
    add_sha1("libSceFiber", "sceFiberSwitch", HleStubId::FiberSwitch);
    add_sha1("libSceFiber", "sceFiberReturnToThread", HleStubId::FiberReturnToThread);
    add_sha1("libSceFiber", "sceFiberGetSelf", HleStubId::FiberGetSelf);
    add_sha1("libSceFiber", "sceFiberOptParamInitialize", HleStubId::FiberOptParamInitialize);
    return list;
  }();
  return kBindings;
}

std::expected<HleStubId, HleError>
HleRuntime::resolve_nid(std::string_view library, std::uint64_t nid) const noexcept {
  for (const auto& entry : builtin_nids()) {
    if (entry.library == library && entry.nid == nid) {
      return entry.stub_id;
    }
  }
  return std::unexpected(HleError::UnknownNid);
}

namespace {
// PS5_TRACE_THREADS: thread create/name records plus a rate-limited log of
// what each guest thread blocks on (cond/sema/eventflag/equeue/sleep/read).
// Off by default; no behavior change either way.
bool trace_threads_on() noexcept {
  static const bool on = std::getenv("PS5_TRACE_THREADS") != nullptr;
  return on;
}
std::mutex g_thread_names_mu;
std::unordered_map<std::uint64_t, std::string> g_thread_names;  // self_ptr -> name
std::atomic<std::uint64_t> g_thread_names_gen{1};  // iter11: bumped on every name change
struct ThreadWaitTrace {
  HleStubId op = HleStubId::KernelGetSdkVersion;
  std::uint64_t obj = ~0ULL;
  std::uint64_t repeats = 0;
  std::chrono::steady_clock::time_point last{};
};
thread_local ThreadWaitTrace g_thread_wait_trace{};

bool read_guest_cstr(bool host_valid, HleRuntime::GuestBuffer hook, void* ud, std::uint64_t addr,
                     char* out, std::size_t cap) noexcept {
  if (addr < 0x10000ULL || cap == 0) return false;
  for (std::size_t i = 0; i + 1 < cap; ++i) {
    char c = 0;
    if (hook != nullptr) {
      const std::uint8_t* p = hook(ud, addr + i, 1);
      if (p == nullptr) return false;
      c = static_cast<char>(*p);
    } else {
      mach_vm_size_t got = 0;
      if (!host_valid || mach_vm_read_overwrite(mach_task_self(), addr + i, 1,
                                                reinterpret_cast<mach_vm_address_t>(&c), &got) != KERN_SUCCESS)
        return false;
    }
    out[i] = c;
    if (c == 0) return true;
  }
  out[cap - 1] = 0;
  return true;
}
std::uint32_t thread_tid_of(std::uint64_t self) noexcept {
  if (self < 0x10000ULL) return 0U;
  ScePthreadStubBlock blk{};
  mach_vm_size_t got = 0;
  if (mach_vm_read_overwrite(mach_task_self(), self, sizeof(blk), reinterpret_cast<mach_vm_address_t>(&blk), &got) !=
          KERN_SUCCESS || got != sizeof(blk))
    return 0U;
  return blk.tid;
}
std::string thread_name_of(std::uint64_t self) {
  std::lock_guard<std::mutex> lock(g_thread_names_mu);
  const auto it = g_thread_names.find(self);
  return it != g_thread_names.end() ? it->second : std::string(self == 0ULL ? "main" : "?");
}
// ---- grokie iter11 diagnostics (PS5_SYNC_COUNTERS / PS5_TRACE_POLL) ----
// Per guest thread: last HLE call (stub, args, rc, guest caller), in-call flag,
// and for threads whose name contains PS5_TRACE_POLL a 64-entry ring of recent
// calls (consecutive identical stub+arg0 calls are collapsed with a repeat count)
// plus a per-stub histogram. Nothing here runs unless one of the env vars is set.
const char* trace_poll_filter() noexcept {
  static const char* f = [] {
    const char* v = std::getenv("PS5_TRACE_POLL");
    return (v != nullptr && v[0] != '\0') ? v : nullptr;
  }();
  return f;
}
bool ui_thread_diag_on() noexcept {
  static const bool on = (std::getenv("PS5_UI_THREAD_DIAG") != nullptr && std::atoi(std::getenv("PS5_UI_THREAD_DIAG")) != 0);
  return on;
}
bool diag_on() noexcept {
  static const bool on = sync_counters_on() || trace_poll_filter() != nullptr || ui_thread_diag_on();
  return on;
}
std::atomic<const HleRuntime*> g_diag_hle_runtime{nullptr};
std::mutex g_ui_diag_mu;
constexpr std::size_t kPollRing = 64;
constexpr std::size_t kStubHist = 1024;
struct PollEntry {
  std::uint64_t seq = 0, a0 = 0, a1 = 0, a2 = 0, caller = 0, repeats = 0;
  std::int64_t rc = 0;
  std::uint16_t stub = 0;
};
struct DiagThread {
  std::uintptr_t host_tid = 0;
  std::atomic<std::uint64_t> self{0};
  std::atomic<std::uint32_t> gtid{0};
  std::uint64_t name_gen = 0;
  char name[48] = {};
  bool poll = false;
  std::atomic<bool> in_call{false};
  std::atomic<std::uint16_t> stub{0};
  std::atomic<std::uint64_t> a0{0}, a1{0}, a2{0}, caller{0}, calls{0}, rbp{0};
  std::atomic<std::int64_t> rc{0};
  std::uint64_t pending_caller = 0;
  // poll-only (written by the owning thread; read racily at dump time)
  std::array<PollEntry, kPollRing> ring{};
  std::atomic<std::uint64_t> ring_n{0};
  std::array<std::uint32_t, kStubHist> hist{};
  std::array<std::uint64_t, kStubHist> hist_ticks{};  // time inside each stub (mach ticks)
  std::uint64_t guest_ticks = 0;                       // time between HLE calls (guest code)
  std::uint64_t t_begin = 0, t_end = 0;
};
std::mutex g_diag_mu;
std::vector<DiagThread*> g_diag_threads;  // never freed (diagnostic, bounded by thread count)
std::vector<DiagThread*> g_ui_diag_threads;
thread_local DiagThread* g_tls_diag = nullptr;

// grokie iter22: per-thread copy of a DCB taken before agc_execute_pm4_dcb runs (see the
// SubmitDcbPacket comment). Returns the address the Metal hook should parse. PS5_DCB_NO_SNAPSHOT=1
// restores parsing the live (possibly self-modified) guest stream.
static std::uint64_t snapshot_dcb_for_hook(std::uint64_t addr, std::uint32_t dw_num) noexcept {
  static const bool off = std::getenv("PS5_DCB_NO_SNAPSHOT") != nullptr;
  if (off || addr == 0ULL || dw_num == 0U || dw_num > (64U << 20)) return addr;
  thread_local std::vector<std::uint32_t> snap;
  snap.resize(dw_num);
  std::memcpy(snap.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(addr)),
              static_cast<std::size_t>(dw_num) * 4U);
  return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(snap.data()));
}

// grokie iter22: PS5_TRACE_SUBMIT=<ms after first submit> logs every Agc submit (stub, args,
// thread, absolute steady ms) from that point on. Diagnostics only.
static void trace_agc_submit(const char* what, std::uint64_t a0, std::uint64_t a1, std::uint64_t a2,
                             std::uint64_t a3) noexcept {
  static const long long from_ms = [] {
    const char* e = std::getenv("PS5_TRACE_SUBMIT");
    return e != nullptr ? std::strtoll(e, nullptr, 0) : -1LL;
  }();
  if (from_ms < 0) return;
  const double now = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now().time_since_epoch()).count();
  static const double t0 = now;
  if (now - t0 < static_cast<double>(from_ms)) return;
  std::fprintf(stderr, "[agc-sub] thr=%p t=%.3f %s a0=%#llx a1=%#llx a2=%#llx a3=%#llx\n",
               static_cast<void*>(pthread_self()), now, what, static_cast<unsigned long long>(a0),
               static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
               static_cast<unsigned long long>(a3));
}
// iter22: guest return address of the HLE call in progress (0 unless diag is on).
std::uint64_t diag_current_caller() noexcept {
  const DiagThread* d = g_tls_diag;
  return d != nullptr ? d->pending_caller : 0ULL;
}
bool trace_sema_on() noexcept {
  static const bool on = std::getenv("PS5_TRACE_SEMA") != nullptr;
  return on;
}

std::string stub_display_name(std::uint16_t id) {
  static const std::unordered_map<std::uint16_t, std::string_view> names = [] {
    std::unordered_map<std::uint16_t, std::string_view> m;
    for (const auto& b : HleRuntime::builtin_nids()) m.emplace(static_cast<std::uint16_t>(b.stub_id), b.symbol_name);
    return m;
  }();
  const auto it = names.find(id);
  if (it != names.end()) return std::string(it->second);
  return "stub#" + std::to_string(id);
}

DiagThread* diag_thread_refresh() noexcept {
  DiagThread* d = g_tls_diag;
  if (d == nullptr) {
    d = new (std::nothrow) DiagThread();
    if (d == nullptr) return nullptr;
    d->host_tid = reinterpret_cast<std::uintptr_t>(pthread_self());
    {
      std::lock_guard<std::mutex> lock(g_diag_mu);
      g_diag_threads.push_back(d);
    }
    g_tls_diag = d;
  }
  const std::uint64_t self = g_tls_pthread_self;
  const std::uint64_t gen = g_thread_names_gen.load(std::memory_order_acquire);
  if (d->name_gen != gen || d->self.load(std::memory_order_relaxed) != self) {
    d->name_gen = gen;
    d->self.store(self, std::memory_order_relaxed);
    d->gtid.store(thread_tid_of(self), std::memory_order_relaxed);
    const std::string nm = thread_name_of(self);
    std::snprintf(d->name, sizeof(d->name), "%s", nm.c_str());
    // PS5_TRACE_POLL may be a comma-separated list of name substrings.
    d->poll = false;
    if (const char* f = trace_poll_filter(); f != nullptr) {
      std::string_view rest(f);
      while (!rest.empty() && !d->poll) {
        const std::size_t comma = rest.find(',');
        const std::string tok(rest.substr(0, comma));
        if (!tok.empty() && std::strstr(d->name, tok.c_str()) != nullptr) d->poll = true;
        rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
      }
    }
  }
  return d;
}

// Mutex ownership as seen at the HLE boundary (diag only): lock/trylock ok -> owner,
// unlock -> released, cond wait releases arg1 on entry and re-owns it on return.
struct MutexOwn {
  std::atomic<std::uint64_t> addr{0};
  std::atomic<const DiagThread*> owner{nullptr};
  std::atomic<std::uint64_t> caller{0}, locks{0}, contended{0};
  std::atomic<std::int32_t> depth{0};
};
constexpr std::size_t kMutexOwnSlots = 16384;
std::array<MutexOwn, kMutexOwnSlots>& mutex_own_table() {
  static auto* t = new std::array<MutexOwn, kMutexOwnSlots>();
  return *t;
}
MutexOwn* mutex_own(std::uint64_t addr, bool create) noexcept {
  if (addr == 0) return nullptr;
  auto& t = mutex_own_table();
  std::uint64_t h = addr * 0x9e3779b97f4a7c15ULL;
  h ^= h >> 29;
  for (std::size_t n = 0; n < 64; ++n) {
    MutexOwn& m = t[(h + n) % kMutexOwnSlots];
    std::uint64_t cur = m.addr.load(std::memory_order_acquire);
    if (cur == addr) return &m;
    if (cur == 0) {
      if (!create) return nullptr;
      if (m.addr.compare_exchange_strong(cur, addr, std::memory_order_acq_rel)) return &m;
      if (cur == addr) return &m;
    }
  }
  return nullptr;
}
void mutex_owned(std::uint64_t addr, const DiagThread* d, std::uint64_t caller) noexcept {
  if (MutexOwn* m = mutex_own(addr, true)) {
    m->owner.store(d, std::memory_order_relaxed);
    m->caller.store(caller, std::memory_order_relaxed);
    m->locks.fetch_add(1, std::memory_order_relaxed);
    m->depth.fetch_add(1, std::memory_order_relaxed);
  }
}
void mutex_released(std::uint64_t addr) noexcept {
  if (MutexOwn* m = mutex_own(addr, false)) {
    if (m->depth.fetch_sub(1, std::memory_order_relaxed) <= 1) {
      m->depth.store(0, std::memory_order_relaxed);
      m->owner.store(nullptr, std::memory_order_relaxed);
    }
  }
}

void diag_begin(HleStubId id, std::uint64_t a0, std::uint64_t a1, std::uint64_t a2) noexcept {
  DiagThread* d = diag_thread_refresh();
  if (d == nullptr) return;
  d->stub.store(static_cast<std::uint16_t>(id), std::memory_order_relaxed);
  d->a0.store(a0, std::memory_order_relaxed);
  d->a1.store(a1, std::memory_order_relaxed);
  d->a2.store(a2, std::memory_order_relaxed);
  d->caller.store(d->pending_caller, std::memory_order_relaxed);
  d->calls.fetch_add(1, std::memory_order_relaxed);
  d->in_call.store(true, std::memory_order_release);
  if (d->poll) {
    d->t_begin = mach_absolute_time();
    if (d->t_end != 0) d->guest_ticks += d->t_begin - d->t_end;
  }
  if (id == HleStubId::KernelPthreadCondWait || id == HleStubId::KernelPthreadCondTimedwait ||
      id == HleStubId::PosixCondTimedwait) {
    mutex_released(a1);
  } else if (id == HleStubId::KernelPthreadMutexLock) {
    if (MutexOwn* m = mutex_own(a0, false); m != nullptr && m->owner.load(std::memory_order_relaxed) != nullptr)
      m->contended.fetch_add(1, std::memory_order_relaxed);
  }
}

void diag_end(HleStubId id, std::uint64_t a0, std::uint64_t a1, std::uint64_t a2, std::int64_t rc) noexcept {
  DiagThread* d = g_tls_diag;
  if (d == nullptr) return;
  d->rc.store(rc, std::memory_order_relaxed);
  d->in_call.store(false, std::memory_order_release);
  switch (id) {
    case HleStubId::KernelPthreadMutexLock:
    case HleStubId::KernelPthreadMutexTrylock:
      if (rc == 0) mutex_owned(a0, d, d->pending_caller);
      break;
    case HleStubId::KernelPthreadMutexUnlock: mutex_released(a0); break;
    case HleStubId::KernelPthreadCondWait:
    case HleStubId::KernelPthreadCondTimedwait:
    case HleStubId::PosixCondTimedwait: mutex_owned(a1, d, d->pending_caller); break;
    default: break;
  }
  if (!d->poll) return;
  const auto sid = static_cast<std::uint16_t>(id);
  d->t_end = mach_absolute_time();
  if (sid < kStubHist) {
    ++d->hist[sid];
    if (d->t_begin != 0) d->hist_ticks[sid] += d->t_end - d->t_begin;
  }
  const std::uint64_t n = d->ring_n.load(std::memory_order_relaxed);
  if (n > 0) {
    PollEntry& last = d->ring[(n - 1) % kPollRing];
    if (last.stub == sid && last.a0 == a0 && last.caller == d->pending_caller) {
      ++last.repeats;
      last.rc = rc;
      last.a1 = a1;
      last.a2 = a2;
      return;
    }
  }
  PollEntry& e = d->ring[n % kPollRing];
  e.seq = d->calls.load(std::memory_order_relaxed);
  e.stub = sid;
  e.a0 = a0;
  e.a1 = a1;
  e.a2 = a2;
  e.caller = d->pending_caller;
  e.rc = rc;
  e.repeats = 0;
  d->ring_n.store(n + 1, std::memory_order_release);
}

void diag_dump(std::FILE* out) {
  std::vector<DiagThread*> threads;
  {
    std::lock_guard<std::mutex> lock(g_diag_mu);
    threads = g_diag_threads;
  }
  std::fprintf(out, "=== GUEST THREADS (iter11 diag; last HLE call per thread; caller = guest return addr) ===\n");
  for (const DiagThread* d : threads) {
    const std::uint64_t self = d->self.load(std::memory_order_relaxed);
    const std::string nm = thread_name_of(self);
    std::fprintf(out,
                 "  host=%#llx gtid=%u name=\"%s\" self=%#llx in_hle=%d calls=%llu %s=%s(%#llx,%#llx,%#llx) rc=%lld caller=%#llx%s\n",
                 static_cast<unsigned long long>(d->host_tid), thread_tid_of(self), nm.c_str(),
                 static_cast<unsigned long long>(self), d->in_call.load(std::memory_order_acquire) ? 1 : 0,
                 static_cast<unsigned long long>(d->calls.load(std::memory_order_relaxed)),
                 d->in_call.load(std::memory_order_relaxed) ? "current" : "last",
                 stub_display_name(d->stub.load(std::memory_order_relaxed)).c_str(),
                 static_cast<unsigned long long>(d->a0.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(d->a1.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(d->a2.load(std::memory_order_relaxed)),
                 static_cast<long long>(d->rc.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(d->caller.load(std::memory_order_relaxed)),
                 d->poll ? " [poll]" : "");
    {  // iter22: guest rbp return chain (rbp captured at the last HLE call)
      static const std::uint64_t eb = [] {
        const char* e = std::getenv("PS5_EBOOT_BASE");
        return e != nullptr ? std::strtoull(e, nullptr, 0) : 0ULL;
      }();
      auto rd = [](std::uint64_t a, std::uint64_t& v) {
        mach_vm_size_t got = 0;
        return a != 0 && mach_vm_read_overwrite(mach_task_self(), a, 8, reinterpret_cast<mach_vm_address_t>(&v), &got) == KERN_SUCCESS && got == 8;
      };
      std::uint64_t fp = d->rbp.load(std::memory_order_relaxed);
      std::fprintf(out, "      chain:");
      for (int k = 0; k < 12 && fp != 0; ++k) {
        std::uint64_t ret = 0, next = 0;
        if (!rd(fp + 8, ret) || !rd(fp, next)) break;
        if (eb != 0 && ret >= eb && ret < eb + 0xe3c8000ULL) {
          std::fprintf(out, " m3:%#llx", static_cast<unsigned long long>(ret - eb));
        } else {
          std::fprintf(out, " %#llx", static_cast<unsigned long long>(ret));
        }
        if (next <= fp) break;
        fp = next;
      }
      std::fprintf(out, "\n");
    }
    if (d->in_call.load(std::memory_order_relaxed) &&
        d->stub.load(std::memory_order_relaxed) == static_cast<std::uint16_t>(HleStubId::KernelPthreadMutexLock)) {
      const MutexOwn* m = mutex_own(d->a0.load(std::memory_order_relaxed), false);
      const DiagThread* o = m != nullptr ? m->owner.load(std::memory_order_relaxed) : nullptr;
      if (o != nullptr) {
        const std::uint64_t os = o->self.load(std::memory_order_relaxed);
        std::fprintf(out, "      -> mutex %#llx OWNED BY gtid=%u name=\"%s\" host=%#llx (owner locked at caller=%#llx; depth=%d locks=%llu contended=%llu); owner now %s %s caller=%#llx\n",
                     static_cast<unsigned long long>(d->a0.load(std::memory_order_relaxed)), thread_tid_of(os),
                     thread_name_of(os).c_str(), static_cast<unsigned long long>(o->host_tid),
                     static_cast<unsigned long long>(m->caller.load(std::memory_order_relaxed)),
                     m->depth.load(std::memory_order_relaxed),
                     static_cast<unsigned long long>(m->locks.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(m->contended.load(std::memory_order_relaxed)),
                     o->in_call.load(std::memory_order_relaxed) ? "IN" : "after",
                     stub_display_name(o->stub.load(std::memory_order_relaxed)).c_str(),
                     static_cast<unsigned long long>(o->caller.load(std::memory_order_relaxed)));
      } else {
        std::fprintf(out, "      -> mutex %#llx has no HLE-visible owner (%s)\n",
                     static_cast<unsigned long long>(d->a0.load(std::memory_order_relaxed)),
                     m != nullptr ? "released/never-owned per HLE view" : "untracked");
      }
    }
  }
  {
    std::fprintf(out, "=== HELD MUTEXES (HLE view, depth>0) ===\n");
    for (const MutexOwn& m : mutex_own_table()) {
      const DiagThread* o = m.owner.load(std::memory_order_relaxed);
      if (m.addr.load(std::memory_order_relaxed) == 0 || o == nullptr) continue;
      const std::uint64_t os = o->self.load(std::memory_order_relaxed);
      std::fprintf(out, "  mutex=%#llx owner gtid=%u name=\"%s\" caller=%#llx depth=%d locks=%llu contended=%llu\n",
                   static_cast<unsigned long long>(m.addr.load(std::memory_order_relaxed)), thread_tid_of(os),
                   thread_name_of(os).c_str(), static_cast<unsigned long long>(m.caller.load(std::memory_order_relaxed)),
                   m.depth.load(std::memory_order_relaxed),
                   static_cast<unsigned long long>(m.locks.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(m.contended.load(std::memory_order_relaxed)));
    }
  }
  const char* f = trace_poll_filter();
  if (f == nullptr) return;
  std::fprintf(out, "=== PS5_TRACE_POLL=\"%s\" (last %zu distinct calls, oldest first; xN = consecutive repeats) ===\n",
               f, kPollRing);
  for (const DiagThread* d : threads) {
    if (!d->poll) continue;
    const std::uint64_t self = d->self.load(std::memory_order_relaxed);
    std::fprintf(out, "  -- gtid=%u name=\"%s\" host=%#llx total_calls=%llu\n", thread_tid_of(self),
                 thread_name_of(self).c_str(), static_cast<unsigned long long>(d->host_tid),
                 static_cast<unsigned long long>(d->calls.load(std::memory_order_relaxed)));
    {
      // iter13: guest frame probe. For a thread spinning in the m3:0x3f39130 watchdog helper,
      // the caller's rbx (RenderPipeline::WaitFor `this`) is saved at [rbp-0x18].
      const auto rd = [](std::uint64_t a, std::uint64_t& v) noexcept {
        mach_vm_size_t got = 0;
        return a >= 0x10000ULL &&
               mach_vm_read_overwrite(mach_task_self(), a, 8, reinterpret_cast<mach_vm_address_t>(&v), &got) ==
                   KERN_SUCCESS && got == 8;
      };
      const std::uint64_t rbp = d->rbp.load(std::memory_order_relaxed);
      {
        std::fprintf(out, "     rbp chain (return addrs):");
        std::uint64_t fp = rbp;
        for (int depth = 0; depth < 12 && fp >= 0x10000ULL; ++depth) {
          std::uint64_t nfp = 0, ra = 0;
          if (!rd(fp, nfp) || !rd(fp + 8, ra)) break;
          std::fprintf(out, " %#llx", static_cast<unsigned long long>(ra));
          if (nfp <= fp) break;
          fp = nfp;
        }
        std::fprintf(out, "\n");
      }
      std::uint64_t obj = 0;
      std::fprintf(out, "     frame: rbp=%#llx", static_cast<unsigned long long>(rbp));
      if (rd(rbp - 0x18, obj)) {
        std::fprintf(out, " saved_rbx(WaitFor this)=%#llx\n", static_cast<unsigned long long>(obj));
        std::uint64_t f[8] = {};
        for (int k = 0; k < 8; ++k) (void)rd(obj + 8ULL * k, f[k]);
        std::fprintf(out, "     this[0..7]= %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx\n",
                     (unsigned long long)f[0], (unsigned long long)f[1], (unsigned long long)f[2], (unsigned long long)f[3],
                     (unsigned long long)f[4], (unsigned long long)f[5], (unsigned long long)f[6], (unsigned long long)f[7]);
        {
          // iter14: ProcessReprojection (m3:0x3e5e970) object probe: dims at +0/+4, readback buffer
          // pointer at +0x1660, flags at +0x189/+0x18a; main spins until buf[w*h-1] != sentinel.
          std::uint64_t dims = 0, rbuf = 0, flags = 0, tail = 0;
          (void)rd(obj, dims);
          (void)rd(obj + 0x1660, rbuf);
          (void)rd(obj + 0x188, flags);
          const std::int64_t w = static_cast<std::int32_t>(dims & 0xffffffffULL);
          const std::int64_t h = static_cast<std::int32_t>(dims >> 32);
          if (rbuf >= 0x10000ULL && w > 0 && h > 0 && w * h < (1LL << 26)) (void)rd(rbuf + (w * h - 2) * 4, tail);
          std::fprintf(out, "     reproj-probe: w=%lld h=%lld buf[+0x1660]=%#llx bytes=%#llx end=%#llx flags@188=%#llx tail_pair=%#llx\n",
                       (long long)w, (long long)h, (unsigned long long)rbuf, (unsigned long long)(w * h * 4),
                       (unsigned long long)(rbuf + w * h * 4), (unsigned long long)flags, (unsigned long long)tail);
        }
        {
          {
            // grokie iter22: when the frame is 0x3cca600's (chain[0] = m3:0x3e5e9b8), it pushes
            // r15,r14,r13,r12,rbx -> caller rbx (ProcessReprojection obj) at [rbp-0x28].
            std::uint64_t pobj = 0, pd = 0, pb = 0, pf = 0, pt = 0;
            if (rd(rbp - 0x28, pobj) && rd(pobj, pd) && rd(pobj + 0x1660, pb)) {
              (void)rd(pobj + 0x188, pf);
              const std::int64_t pw = static_cast<std::int32_t>(pd & 0xffffffffULL);
              const std::int64_t ph = static_cast<std::int32_t>(pd >> 32);
              if (pb >= 0x10000ULL && pw > 0 && ph > 0 && pw * ph < (1LL << 26)) (void)rd(pb + (pw * ph - 2) * 4, pt);
              std::fprintf(out, "     reproj-obj(rbp-0x28)=%#llx w=%lld h=%lld buf=%#llx end=%#llx flags@188=%#llx tail_pair=%#llx\n",
                           (unsigned long long)pobj, (long long)pw, (long long)ph, (unsigned long long)pb,
                           (unsigned long long)(pb + pw * ph * 4), (unsigned long long)pf, (unsigned long long)pt);
            }
          }
          std::uint64_t r13s = 0, r12s = 0, tailv = 0;
          if (rd(rbp - 0x18, r13s) && rd(rbp - 0x20, r12s) && r13s >= 0x10000ULL && r12s > 0 && r12s < (1ULL << 26)) {
            (void)rd(r13s + (r12s - 1) * 4 - 4, tailv);
            std::fprintf(out, "     reproj-frame(0x3cca600): buf(r13)=%#llx n(r12)=%llu end=%#llx tail_pair=%#llx (sentinel bf800000)\n",
                         (unsigned long long)r13s, (unsigned long long)r12s,
                         (unsigned long long)(r13s + r12s * 4), (unsigned long long)tailv);
          }
        }
        const std::uint64_t fence = f[1];
        std::uint64_t g[12] = {};
        for (int k = 0; k < 12; ++k) (void)rd(fence + 8ULL * k, g[k]);
        std::fprintf(out, "     fence(this[1])=%#llx target(this[2])=%#llx; fence[0..11]=", (unsigned long long)fence,
                     (unsigned long long)f[2]);
        for (int k = 0; k < 12; ++k) std::fprintf(out, " %#llx", (unsigned long long)g[k]);
        std::fprintf(out, "\n");
        for (int k = 1; k < 12; ++k) {
          std::uint64_t v = 0, v2 = 0;
          if (g[k] >= 0x100000ULL && rd(g[k], v)) {
            (void)rd(g[k] + 8, v2);
            std::fprintf(out, "       *fence[%d] (%#llx) = %#llx %#llx\n", k, (unsigned long long)g[k],
                         (unsigned long long)v, (unsigned long long)v2);
          }
        }
        std::uint64_t vt = 0, vf = 0;
        if (rd(fence, vt) && rd(vt + 0x38, vf))
          std::fprintf(out, "     fence vtable=%#llx vfunc[0x38]=%#llx vfunc[0x40 of queue]: ", (unsigned long long)vt,
                       (unsigned long long)vf);
        std::uint64_t qvt = 0, qf = 0;
        if (rd(f[0], qvt) && rd(qvt + 0x40, qf))
          std::fprintf(out, "queue=%#llx qvtable=%#llx qvfunc[0x40]=%#llx", (unsigned long long)f[0],
                       (unsigned long long)qvt, (unsigned long long)qf);
        std::fprintf(out, "\n");
        // Caller frame of the helper (m3:0x3f015d0 occlusion-query wait): query = [rbp1-0x48].
        std::uint64_t rbp1 = 0, ret = 0, q = 0, qb = 0;
        if (rd(rbp, rbp1) && rd(rbp + 8, ret) && rd(rbp1 - 0x48, q)) {
          std::uint64_t qf[4] = {};
          for (int k = 0; k < 4; ++k) (void)rd(q + 0x40 + 8ULL * k, qf[k]);
          std::fprintf(out, "     caller ret=%#llx rbp1=%#llx query=%#llx q[0x40..0x58]=%#llx %#llx %#llx %#llx\n",
                       (unsigned long long)ret, (unsigned long long)rbp1, (unsigned long long)q,
                       (unsigned long long)qf[0], (unsigned long long)qf[1], (unsigned long long)qf[2],
                       (unsigned long long)qf[3]);
          qb = qf[0];
          std::fprintf(out, "     qbuf[0..31]=");
          for (int k = 0; k < 32; ++k) {
            std::uint64_t v = 0;
            (void)rd(qb + 8ULL * k, v);
            std::fprintf(out, " %llx", (unsigned long long)v);
          }
          std::fprintf(out, "\n");
        }
      } else {
        std::fprintf(out, " (unreadable)\n");
      }
    }
    std::vector<std::pair<std::uint32_t, std::uint16_t>> hist;
    for (std::size_t i = 0; i < kStubHist; ++i)
      if (d->hist[i] != 0) hist.emplace_back(d->hist[i], static_cast<std::uint16_t>(i));
    std::sort(hist.rbegin(), hist.rend());
    std::fprintf(out, "     histogram:");
    for (std::size_t i = 0; i < hist.size() && i < 16; ++i)
      std::fprintf(out, " %s=%u", stub_display_name(hist[i].second).c_str(), hist[i].first);
    std::fprintf(out, "\n");
    mach_timebase_info_data_t tb{};
    (void)mach_timebase_info(&tb);
    const auto ms = [&](std::uint64_t t) { return static_cast<double>(t) * tb.numer / tb.denom / 1e6; };
    std::vector<std::pair<std::uint64_t, std::uint16_t>> tt;
    for (std::size_t i = 0; i < kStubHist; ++i)
      if (d->hist_ticks[i] != 0) tt.emplace_back(d->hist_ticks[i], static_cast<std::uint16_t>(i));
    std::sort(tt.rbegin(), tt.rend());
    std::fprintf(out, "     time_ms: guest_code=%.1f", ms(d->guest_ticks));
    for (std::size_t i = 0; i < tt.size() && i < 10; ++i)
      std::fprintf(out, " %s=%.1f", stub_display_name(tt[i].second).c_str(), ms(tt[i].first));
    std::fprintf(out, "\n");
    const std::uint64_t n = d->ring_n.load(std::memory_order_acquire);
    const std::uint64_t start = n > kPollRing ? n - kPollRing : 0;
    for (std::uint64_t i = start; i < n; ++i) {
      const PollEntry& e = d->ring[i % kPollRing];
      std::fprintf(out, "     #%llu %s(%#llx,%#llx,%#llx) rc=%lld caller=%#llx x%llu\n",
                   static_cast<unsigned long long>(e.seq), stub_display_name(e.stub).c_str(),
                   static_cast<unsigned long long>(e.a0), static_cast<unsigned long long>(e.a1),
                   static_cast<unsigned long long>(e.a2), static_cast<long long>(e.rc),
                   static_cast<unsigned long long>(e.caller), static_cast<unsigned long long>(e.repeats + 1));
    }
  }
}

std::string diag_label_for_self(std::uint64_t self) {
  if (!diag_on()) return std::string();
  return " gtid=" + std::to_string(thread_tid_of(self)) + " name=\"" + thread_name_of(self) + "\"";
}

const char* wait_op_name(HleStubId id) noexcept {
  switch (id) {
    case HleStubId::KernelPthreadCondWait: return "cond_wait";
    case HleStubId::KernelPthreadCondTimedwait: return "cond_timedwait";
    case HleStubId::KernelWaitSema: return "wait_sema";
    case HleStubId::KernelWaitEventFlag: return "wait_eventflag";
    case HleStubId::KernelWaitEqueue: return "wait_equeue";
    case HleStubId::KernelUsleep: return "usleep";
    case HleStubId::KernelRead: return "read";
    case HleStubId::KernelPread: return "pread";
    default: return nullptr;
  }
}
void trace_thread_wait(HleStubId id, std::uint64_t obj, std::uint64_t a1, std::uint64_t a2) {
  const char* name = wait_op_name(id);
  if (name == nullptr) return;
  auto& t = g_thread_wait_trace;
  const auto now = std::chrono::steady_clock::now();
  const bool same = (t.op == id && t.obj == obj);
  if (same && now - t.last < std::chrono::seconds(2)) {
    ++t.repeats;
    return;
  }
  const std::uint64_t self = g_tls_pthread_self;
  std::fprintf(stderr, "[thr] tid=%u name=\"%s\" %s obj=%#llx a1=%#llx a2=%#llx repeats=%llu\n",
               thread_tid_of(self), thread_name_of(self).c_str(), name,
               static_cast<unsigned long long>(obj), static_cast<unsigned long long>(a1),
               static_cast<unsigned long long>(a2), static_cast<unsigned long long>(t.repeats));
  t.op = id;
  t.obj = obj;
  t.repeats = 0;
  t.last = now;
}
}  // namespace

std::expected<std::int64_t, HleError>
HleRuntime::invoke(HleStubId stub_id,
                   std::uint64_t arg0,
                   std::uint64_t arg1,
                   std::uint64_t arg2,
                   std::uint64_t arg3,
                   std::uint64_t arg4,
                   std::uint64_t arg5) noexcept {
  // The process counter is sampled frequently and never emits a wait trace.
  if (stub_id != HleStubId::KernelGetProcessTime &&
      stub_id != HleStubId::KernelGetProcessTimeCounter &&
      stub_id != HleStubId::KernelReadTsc && trace_threads_on()) {
    trace_thread_wait(stub_id, arg0, arg1, arg2);
  }
  const bool diag = diag_on();
  if (diag) {
    if (g_diag_hle_runtime.load(std::memory_order_relaxed) == nullptr) {
      g_diag_hle_runtime.store(this, std::memory_order_release);
    }
    diag_begin(stub_id, arg0, arg1, arg2);
  }
  const bool is_last_flip_thr =
      (reinterpret_cast<std::uintptr_t>(pthread_self()) ==
       last_flip_thread_state().host_tid.load(std::memory_order_relaxed));
  if (is_last_flip_thr) {
    auto& lfs = last_flip_thread_state();
    lfs.stub.store(static_cast<std::uint16_t>(stub_id), std::memory_order_relaxed);
    lfs.a0.store(arg0, std::memory_order_relaxed);
    lfs.a1.store(arg1, std::memory_order_relaxed);
    lfs.in_call.store(true, std::memory_order_release);
    lfs.calls.fetch_add(1ULL, std::memory_order_relaxed);
  }
  SyncCounterRow* counter = nullptr;
  if (sync_counters_on() && sync_counter_op(stub_id) != nullptr) {
    counter = ensure_sync_table(sync_table)->counters->begin(stub_id, arg0, arg1, arg2);
  }
  const auto dispatch = [&]() noexcept -> std::expected<std::int64_t, HleError> {
  switch (stub_id) {
    case HleStubId::KernelPthreadSetName: {
      if (trace_threads_on() || diag_on()) {
        char nm[64] = {};
        if (read_guest_cstr(host_pointers_valid, guest_buffer_hook, guest_mem_user_data, arg1, nm, sizeof(nm))) {
          {
            std::lock_guard<std::mutex> lock(g_thread_names_mu);
            g_thread_names[arg0] = nm;
          }
          g_thread_names_gen.fetch_add(1, std::memory_order_release);
          if (trace_threads_on()) std::fprintf(stderr, "[thr] setname tid=%u -> \"%s\" (by tid=%u)\n", thread_tid_of(arg0), nm,
                       thread_tid_of(g_tls_pthread_self));
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelGetSdkVersion: {
      auto* sync = ensure_sync_table(sync_table);
      std::lock_guard<std::mutex> lock(sync->vm_mu);
      std::uint32_t ver = 0;
      (void)libkernel.get_sdk_version(ver);
      return static_cast<std::int64_t>(ver);
    }
    case HleStubId::KernelUsleep: {
      if (host_pointers_valid) {
        if (arg0 == 0ULL) {
          (void)sched_yield();
        } else {
          (void)::usleep(static_cast<useconds_t>(std::min<std::uint64_t>(arg0, 500000ULL)));
        }
      }
      return libkernel.usleep(static_cast<std::uint32_t>(arg0));
    }
    case HleStubId::KernelReturnOk:
      return kOrbisOk;
    case HleStubId::KernelLoadStartModule:
    case HleStubId::KernelDlsym:
    case HleStubId::KernelGetModuleInfo: {
      constexpr auto kEnoent = static_cast<OrbisResult>(0x80020002U);
      constexpr auto kEsrch = static_cast<OrbisResult>(0x80020003U);
      constexpr auto kEfault = static_cast<OrbisResult>(0x8002000eU);
      constexpr auto kEinval = static_cast<OrbisResult>(0x80020016U);
      constexpr auto kEnoexec = static_cast<OrbisResult>(0x80020008U);
      const bool trace = std::getenv("PS5_TRACE_MODLOAD") != nullptr;
      auto* sync = ensure_sync_table(sync_table);
      // Flat executors use addresses in this process. Copy through Mach so an
      // unmapped guest pointer reports EFAULT even when it crosses a page.
      auto copy_in = [&](std::uint64_t addr, void* dst, std::size_t size) {
        if (!addr) return false;
        if (guest_buffer_hook) {
          const auto* src = guest_buffer_hook(guest_mem_user_data, addr, size);
          if (!src) return false;
          std::memcpy(dst, src, size);
          return true;
        }
        mach_vm_size_t copied = 0;
        return host_pointers_valid && mach_vm_read_overwrite(mach_task_self(), addr, size,
            reinterpret_cast<mach_vm_address_t>(dst), &copied) == KERN_SUCCESS && copied == size;
      };
      auto copy_out = [&](std::uint64_t addr, const void* src, std::size_t size) {
        if (!addr) return false;
        if (guest_buffer_hook) {
          auto* dst = guest_buffer_hook(guest_mem_user_data, addr, size);
          if (!dst) return false;
          std::memcpy(dst, src, size);
          return true;
        }
        return host_pointers_valid && mach_vm_write(mach_task_self(), addr,
            reinterpret_cast<vm_offset_t>(src), static_cast<mach_msg_type_number_t>(size)) == KERN_SUCCESS;
      };
      auto read_string = [&](std::uint64_t addr, auto& text) {
        std::size_t offset = 0;
        while (offset < std::size(text)) {
          if (offset > UINT64_MAX - addr) return false;
          const auto at = addr + offset;
          const std::size_t page_left = vm_page_size - (at & (vm_page_size - 1));
          auto chunk = std::min(page_left, std::size(text) - offset);
          if (!copy_in(at, text + offset, chunk)) {
            // Interpreter mappings may end in the middle of a host page.
            chunk = 1;
            if (!copy_in(at, text + offset, chunk)) return false;
          }
          if (std::memchr(text + offset, 0, chunk)) return true;
          offset += chunk;
        }
        return false;
      };
      if (stub_id == HleStubId::KernelLoadStartModule) {
        char path[1024];
        if (!read_string(arg0, path)) return kEfault;
        {
          std::lock_guard lock(sync->vm_mu);
          const int fd = app_files.open(path, 0U);
          if (fd < 0) {
            static std::atomic<std::uint32_t> s_mlf{0U};
            if (trace || s_mlf.fetch_add(1U, std::memory_order_relaxed) < 32U) {
              std::fprintf(stderr, "[mod-load-fail] f%llu path=\"%s\" rc=%#x\n",
                           static_cast<unsigned long long>(video_out.flip_count()),
                           path, static_cast<unsigned>(kEnoent));
            }
            return kEnoent;
          }
          (void)app_files.close(static_cast<std::uint64_t>(fd));
        }
        const auto guest_path = std::filesystem::path(path).lexically_normal().native();
        OrbisResult rc = kEnoexec;
        std::lock_guard lock(sync->modules_mu);
        for (std::size_t i = 0; i < sync->modules.size(); ++i) {
          if (sync->modules[i].path == guest_path) {
            rc = static_cast<OrbisResult>(i);
            break;
          }
        }
        if (rc < 0) {
          static std::atomic<std::uint32_t> s_mlf2{0U};
          if (trace || s_mlf2.fetch_add(1U, std::memory_order_relaxed) < 32U) {
            std::fprintf(stderr, "[mod-load-fail] f%llu path=\"%s\" rc=%#x\n",
                         static_cast<unsigned long long>(video_out.flip_count()),
                         path, static_cast<unsigned>(rc));
          }
        } else if (trace) {
          std::fprintf(stderr, "[modload] sceKernelLoadStartModule \"%s\" -> %#x\n",
                       path, static_cast<unsigned>(rc));
        }
        return rc;
      }
      if (stub_id == HleStubId::KernelDlsym) {
        char name[256];
        if (!arg2 || !read_string(arg1, name)) return kEfault;
        const auto nid = compute_ps5_nid(name);
        std::uint64_t address = 0;
        {
          std::lock_guard lock(sync->modules_mu);
          if (arg0 < sync->modules.size()) {
            const auto& exports = sync->modules[arg0].exports;
            const auto it = exports.find(nid);
            if (it != exports.end()) address = it->second;
          }
        }
        OrbisResult rc = kEsrch;
        if (address) rc = copy_out(arg2, &address, sizeof(address)) ? kOrbisOk : kEfault;
        if (trace) std::fprintf(stderr, "[modload] sceKernelDlsym handle=%#llx sym=\"%s\" -> %#x\n",
                                static_cast<unsigned long long>(arg0), name, static_cast<unsigned>(rc));
        return rc;
      }
      // sceKernelGetModuleInfo(handle, SceKernelModuleInfo*): size(8) name[256]
      // segments[4]{addr u64,size u32,prot i32} segment_count u32 fingerprint[20].
      constexpr std::size_t kInfoSize = 0x160;
      std::lock_guard lock(sync->modules_mu);
      OrbisResult rc = kOrbisOk;
      std::uint64_t size = 0;
      if (arg0 >= sync->modules.size() || sync->modules[arg0].path.empty()) {
        rc = kEsrch;
      } else if (!copy_in(arg1, &size, sizeof(size))) {
        rc = kEfault;
      } else if (size < kInfoSize) {
        rc = kEinval;
      } else {
        std::array<std::uint8_t, kInfoSize> info{};
        std::memcpy(info.data(), &size, sizeof(size));
        const auto name = std::filesystem::path(sync->modules[arg0].path).filename().native();
        std::memcpy(info.data() + 8, name.data(), std::min<std::size_t>(name.size(), 255));
        if (!copy_out(arg1, info.data(), info.size())) rc = kEfault;
      }
      if (trace)
        std::fprintf(stderr, "[modload] sceKernelGetModuleInfo handle=%#llx -> %#x\n",
                     static_cast<unsigned long long>(arg0), static_cast<unsigned>(rc));
      return rc;
    }
    case HleStubId::KernelGetProcessTime:
      return static_cast<std::int64_t>(libkernel.get_process_time_us());
    case HleStubId::KernelGetProcessTimeCounter:
    case HleStubId::KernelReadTsc: {
      // Calibrated once at startup from the same counter bbcpu RDTSC reads (cntvct_el0 -> BBCPU_TSC_HZ 1.6 GHz).
      static const bool kClockUnify = [] {
        const char* c = std::getenv("PS5_CLOCK_UNIFY");
        return c != nullptr && c[0] == '1';
      }();
      static const bool kTscUnify = [] {
        const char* e = std::getenv("PS5_TSC_UNIFY");
        return kClockUnify || (e != nullptr && e[0] == '1');
      }();
      const bool use_unified = (stub_id == HleStubId::KernelGetProcessTimeCounter) ? kClockUnify : kTscUnify;
      if (!use_unified) {
        return static_cast<std::int64_t>(libkernel.get_process_time_us());
      }
      constexpr std::uint64_t kUnifiedTscHz = 1600000000ULL;
#if defined(__aarch64__)
      static std::uint64_t s_num = 0ULL;
      static std::uint64_t s_den = [] {
        std::uint64_t hz = 0ULL;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
        if (hz == 0ULL) hz = 24000000ULL;
        std::uint64_t x = kUnifiedTscHz, y = hz;
        while (y != 0ULL) {
          const std::uint64_t r = x % y;
          x = y;
          y = r;
        }
        s_num = kUnifiedTscHz / x;
        return hz / x;
      }();
      std::uint64_t cnt = 0ULL;
      __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
      return static_cast<std::int64_t>(cnt * s_num / s_den);
#else
      struct timespec ts {};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return static_cast<std::int64_t>(
          (static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec)) * 8ULL / 5ULL);
#endif
    }
    case HleStubId::KernelGetProcessTimeCounterFrequency: {
      const char* c = std::getenv("PS5_CLOCK_UNIFY");
      return (c != nullptr && c[0] == '1') ? 1600000000LL : 1000000LL;
    }
    case HleStubId::KernelGetTscFrequency: {
      const char* c = std::getenv("PS5_CLOCK_UNIFY");
      const char* e = std::getenv("PS5_TSC_UNIFY");
      return ((c != nullptr && c[0] == '1') || (e != nullptr && e[0] == '1')) ? 1600000000LL : 1000000LL;
    }
    case HleStubId::KernelGetPageSize:
      return 16384;
    case HleStubId::KernelPthreadMutexattrInit: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::uint64_t attr_handle = 1ULL;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        attr_handle = sync->next_mutexattr++;
        sync->attr_types[attr_handle] = PTHREAD_MUTEX_DEFAULT;
      }
      if (guest_write_u64_hook != nullptr || host_pointers_valid) {
        if (!write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                             attr_handle)) {
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadMutexattrSetprotocol: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::uint64_t attr_handle = 1ULL;
      if (guest_read_u64_hook != nullptr || host_pointers_valid) {
        if (!read_guest_u64(host_pointers_valid, guest_read_u64_hook, guest_mem_user_data, arg0,
                            attr_handle) ||
            attr_handle == 0ULL) {
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
      }
      const auto protocol = static_cast<std::int32_t>(arg1);
      if (protocol < 0 || protocol > 2) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadMutexattrSettype: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::uint64_t attr_handle = 1ULL;
      if (!read_guest_u64(host_pointers_valid, guest_read_u64_hook, guest_mem_user_data, arg0,
                          attr_handle) ||
          attr_handle == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      int ptype = PTHREAD_MUTEX_DEFAULT;
      switch (static_cast<std::int32_t>(arg1)) {
        case 1:
          ptype = PTHREAD_MUTEX_ERRORCHECK;
          break;
        case 2:
          ptype = PTHREAD_MUTEX_RECURSIVE;
          break;
        case 0:
        case 3:
        case 4:
          ptype = PTHREAD_MUTEX_NORMAL;
          break;
        default:
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::lock_guard<std::mutex> lock(sync->mu);
      sync->attr_types[attr_handle] = ptype;
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadMutexattrDestroy: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::uint64_t attr_handle = 0ULL;
      if (read_guest_u64(host_pointers_valid, guest_read_u64_hook, guest_mem_user_data, arg0,
                         attr_handle)) {
        auto* sync = ensure_sync_table(sync_table);
        std::lock_guard<std::mutex> lock(sync->mu);
        sync->attr_types.erase(attr_handle);
        (void)write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                              0ULL);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadMutexInit: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      int ptype = PTHREAD_MUTEX_DEFAULT;
      if (arg1 != 0ULL) {
        std::uint64_t attr_handle = 0ULL;
        if (read_guest_u64(host_pointers_valid, guest_read_u64_hook, guest_mem_user_data, arg1,
                           attr_handle)) {
          std::lock_guard<std::mutex> lock(sync->mu);
          if (const auto it = sync->attr_types.find(attr_handle); it != sync->attr_types.end()) {
            ptype = it->second;
          }
        }
      }
      if (!host_pointers_valid && guest_write_u64_hook == nullptr) {
        return kOrbisOk;
      }
      auto rec = sync->mutex_slab.make_shared(ptype);
      if (!rec->ok) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const std::uint64_t mtx_handle = reinterpret_cast<std::uintptr_t>(rec.get());
      if (!write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                           mtx_handle)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::lock_guard<std::mutex> lock(sync->mu);
      sync->mutex_by_handle[mtx_handle] = rec;
      sync->mutex_by_guest_addr[arg0] = std::move(rec);
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadMutexDestroy: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::uint64_t handle = 0ULL;
      (void)read_guest_u64(host_pointers_valid, guest_read_u64_hook, guest_mem_user_data, arg0,
                           handle);
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (handle != 0ULL) {
          if (const auto it = sync->mutex_by_handle.find(handle); it != sync->mutex_by_handle.end()) {
            it->second->destroyed = true;
            sync->retired_mutexes.push_back(std::move(it->second));
            sync->mutex_by_handle.erase(it);
          }
        }
        if (const auto git = sync->mutex_by_guest_addr.find(arg0);
            git != sync->mutex_by_guest_addr.end()) {
          const std::uint64_t h = reinterpret_cast<std::uintptr_t>(git->second.get());
          git->second->destroyed = true;
          sync->retired_mutexes.push_back(std::move(git->second));
          sync->mutex_by_handle.erase(h);
          sync->mutex_by_guest_addr.erase(git);
        }
      }
      (void)write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                            0ULL);
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadMutexLock: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      if (auto* fast = fast_mutex_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        const int rc = pthread_mutex_lock(&fast->mtx);
        return rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto rec = resolve_or_create_mutex(sync, arg0, PTHREAD_MUTEX_DEFAULT, host_pointers_valid,
                                         guest_read_u64_hook, guest_write_u64_hook,
                                         guest_mem_user_data, true);
      if (!rec) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const int rc = pthread_mutex_lock(&rec->mtx);
      return rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
    }
    case HleStubId::KernelPthreadMutexTrylock: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      if (auto* fast = fast_mutex_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        const int rc = pthread_mutex_trylock(&fast->mtx);
        if (rc == EBUSY) {
          return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceKernelErrEbusy));
        }
        return rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto rec = resolve_or_create_mutex(sync, arg0, PTHREAD_MUTEX_DEFAULT, host_pointers_valid,
                                         guest_read_u64_hook, guest_write_u64_hook,
                                         guest_mem_user_data, true);
      if (!rec) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const int rc = pthread_mutex_trylock(&rec->mtx);
      if (rc == EBUSY) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceKernelErrEbusy));
      }
      return rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
    }
    case HleStubId::KernelPthreadMutexUnlock: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      if (auto* fast = fast_mutex_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        (void)pthread_mutex_unlock(&fast->mtx);
        return kOrbisOk;
      }
      auto rec = resolve_or_create_mutex(sync, arg0, PTHREAD_MUTEX_DEFAULT, host_pointers_valid,
                                         guest_read_u64_hook, guest_write_u64_hook,
                                         guest_mem_user_data, false);
      if (!rec) {
        return kOrbisOk;
      }
      (void)pthread_mutex_unlock(&rec->mtx);
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadCondInit: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      auto rec = sync->cond_slab.make_shared();
      if (!rec->ok) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const std::uint64_t cond_handle = reinterpret_cast<std::uintptr_t>(rec.get());
      if (!write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                           cond_handle)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::lock_guard<std::mutex> lock(sync->mu);
      sync->cond_by_handle[cond_handle] = rec;
      sync->cond_by_guest_addr[arg0] = std::move(rec);
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadCondWait: {
      if (arg0 == 0ULL || arg1 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      ScopedWaitTrack wt(sync, "cond", arg0, arg1, 0ULL, false);
      if (auto* fc = fast_cond_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        if (auto* fm = fast_mutex_lookup(sync, arg1, host_pointers_valid, guest_read_u64_hook)) {
          const int rc = pthread_cond_wait(&fc->cv, &fm->mtx);
          return rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
      }
      auto cond = resolve_or_create_cond(sync, arg0, host_pointers_valid, guest_read_u64_hook,
                                         guest_write_u64_hook, guest_mem_user_data, true);
      auto mtx = resolve_or_create_mutex(sync, arg1, PTHREAD_MUTEX_DEFAULT, host_pointers_valid,
                                         guest_read_u64_hook, guest_write_u64_hook,
                                         guest_mem_user_data, true);
      if (!cond || !mtx) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const int rc = pthread_cond_wait(&cond->cv, &mtx->mtx);
      return rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
    }
    case HleStubId::KernelPthreadCondTimedwait: {
      if (arg0 == 0ULL || arg1 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      // PS5_TRACE_COND: sampled trace of the host wait (path, rc, time in
      // call, running rc totals). Built to catch timedwaits that return
      // instantly instead of blocking: RenderThread::Sync spins through
      // this stub at ~1.7M calls/sec in the PPSA03671 stall (Dec 2026),
      // which a healthy 100 ms wait cannot do. Behavior is unchanged
      // whether the trace is on or off.
      static const bool trace_cond = std::getenv("PS5_TRACE_COND") != nullptr;
      static std::atomic<std::uint64_t> trace_calls{0};
      static std::atomic<std::uint64_t> trace_rc_ok{0};
      static std::atomic<std::uint64_t> trace_rc_timeout{0};
      static std::atomic<std::uint64_t> trace_rc_einval{0};
      static std::atomic<std::uint64_t> trace_rc_other{0};
      const auto trace_t0 = std::chrono::steady_clock::now();
      struct timespec ts {};
      clock_gettime(CLOCK_REALTIME, &ts);
      const std::uint64_t usec = static_cast<std::uint32_t>(arg2);
      ts.tv_sec += static_cast<time_t>(usec / 1000000ULL);
      ts.tv_nsec += static_cast<long>((usec % 1000000ULL) * 1000ULL);
      if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
      }
      auto* sync = ensure_sync_table(sync_table);
      ScopedWaitTrack wt(sync, "cond_timed", arg0, arg1, usec, true);
      int wait_rc = -1;  // host rc; -1 until a host wait actually runs
      const char* wait_path = "noresolve";
      bool waited = false;
      if (auto* fc = fast_cond_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        if (auto* fm = fast_mutex_lookup(sync, arg1, host_pointers_valid, guest_read_u64_hook)) {
          wait_rc = pthread_cond_timedwait(&fc->cv, &fm->mtx, &ts);
          wait_path = "fast";
          waited = true;
        }
      }
      if (!waited) {
        auto cond = resolve_or_create_cond(sync, arg0, host_pointers_valid, guest_read_u64_hook,
                                           guest_write_u64_hook, guest_mem_user_data, true);
        auto mtx = resolve_or_create_mutex(sync, arg1, PTHREAD_MUTEX_DEFAULT, host_pointers_valid,
                                           guest_read_u64_hook, guest_write_u64_hook,
                                           guest_mem_user_data, true);
        if (cond && mtx) {
          wait_rc = pthread_cond_timedwait(&cond->cv, &mtx->mtx, &ts);
          wait_path = "resolve";
          waited = true;
        }
      }
      if (trace_cond) {
        if (wait_rc == 0) {
          trace_rc_ok.fetch_add(1, std::memory_order_relaxed);
        } else if (wait_rc == ETIMEDOUT) {
          trace_rc_timeout.fetch_add(1, std::memory_order_relaxed);
        } else if (wait_rc == EINVAL) {
          trace_rc_einval.fetch_add(1, std::memory_order_relaxed);
        } else {
          trace_rc_other.fetch_add(1, std::memory_order_relaxed);
        }
        const std::uint64_t n = trace_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 64 || (n % 65536) == 0) {
          const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                      std::chrono::steady_clock::now() - trace_t0)
                                      .count();
          std::fprintf(stderr,
                       "[cond] timedwait #%llu cond=%#llx mutex=%#llx usec=%llu path=%s "
                       "rc=%d elapsed_us=%lld totals ok=%llu timeout=%llu einval=%llu "
                       "other=%llu\n",
                       static_cast<unsigned long long>(n),
                       static_cast<unsigned long long>(arg0),
                       static_cast<unsigned long long>(arg1),
                       static_cast<unsigned long long>(usec), wait_path, wait_rc,
                       static_cast<long long>(elapsed_us),
                       static_cast<unsigned long long>(
                           trace_rc_ok.load(std::memory_order_relaxed)),
                       static_cast<unsigned long long>(
                           trace_rc_timeout.load(std::memory_order_relaxed)),
                       static_cast<unsigned long long>(
                           trace_rc_einval.load(std::memory_order_relaxed)),
                       static_cast<unsigned long long>(
                           trace_rc_other.load(std::memory_order_relaxed)));
        }
      }
      if (!waited) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (wait_rc == ETIMEDOUT) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceKernelErrEtimedout));
      }
      return wait_rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
    }
    case HleStubId::PosixCondTimedwait: {
      if (arg0 == 0ULL || arg1 == 0ULL || arg2 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      struct timespec ts {};
      std::memcpy(&ts, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg2)),
                  sizeof(ts));
      auto* sync = ensure_sync_table(sync_table);
      if (auto* fc = fast_cond_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        if (auto* fm = fast_mutex_lookup(sync, arg1, host_pointers_valid, guest_read_u64_hook)) {
          const int rc = pthread_cond_timedwait(&fc->cv, &fm->mtx, &ts);
          if (rc == ETIMEDOUT) {
            return static_cast<std::int64_t>(kPosixEtimedout);
          }
          return rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
      }
      auto cond = resolve_or_create_cond(sync, arg0, host_pointers_valid, guest_read_u64_hook,
                                         guest_write_u64_hook, guest_mem_user_data, true);
      auto mtx = resolve_or_create_mutex(sync, arg1, PTHREAD_MUTEX_DEFAULT, host_pointers_valid,
                                         guest_read_u64_hook, guest_write_u64_hook,
                                         guest_mem_user_data, true);
      if (!cond || !mtx) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const int rc = pthread_cond_timedwait(&cond->cv, &mtx->mtx, &ts);
      if (rc == ETIMEDOUT) {
        return static_cast<std::int64_t>(kPosixEtimedout);
      }
      return rc == 0 ? kOrbisOk : static_cast<std::int64_t>(kSceKernelErrorEinval);
    }
    case HleStubId::KernelPthreadCondSignal: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      if (auto* fc = fast_cond_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        (void)pthread_cond_signal(&fc->cv);
        return kOrbisOk;
      }
      auto cond = resolve_or_create_cond(sync, arg0, host_pointers_valid, guest_read_u64_hook,
                                         guest_write_u64_hook, guest_mem_user_data, false);
      if (cond) {
        (void)pthread_cond_signal(&cond->cv);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadCondBroadcast: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      if (auto* fc = fast_cond_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        (void)pthread_cond_broadcast(&fc->cv);
        return kOrbisOk;
      }
      auto cond = resolve_or_create_cond(sync, arg0, host_pointers_valid, guest_read_u64_hook,
                                         guest_write_u64_hook, guest_mem_user_data, false);
      if (cond) {
        (void)pthread_cond_broadcast(&cond->cv);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadCondDestroy: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::uint64_t handle = 0ULL;
      (void)read_guest_u64(host_pointers_valid, guest_read_u64_hook, guest_mem_user_data, arg0,
                           handle);
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (handle != 0ULL) {
          if (const auto it = sync->cond_by_handle.find(handle); it != sync->cond_by_handle.end()) {
            it->second->destroyed = true;
            sync->retired_conds.push_back(std::move(it->second));
            sync->cond_by_handle.erase(it);
          }
        }
        if (const auto git = sync->cond_by_guest_addr.find(arg0);
            git != sync->cond_by_guest_addr.end()) {
          const std::uint64_t h = reinterpret_cast<std::uintptr_t>(git->second.get());
          git->second->destroyed = true;
          sync->retired_conds.push_back(std::move(git->second));
          sync->cond_by_handle.erase(h);
          sync->cond_by_guest_addr.erase(git);
        }
      }
      (void)write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                            0ULL);
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadRwlockInit: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      auto rec = sync->rwlock_slab.make_shared();
      if (!rec->ok) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const std::uint64_t rw_handle = reinterpret_cast<std::uintptr_t>(rec.get());
      if (!write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                           rw_handle)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::lock_guard<std::mutex> lock(sync->mu);
      sync->rwlock_by_handle[rw_handle] = rec;
      sync->rwlock_by_guest_addr[arg0] = std::move(rec);
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadRwlockRdlock: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      if (auto* frw = fast_rwlock_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        return pthread_rwlock_rdlock(&frw->rw) == 0 ? kOrbisOk
                                                    : static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto rw = resolve_or_create_rwlock(sync, arg0, host_pointers_valid, guest_read_u64_hook,
                                         guest_write_u64_hook, guest_mem_user_data, true);
      if (!rw) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      return pthread_rwlock_rdlock(&rw->rw) == 0 ? kOrbisOk
                                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    }
    case HleStubId::KernelPthreadRwlockWrlock: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      if (auto* frw = fast_rwlock_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        return pthread_rwlock_wrlock(&frw->rw) == 0 ? kOrbisOk
                                                    : static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto rw = resolve_or_create_rwlock(sync, arg0, host_pointers_valid, guest_read_u64_hook,
                                         guest_write_u64_hook, guest_mem_user_data, true);
      if (!rw) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      return pthread_rwlock_wrlock(&rw->rw) == 0 ? kOrbisOk
                                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    }
    case HleStubId::KernelPthreadRwlockUnlock: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      if (auto* frw = fast_rwlock_lookup(sync, arg0, host_pointers_valid, guest_read_u64_hook)) {
        (void)pthread_rwlock_unlock(&frw->rw);
        return kOrbisOk;
      }
      auto rw = resolve_or_create_rwlock(sync, arg0, host_pointers_valid, guest_read_u64_hook,
                                         guest_write_u64_hook, guest_mem_user_data, false);
      if (rw) {
        (void)pthread_rwlock_unlock(&rw->rw);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadRwlockDestroy: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::uint64_t handle = 0ULL;
      (void)read_guest_u64(host_pointers_valid, guest_read_u64_hook, guest_mem_user_data, arg0,
                           handle);
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (handle != 0ULL) {
          if (const auto it = sync->rwlock_by_handle.find(handle); it != sync->rwlock_by_handle.end()) {
            it->second->destroyed = true;
            sync->retired_rwlocks.push_back(std::move(it->second));
            sync->rwlock_by_handle.erase(it);
          }
        }
        if (const auto git = sync->rwlock_by_guest_addr.find(arg0);
            git != sync->rwlock_by_guest_addr.end()) {
          const std::uint64_t h = reinterpret_cast<std::uintptr_t>(git->second.get());
          git->second->destroyed = true;
          sync->retired_rwlocks.push_back(std::move(git->second));
          sync->rwlock_by_handle.erase(h);
          sync->rwlock_by_guest_addr.erase(git);
        }
      }
      (void)write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                            0ULL);
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadKeyCreate: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::uint64_t key = 0ULL;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        key = sync->next_key++;
      }
      if (!write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                           key)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadSetspecific: {
      auto* sync = ensure_sync_table(sync_table);
      const std::uint64_t map_key = (sync->runtime_id << 32U) | (arg0 & 0xFFFFFFFFULL);
      g_tls_pthread_specific[map_key] = arg1;
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadGetspecific: {
      auto* sync = ensure_sync_table(sync_table);
      const std::uint64_t map_key = (sync->runtime_id << 32U) | (arg0 & 0xFFFFFFFFULL);
      const auto it = g_tls_pthread_specific.find(map_key);
      return it != g_tls_pthread_specific.end() ? static_cast<std::int64_t>(it->second) : 0LL;
    }
    case HleStubId::KernelPthreadGetthreadid: {
      if (g_tls_pthread_self != 0ULL) {
        const auto* blk = reinterpret_cast<const ScePthreadStubBlock*>(
            static_cast<std::uintptr_t>(g_tls_pthread_self));
        return static_cast<std::int64_t>(blk->tid);
      }
      return 100001LL;
    }
    case HleStubId::KernelUmtxOp: {
      const auto op = static_cast<std::uint32_t>(arg1);
      auto* sync = ensure_sync_table(sync_table);
      if (op == kUmtxOpWake || op == kUmtxOpWakePrivate) {
        std::lock_guard<std::mutex> lock(sync->umtx_mu);
        sync->umtx_cv.notify_all();
        return kOrbisOk;
      }
      if ((op == kUmtxOpWait || op == kUmtxOpWaitUint || op == kUmtxOpWaitUintPrivate) &&
          arg0 != 0ULL && host_pointers_valid) {
        bool has_deadline = false;
        std::chrono::system_clock::time_point deadline{};
        if (arg4 != 0ULL) {
          GuestUmtxTime ut{};
          if (arg3 >= sizeof(GuestUmtxTime)) {
            std::memcpy(&ut, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg4)),
                        sizeof(GuestUmtxTime));
          } else {
            struct timespec ts {};
            std::memcpy(&ts, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg4)),
                        sizeof(ts));
            ut.sec = ts.tv_sec;
            ut.nsec = ts.tv_nsec;
            ut.flags = 0U;
          }
          const auto dur =
              std::chrono::seconds(ut.sec) + std::chrono::nanoseconds(ut.nsec);
          if ((ut.flags & kUmtxAbstimeFlag) != 0U) {
            deadline = std::chrono::system_clock::time_point(
                std::chrono::duration_cast<std::chrono::system_clock::duration>(dur));
          } else {
            deadline = std::chrono::system_clock::now() +
                       std::chrono::duration_cast<std::chrono::system_clock::duration>(dur);
          }
          has_deadline = true;
        }
        auto matches_expected = [&]() noexcept -> bool {
          if (op == kUmtxOpWait) {
            const auto* p64 = reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(arg0));
            return __atomic_load_n(p64, __ATOMIC_SEQ_CST) == arg2;
          }
          const auto* p32 = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(arg0));
          return __atomic_load_n(p32, __ATOMIC_SEQ_CST) == static_cast<std::uint32_t>(arg2);
        };
        ScopedWaitTrack wt(sync, "umtx", arg0, arg2, op, has_deadline);
        std::unique_lock<std::mutex> lock(sync->umtx_mu);
        while (matches_expected() && !sync->shutting_down.load(std::memory_order_acquire)) {
          if (has_deadline) {
            if (sync->umtx_cv.wait_until(lock, deadline) == std::cv_status::timeout &&
                matches_expected()) {
              guest_errno = kPosixEtimedout;
              return -1LL;
            }
          } else {
            sync->umtx_cv.wait(lock);
          }
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadAttrGetaffinity: {
      if (arg1 != 0ULL) {
        if (guest_write_u64_hook != nullptr) {
          (void)guest_write_u64_hook(guest_mem_user_data, arg1, 0xFFULL);
        } else if (host_pointers_valid) {
          const std::uint64_t mask = 0xFFULL;
          std::memcpy(reinterpret_cast<void*>(arg1), &mask, sizeof(mask));
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadOnce: {
      if (arg0 != 0ULL && arg1 != 0ULL && host_pointers_valid) {
        auto* state_ptr = reinterpret_cast<std::int32_t*>(static_cast<std::uintptr_t>(arg0));
        std::int32_t expected = 0;
        if (__atomic_compare_exchange_n(state_ptr, &expected, 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
          if (guest_call_hook != nullptr) {
            (void)guest_call_hook(guest_call_user_data, arg1, 0, nullptr);
          } else {
            using InitFn = void (*)();
            reinterpret_cast<InitFn>(arg1)();
          }
          __atomic_store_n(state_ptr, 2, __ATOMIC_RELEASE);
        } else {
          while (__atomic_load_n(state_ptr, __ATOMIC_ACQUIRE) == 1) {
            (void)sched_yield();
          }
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelGetProcParam: {
      // Matches libc.prx 0x4d50 checks:
      //   proc_param[+0x00] >= 0x40, proc_param[+0x38] -> mem_param
      //   mem_param[+0x00] >= 0x40, [+0x08] >= 2, [+0x0C] == 1, [+0x30] -> libc_param
      //   libc_param[+0x00] >= 0x70
      struct alignas(16) SceLibcParamBlock {
        std::uint64_t size = 0x80ULL;
        std::uint32_t magic = 0x4342494CU;  // "LIBC"
        std::uint32_t version = 1U;
        std::uint64_t* heap_size = nullptr;
        std::uint64_t* heap_delayed_alloc = nullptr;
        std::uint64_t* heap_extended_alloc = nullptr;
        std::uint64_t* heap_initial_size = nullptr;
        std::array<std::uint8_t, 96> rest{};
      };
      struct alignas(16) SceKernelMemParamBlock {
        std::uint64_t size = 0x40ULL;
        std::uint32_t magic = 2U;
        std::uint32_t entry_count = 1U;
        std::array<std::uint64_t, 4> reserved{};
        const SceLibcParamBlock* libc_param = nullptr;
        std::array<std::uint8_t, 16> rest{};
      };
      struct alignas(16) SceKernelProcParamBlock {
        std::uint64_t size = 0x60ULL;
        std::uint32_t magic = 0x4942524FU;  // "ORBI"
        std::uint32_t entry_count = 3U;
        std::uint64_t sdk_version = 0x05000000ULL;
        const char* process_name = nullptr;
        std::uint64_t unk20 = 0;
        std::uint64_t unk28 = 0;
        const SceLibcParamBlock* libc_param_alt = nullptr;
        const SceKernelMemParamBlock* mem_param = nullptr;
        std::array<std::uint8_t, 64> rest{};
      };
      static SceLibcParamBlock kLibcParam{};
      static SceKernelMemParamBlock kMemParam = []() {
        SceKernelMemParamBlock m{};
        m.libc_param = &kLibcParam;
        return m;
      }();
      static const char kProcName[] = "eboot.bin";
      static SceKernelProcParamBlock kProcParam = []() {
        SceKernelProcParamBlock k{};
        k.process_name = kProcName;
        k.libc_param_alt = &kLibcParam;
        k.mem_param = &kMemParam;
        return k;
      }();
      return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&kProcParam));
    }
    case HleStubId::KernelPthreadSelf: {
      static ScePthreadStubBlock kMainThread = []() {
        ScePthreadStubBlock blk{};
        blk.tid = 100001U;
        blk.state = 1U;
        return blk;
      }();
      kMainThread.self_ptr = reinterpret_cast<std::uintptr_t>(&kMainThread);
      if (g_tls_pthread_self == 0ULL) {
        g_tls_pthread_self = kMainThread.self_ptr;
      }
      return static_cast<std::int64_t>(g_tls_pthread_self);
    }
    case HleStubId::KernelPthreadCreate: {
      if (arg0 == 0ULL || (guest_write_u64_hook == nullptr && !host_pointers_valid)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::uint64_t self_ptr = 0ULL;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        sync->created_threads.emplace_back();
        auto& blk = sync->created_threads.back();
        blk.tid = sync->next_tid++;
        blk.state = 1U;
        blk.self_ptr = reinterpret_cast<std::uintptr_t>(&blk);
        self_ptr = blk.self_ptr;
      }
      if (!write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                           self_ptr)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (trace_threads_on() || diag_on()) {
        char nm[64] = {};
        const bool has_name =
            read_guest_cstr(host_pointers_valid, guest_buffer_hook, guest_mem_user_data, arg4, nm, sizeof(nm));
        if (has_name) {
          {
            std::lock_guard<std::mutex> lock(g_thread_names_mu);
            g_thread_names[self_ptr] = nm;
          }
          g_thread_names_gen.fetch_add(1, std::memory_order_release);
        }
        if (trace_threads_on()) std::fprintf(stderr, "[thr] create tid=%u name=\"%s\" entry=%#llx arg=%#llx (by tid=%u \"%s\")\n",
                     thread_tid_of(self_ptr), has_name ? nm : "", static_cast<unsigned long long>(arg2),
                     static_cast<unsigned long long>(arg3), thread_tid_of(g_tls_pthread_self),
                     thread_name_of(g_tls_pthread_self).c_str());
      }
      if (guest_pthread_create_hook != nullptr && arg2 != 0ULL) {
        if (!guest_pthread_create_hook(guest_pthread_user_data, arg2, arg3, self_ptr)) {
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelPthreadExit: {
      if (guest_pthread_exit_hook != nullptr) {
        guest_pthread_exit_hook(guest_pthread_user_data, arg0);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelAvailableFlexibleMemorySize: {
      if (arg0 == 0ULL || (guest_write_u64_hook == nullptr && !host_pointers_valid)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      constexpr std::uint64_t kFlexBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
      if (guest_write_u64_hook != nullptr) {
        (void)guest_write_u64_hook(guest_mem_user_data, arg0, kFlexBytes);
      } else {
        std::memcpy(reinterpret_cast<void*>(arg0), &kFlexBytes, sizeof(kFlexBytes));
      }
      return kOrbisOk;
    }
    case HleStubId::KernelAvailableDirectMemorySize: {
      constexpr std::uint64_t kZeroStart = 0ULL;
      const std::uint64_t avail = 16ULL * 1024ULL * 1024ULL * 1024ULL;
      if (arg3 != 0ULL) {
        if (guest_write_u64_hook != nullptr) {
          (void)guest_write_u64_hook(guest_mem_user_data, arg3, kZeroStart);
        } else if (host_pointers_valid) {
          std::memcpy(reinterpret_cast<void*>(arg3), &kZeroStart, sizeof(kZeroStart));
        }
      }
      if (arg4 != 0ULL) {
        if (guest_write_u64_hook != nullptr) {
          (void)guest_write_u64_hook(guest_mem_user_data, arg4, avail);
        } else if (host_pointers_valid) {
          std::memcpy(reinterpret_cast<void*>(arg4), &avail, sizeof(avail));
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelErrnoPtr: {
      return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(&guest_errno));
    }
    case HleStubId::KernelTlsGetAddr: {
      const std::uint64_t addr = tls_get_addr(arg0);
      return static_cast<std::int64_t>(addr);
    }
    case HleStubId::KernelCreateSema: {
      const auto init_count = static_cast<std::int32_t>(arg3);
      const auto max_count = static_cast<std::int32_t>(arg4);
      if (arg0 == 0ULL || init_count < 0 || max_count <= 0 || init_count > max_count ||
          (guest_write_u64_hook == nullptr && !host_pointers_valid)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* semas = ensure_sema_table(sema_table);
      std::uint64_t handle = 0ULL;
      {
        std::lock_guard<std::mutex> lock(semas->mu);
        handle = semas->next_handle++;
        SemaState st{};
        st.count = init_count;
        st.max_count = max_count;
        if (arg1 != 0ULL && host_pointers_valid) {
          const char* nm = reinterpret_cast<const char*>(static_cast<std::uintptr_t>(arg1));
          st.name.assign(nm, strnlen(nm, 32));
        }
        st.create_caller = diag_current_caller();
        if (trace_sema_on()) {
          std::fprintf(stderr, "[sema] create h=%#llx name=\"%s\" init=%d max=%d caller=%#llx\n",
                       static_cast<unsigned long long>(handle), st.name.c_str(), init_count, max_count,
                       static_cast<unsigned long long>(st.create_caller));
        }
        semas->entries.emplace(handle, std::move(st));
      }
      if (guest_write_u64_hook != nullptr) {
        if (!guest_write_u64_hook(guest_mem_user_data, arg0, handle)) {
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
      } else {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &handle,
                    sizeof(handle));
      }
      return kOrbisOk;
    }
    case HleStubId::KernelSignalSema: {
      const auto sig_count = static_cast<std::int32_t>(arg1);
      if (sig_count <= 0) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (!sema_table) {
        return kOrbisOk;
      }
      auto* semas = static_cast<SemaTable*>(sema_table.get());
      std::lock_guard<std::mutex> lock(semas->mu);
      const auto it = semas->entries.find(arg0);
      if (it == semas->entries.end()) {
        return kOrbisOk;
      }
      auto& sema = it->second;
      // grokie fix (d): like the real kernel, signalling past max_count is an error and
      // leaves the semaphore untouched (previously the excess was silently clamped).
      if (static_cast<std::int64_t>(sema.count) + sig_count > sema.max_count) {
        ++sema.signal_rejected;
        sema.last_rejected_signal = sig_count;
        if (trace_sema_on() && sema.signal_rejected <= 32) {
          std::fprintf(stderr, "[sema] signal REJECTED h=%#llx name=\"%s\" count=%d +%d > max=%d waiters=%zu caller=%#llx\n",
                       static_cast<unsigned long long>(arg0), sema.name.c_str(), sema.count, sig_count,
                       sema.max_count, sema.waiting.size(),
                       static_cast<unsigned long long>(diag_current_caller()));
        }
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      ++sema.signals;
      sema.signal_units += static_cast<std::uint64_t>(sig_count);
      sema.last_signal_caller = diag_current_caller();
      std::int64_t available = static_cast<std::int64_t>(sema.count) + sig_count;
      // Assign permits under the lock so a poll cannot take a signalled waiter's permit.
      for (auto waiter = sema.waiting.begin(); waiter != sema.waiting.end();) {
        if ((*waiter)->requested > available) {
          ++waiter;
          continue;
        }
        available -= (*waiter)->requested;
        (*waiter)->granted = true;
        waiter = sema.waiting.erase(waiter);
      }
      sema.count = static_cast<std::int32_t>(std::min<std::int64_t>(available, sema.max_count));
      semas->cv.notify_all();
      return kOrbisOk;
    }
    case HleStubId::KernelPollSema: {
      const auto need_count = static_cast<std::int32_t>(arg1);
      if (need_count <= 0) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (!sema_table) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceKernelErrEbusy));
      }
      auto* semas = static_cast<SemaTable*>(sema_table.get());
      std::lock_guard<std::mutex> lock(semas->mu);
      const auto it = semas->entries.find(arg0);
      if (it == semas->entries.end() || it->second.count < need_count) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceKernelErrEbusy));
      }
      it->second.count -= need_count;
      ++it->second.polls_ok;
      return kOrbisOk;
    }
    case HleStubId::KernelWaitSema: {
      const auto need_count = static_cast<std::int32_t>(arg1);
      if (need_count <= 0) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (!sema_table) {
        return kOrbisOk;
      }
      auto* semas = static_cast<SemaTable*>(sema_table.get());
      std::uint32_t timeout_us = 0U;
      bool has_timeout = false;
      if (arg2 != 0ULL && host_pointers_valid) {
        std::memcpy(&timeout_us, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg2)),
                    sizeof(timeout_us));
        has_timeout = true;
      }
      std::unique_lock<std::mutex> lock(semas->mu);
      const auto it = semas->entries.find(arg0);
      if (it == semas->entries.end()) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      // grokie fix (d): a request larger than max_count can never be satisfied; the real
      // kernel rejects it with EINVAL instead of blocking forever.
      if (need_count > it->second.max_count) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      ++it->second.waits;
      it->second.wait_units += static_cast<std::uint64_t>(need_count);
      it->second.last_wait_caller = diag_current_caller();
      if (it->second.count >= need_count) {
        it->second.count -= need_count;
        return kOrbisOk;
      }
      SemaWaiter waiter{need_count};
      it->second.waiting.push_back(&waiter);
      const auto ready = [&] {
        return waiter.granted || semas->shutting_down || !semas->entries.contains(arg0);
      };
      ScopedWaitTrack wt(ensure_sync_table(sync_table), "sema", arg0,
                         static_cast<std::uint64_t>(need_count),
                         static_cast<std::uint64_t>(it->second.count), has_timeout);
      if (has_timeout) {
        if (timeout_us != 0) semas->cv.wait_for(lock, std::chrono::microseconds(timeout_us), ready);
      } else {
        semas->cv.wait(lock, ready);
      }
      if (waiter.granted) return kOrbisOk;
      const auto after = semas->entries.find(arg0);
      if (after == semas->entries.end()) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::erase(after->second.waiting, &waiter);
      ++after->second.wait_timeouts;
      return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceKernelErrEtimedout));
    }
    case HleStubId::KernelDeleteSema: {
      if (sema_table) {
        auto* semas = static_cast<SemaTable*>(sema_table.get());
        {
          std::lock_guard<std::mutex> lock(semas->mu);
          semas->entries.erase(arg0);
        }
        semas->cv.notify_all();
      }
      return kOrbisOk;
    }
    case HleStubId::KernelCreateEventFlag: {
      if (arg0 == 0ULL || (guest_write_u64_hook == nullptr && !host_pointers_valid)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      auto evf = std::make_shared<HostEventFlag>();
      evf->pattern = arg3;
      std::uint64_t handle = 0ULL;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        handle = sync->next_event_flag++;
        sync->event_flags.emplace(handle, evf);
      }
      if (!write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                           handle)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelWaitEventFlag:
    case HleStubId::KernelPollEventFlag: {
      const bool is_poll = (stub_id == HleStubId::KernelPollEventFlag);
      const std::uint64_t bit_pattern = arg1;
      const std::uint32_t wait_mode = static_cast<std::uint32_t>(arg2);
      const std::uint32_t match_mode = wait_mode & 0x3U;
      if (bit_pattern == 0ULL || (match_mode != 1U && match_mode != 2U) ||
          (wait_mode & 0x30U) == 0x30U) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEventFlag> evf;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->event_flags.find(arg0); it != sync->event_flags.end()) {
          evf = it->second;
        }
      }
      if (!evf) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::uint32_t timeout_us = 0U;
      const bool has_timeout = !is_poll && (arg4 != 0ULL) && host_pointers_valid;
      if (has_timeout) {
        std::memcpy(&timeout_us, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg4)),
                    sizeof(timeout_us));
      }
      auto satisfied = [&](std::uint64_t pat) {
        return (match_mode == 1U) ? ((pat & bit_pattern) == bit_pattern)
                                  : ((pat & bit_pattern) != 0ULL);
      };
      std::unique_lock<std::mutex> lock(evf->mu);
      if (!evf->deleted && !satisfied(evf->pattern) && !is_poll) {
        ScopedWaitTrack wt(sync, "evf", arg0, bit_pattern, evf->pattern, has_timeout);
        if (has_timeout) {
          if (timeout_us > 0U) {
            (void)evf->cv.wait_for(lock, std::chrono::microseconds(timeout_us),
                                   [&] { return evf->deleted || satisfied(evf->pattern); });
          }
        } else {
          evf->cv.wait(lock, [&] { return evf->deleted || satisfied(evf->pattern); });
        }
      }
      if (evf->deleted) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (arg3 != 0ULL) {
        (void)write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data,
                              arg3, evf->pattern);
      }
      if (!satisfied(evf->pattern)) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(
            is_poll ? kSceKernelErrEbusy : kSceKernelErrEtimedout));
      }
      if ((wait_mode & 0x10U) != 0U) {
        evf->pattern = 0ULL;
      } else if ((wait_mode & 0x20U) != 0U) {
        evf->pattern &= ~bit_pattern;
      }
      return kOrbisOk;
    }
    case HleStubId::KernelSetEventFlag: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEventFlag> evf;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->event_flags.find(arg0); it != sync->event_flags.end()) {
          evf = it->second;
        }
      }
      if (!evf) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      {
        std::lock_guard<std::mutex> lock(evf->mu);
        if (evf->deleted) {
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
        evf->pattern |= arg1;
      }
      evf->cv.notify_all();
      return kOrbisOk;
    }
    case HleStubId::KernelClearEventFlag: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEventFlag> evf;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->event_flags.find(arg0); it != sync->event_flags.end()) {
          evf = it->second;
        }
      }
      if (!evf) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::lock_guard<std::mutex> lock(evf->mu);
      if (evf->deleted) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      evf->pattern &= arg1;
      return kOrbisOk;
    }
    case HleStubId::KernelDeleteEventFlag: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEventFlag> evf;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->event_flags.find(arg0); it != sync->event_flags.end()) {
          evf = it->second;
          sync->event_flags.erase(it);
        }
      }
      if (!evf) {
        return kOrbisOk;
      }
      {
        std::lock_guard<std::mutex> lock(evf->mu);
        evf->deleted = true;
      }
      evf->cv.notify_all();
      return kOrbisOk;
    }
    case HleStubId::KernelDebugRaiseException:
      return kOrbisErrInvalidArg;
    case HleStubId::KernelGetDirectMemorySize:
      return 16LL * 1024LL * 1024LL * 1024LL;
    case HleStubId::KernelReserveVirtualRange:
    case HleStubId::KernelMapDirectMemory: {
      if (!host_pointers_valid || !arg0) return kSceKernelErrorEinval;
      std::uint64_t address;
      std::memcpy(&address, reinterpret_cast<const void*>(arg0), sizeof(address));
      bool ok;
      {
        auto* sync = ensure_sync_table(sync_table);
        std::lock_guard<std::mutex> lock(sync->vm_mu);
        if (stub_id == HleStubId::KernelReserveVirtualRange) {
          ok = vm.reserve(address, arg1, (arg2 & 0x10) != 0, arg3);
        } else {
          const auto* region = libkernel.allocation_at(arg4);
          ok = region && vm.map_direct(address, arg1, static_cast<unsigned>(arg2),
                  (arg3 & 0x10) != 0, arg5, region->phys_addr, region->size, arg4 - region->phys_addr);
        }
      }
      if (std::getenv("PS5_TRACE_MEMORY"))
        std::fprintf(stderr, "[memory] %s address=%#llx size=%#llx status=%d\n",
                     stub_id == HleStubId::KernelReserveVirtualRange ? "reserve" : "map direct",
                     address, arg1, ok);
      if (!ok) {
        static const bool kErrLogMem = (std::getenv("PS5_HLE_ERR_LOG") != nullptr && std::atoi(std::getenv("PS5_HLE_ERR_LOG")) != 0);
        static std::atomic<std::uint32_t> s_enomem_logs{0U};
        if (kErrLogMem && stub_id == HleStubId::KernelReserveVirtualRange && s_enomem_logs.fetch_add(1U, std::memory_order_relaxed) < 16U) {
          std::fprintf(stderr, "[hle-enomem] f%llu req_addr=%#llx size=%#llx flags=%#llx align=%#llx\n",
                       static_cast<unsigned long long>(video_out.flip_count()),
                       static_cast<unsigned long long>(address), static_cast<unsigned long long>(arg1),
                       static_cast<unsigned long long>(arg2), static_cast<unsigned long long>(arg3));
        }
        return static_cast<OrbisResult>(0x8002000cU);
      }
      std::memcpy(reinterpret_cast<void*>(arg0), &address, sizeof(address));
      return kOrbisOk;
    }
    case HleStubId::KernelBatchMap: {
      if (!host_pointers_valid || (arg1 > 0ULL && arg0 == 0ULL)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      struct SceKernelBatchMapEntry {
        std::uint64_t start;
        std::int64_t offset;
        std::uint64_t length;
        std::uint8_t protection;
        std::uint8_t type;
        std::uint16_t reserved;
        std::uint32_t operation;
      };
      static_assert(sizeof(SceKernelBatchMapEntry) == 32U);
      const int count = static_cast<int>(arg1);
      const auto* entries =
          reinterpret_cast<const SceKernelBatchMapEntry*>(static_cast<std::uintptr_t>(arg0));
      int completed = 0;
      auto* sync = ensure_sync_table(sync_table);
      std::lock_guard<std::mutex> lock(sync->vm_mu);
      for (int i = 0; i < count; ++i) {
        const auto& e = entries[i];
        if (std::getenv("PS5_TRACE_MEMORY") != nullptr) {
          std::fprintf(stderr,
                       "[memory] batch_map[%d/%d] op=%u start=%#llx off=%#llx len=%#llx prot=%#x\n",
                       i, count, e.operation, static_cast<unsigned long long>(e.start),
                       static_cast<unsigned long long>(e.offset),
                       static_cast<unsigned long long>(e.length), e.protection);
        }
        if (e.length != 0ULL && e.start >= 0x4000ULL) {
          std::uint64_t addr = e.start;
          const std::uint64_t sz = (e.length + 16383ULL) & ~16383ULL;
          if (e.operation == 0U) {  // MAP_DIRECT
            const auto* region = libkernel.allocation_at(static_cast<std::uint64_t>(e.offset));
            bool ok = false;
            if (region != nullptr) {
              ok = vm.map_direct(addr, sz, e.protection ? e.protection : 0x33U, true, 16384ULL,
                                 region->phys_addr, region->size,
                                 static_cast<std::uint64_t>(e.offset) - region->phys_addr);
            }
            if (!ok) {
              if (auto fresh = libkernel.allocate_direct_memory(sz, 16384ULL); fresh.has_value()) {
                addr = e.start;
                (void)vm.map_direct(addr, sz, e.protection ? e.protection : 0x33U, true, 16384ULL,
                                    fresh->phys_addr, fresh->size, 0ULL);
              }
            }
          } else if (e.operation == 3U) {  // MAP_FLEXIBLE
            if (auto fresh = libkernel.allocate_direct_memory(sz, 16384ULL); fresh.has_value()) {
              (void)vm.map_direct(addr, sz, e.protection ? e.protection : 0x33U, true, 16384ULL,
                                  fresh->phys_addr, fresh->size, 0ULL);
            }
          }
        }
        ++completed;
      }
      if (arg2 != 0ULL) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg2)), &completed,
                    sizeof(completed));
      }
      return kOrbisOk;
    }
    case HleStubId::KernelMapFlexibleMemory: {
      if (arg0 == 0ULL || arg1 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::uint64_t requested_va = 0ULL;
      if (guest_read_u64_hook != nullptr) {
        (void)guest_read_u64_hook(guest_mem_user_data, arg0, requested_va);
      } else if (host_pointers_valid) {
        std::memcpy(&requested_va, reinterpret_cast<const void*>(arg0), sizeof(requested_va));
      }
      std::uint64_t mapped_va = 0ULL;
      if (guest_map_mem_hook != nullptr) {
        if (!guest_map_mem_hook(guest_map_mem_user_data, requested_va, static_cast<std::size_t>(arg1), mapped_va)) {
          return static_cast<std::int64_t>(kOrbisErrOutOfMemory);
        }
      } else {
        auto* sync = ensure_sync_table(sync_table);
        std::lock_guard<std::mutex> lock(sync->vm_mu);
        auto region = libkernel.allocate_direct_memory(arg1, 16384ULL);
        if (!region.has_value()) {
          return static_cast<std::int64_t>(kOrbisErrOutOfMemory);
        }
        mapped_va = region->phys_addr;
      }
      if (std::getenv("PS5_TRACE_MEMORY"))
        std::fprintf(stderr, "[memory] map request=%#llx size=%#llx result=%#llx\n",
                     requested_va, arg1, mapped_va);
      if (guest_write_u64_hook != nullptr) {
        (void)guest_write_u64_hook(guest_mem_user_data, arg0, mapped_va);
      } else if (host_pointers_valid) {
        std::memcpy(reinterpret_cast<void*>(arg0), &mapped_va, sizeof(mapped_va));
      }
      return kOrbisOk;
    }
    case HleStubId::KernelQueryMemoryProtection: {
      const std::uint64_t page_start = arg0 & ~0x3FFFULL;
      const std::uint64_t page_end = page_start + 0x104000ULL;
      const std::int32_t prot = 0x33;
      if (host_pointers_valid) {
        if (arg1 != 0ULL) {
          std::memcpy(reinterpret_cast<void*>(arg1), &page_start, sizeof(page_start));
        }
        if (arg2 != 0ULL) {
          std::memcpy(reinterpret_cast<void*>(arg2), &page_end, sizeof(page_end));
        }
        if (arg3 != 0ULL) {
          std::memcpy(reinterpret_cast<void*>(arg3), &prot, sizeof(prot));
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelVirtualQuery: {
      struct GuestVirtualQueryInfo {
        std::uint64_t start = 0ULL;
        std::uint64_t end = 0ULL;
        std::uint64_t offset = 0ULL;
        std::int32_t protection = 0;
        std::int32_t memory_type = 0;
        std::uint8_t flags = 0U;
        char name[32]{};
        std::uint8_t gpu_mask_id = 0U;
        std::uint8_t reserved2 = 0U;
      };
      static_assert(sizeof(GuestVirtualQueryInfo) == 72U);

      constexpr std::uint64_t kFindNext = 1ULL;
      constexpr std::uint64_t kUserSpaceLimit = 0x800000000000ULL;
      constexpr std::uint64_t kFirstRejected = 0x800000004000ULL;
      if ((arg1 & ~kFindNext) != 0ULL || arg0 >= kFirstRejected || arg2 == 0ULL ||
          !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (arg0 >= kUserSpaceLimit) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x8002000dU));
      }

      const bool find_next = (arg1 & kFindNext) != 0ULL;
      mach_vm_address_t cursor = static_cast<mach_vm_address_t>(arg0);
      GuestVirtualQueryInfo out{};
      bool found = false;
      for (int probe = 0; probe < 1024; ++probe) {
        mach_vm_address_t region = cursor;
        mach_vm_size_t region_size = 0;
        vm_region_basic_info_data_64_t host{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        const kern_return_t kr = mach_vm_region(
            mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64,
            reinterpret_cast<vm_region_info_t>(&host), &count, &object);
        if (object != MACH_PORT_NULL) {
          mach_port_deallocate(mach_task_self(), object);
        }
        if (kr != KERN_SUCCESS || region_size == 0 || region >= kUserSpaceLimit) {
          break;
        }
        if (!find_next && region > cursor) {
          break;
        }
        if ((host.protection & VM_PROT_READ) == 0) {
          if (!find_next) {
            break;
          }
          if (region_size > kUserSpaceLimit - region) {
            break;
          }
          cursor = region + region_size;
          continue;
        }
        out.start = static_cast<std::uint64_t>(region);
        out.end = static_cast<std::uint64_t>(region + region_size);
        out.protection = 1 | ((host.protection & VM_PROT_WRITE) != 0 ? 2 : 0) |
                         ((host.protection & VM_PROT_EXECUTE) != 0 ? 4 : 0);
        bool is_direct = false;
        {
          auto* sync = ensure_sync_table(sync_table);
          std::lock_guard<std::mutex> lock(sync->vm_mu);
          is_direct = vm.is_direct_address(out.start);
        }
        out.flags = static_cast<std::uint8_t>((is_direct ? 0x02U : 0x01U) | 0x10U);
        found = true;
        break;
      }
      if (!found) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x8002000dU));
      }
      const std::size_t copy_bytes =
          std::min<std::size_t>(static_cast<std::size_t>(arg3), sizeof(out));
      if (copy_bytes > 0U) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg2)), &out, copy_bytes);
      }
      return kOrbisOk;
    }
    case HleStubId::LibcHeapGetTraceInfo: {
      if (arg0 != 0ULL && host_pointers_valid) {
        // SceLibcHeapTraceInfo (+0x00 size, +0x0C flags=0, +0x10 trace_ptr1, +0x18 trace_ptr2)
        static std::array<std::uint8_t, 64> kTraceBuf1{};
        static std::array<std::uint8_t, 64> kTraceBuf2{};
        std::uint32_t zero_flags = 0U;
        const std::uint64_t p1 = reinterpret_cast<std::uintptr_t>(kTraceBuf1.data());
        const std::uint64_t p2 = reinterpret_cast<std::uintptr_t>(kTraceBuf2.data());
        std::memcpy(reinterpret_cast<void*>(arg0 + 0x0CU), &zero_flags, sizeof(zero_flags));
        std::memcpy(reinterpret_cast<void*>(arg0 + 0x10ULL), &p1, sizeof(p1));
        std::memcpy(reinterpret_cast<void*>(arg0 + 0x18ULL), &p2, sizeof(p2));
      }
      return kOrbisOk;
    }
    case HleStubId::KernelSystemParamGetInt: {
      // gemini 32v (Claude Round 99 item 4): PS5 accessibility/screen-reader params (208/0xd0, 210/0xd2)
      // default OFF (0) on a stock PS5; set PS5_SYS_ACCESSIBILITY_ON=1 to force 1 for A/B.
      static const bool kForceAccOn = (std::getenv("PS5_SYS_ACCESSIBILITY_ON") != nullptr &&
                                       std::atoi(std::getenv("PS5_SYS_ACCESSIBILITY_ON")) != 0);
      const std::int32_t val = (!kForceAccOn && (arg0 == 208ULL || arg0 == 210ULL)) ? 0 : 1;
      if (arg1 != 0ULL && host_pointers_valid) {
        std::memcpy(reinterpret_cast<void*>(arg1), &val, sizeof(val));
      }
      static std::atomic<std::uint32_t> s_sp_logs{0U};
      if (s_sp_logs.fetch_add(1U, std::memory_order_relaxed) < 64U) {
        std::fprintf(stderr, "[sys-param] f%llu stub=KernelSystemParamGetInt param_id=%lld(%#llx) out_val=%d rc=0\n",
                     static_cast<unsigned long long>(video_out.flip_count()),
                     static_cast<long long>(arg0), static_cast<unsigned long long>(arg0), val);
      }
      return kOrbisOk;
    }
    case HleStubId::SystemServiceGetDisplaySafeAreaInfo: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (host_pointers_valid) {
        struct GuestDisplaySafeAreaInfo {
          float ratio = 1.0f;
          std::uint8_t reserved[128] = {};
        } info{};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &info,
                    sizeof(info));
      }
      return kOrbisOk;
    }
    case HleStubId::SystemServiceGetHdrToneMapLuminance: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (host_pointers_valid) {
        struct GuestHdrToneMapLuminance {
          float max_full_frame_tone_map_luminance = 203.0f;
          float max_tone_map_luminance = 203.0f;
          float min_tone_map_luminance = 0.0f;
        } lum{};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &lum, sizeof(lum));
      }
      return kOrbisOk;
    }
    case HleStubId::SystemServiceGetStatus: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (host_pointers_valid) {
        struct GuestSystemServiceStatus {
          std::int32_t event_num = 0;
          bool is_system_ui_overlaid = false;
          bool is_in_background_execution = false;
          bool is_vr_play_area_overlaid = false;
          std::uint8_t reserved[127] = {};
        } st{};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &st, sizeof(st));
      }
      return kOrbisOk;
    }
    case HleStubId::SystemServiceGetNoticeScreenSkipFlag: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      if (host_pointers_valid) {
        const bool flag = false;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &flag, sizeof(flag));
      }
      return kOrbisOk;
    }
    case HleStubId::KernelGettimeofday: {
      if (host_pointers_valid && arg0 != 0ULL) {
        struct timespec ts {};
        (void)clock_gettime(CLOCK_REALTIME, &ts);
        struct GuestTimeval {
          std::int64_t tv_sec;
          std::int64_t tv_usec;
        } tv{static_cast<std::int64_t>(ts.tv_sec), static_cast<std::int64_t>(ts.tv_nsec / 1000L)};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &tv, sizeof(tv));
      }
      return kOrbisOk;
    }
    case HleStubId::KernelUuidCreate: {
      if (arg0 != 0ULL && host_pointers_valid) {
        static std::atomic<std::uint64_t> s_uuid_seq{1ULL};
        std::uint64_t words[2] = {0x4D59505335454D55ULL, s_uuid_seq.fetch_add(1ULL, std::memory_order_relaxed)};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), words, sizeof(words));
      }
      return kOrbisOk;
    }
    case HleStubId::PlayGoOpen: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80B2000AU));
      }
      if (host_pointers_valid) {
        const std::int32_t handle = 1;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &handle, sizeof(handle));
      }
      return kOrbisOk;
    }
    case HleStubId::PlayGoGetLocus: {
      // scePlayGoGetLocus(handle, chunkIds, numberOfEntries, outLoci) -> all PLAYGO_LOCUS_LOCAL_FAST (3)
      if (arg3 != 0ULL && arg2 > 0ULL && host_pointers_valid) {
        const std::size_t count = std::min<std::size_t>(static_cast<std::size_t>(arg2), 4096U);
        std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), 3, count);
      }
      return kOrbisOk;
    }
    case HleStubId::PlayGoGetToDoList: {
      // scePlayGoGetToDoList(handle, outToDoList, numberOfEntries, outEntries) -> 0 pending
      if (arg3 != 0ULL && host_pointers_valid) {
        const std::uint32_t entries = 0U;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &entries, sizeof(entries));
      }
      return kOrbisOk;
    }
    case HleStubId::PlayGoGetProgress: {
      if (arg3 != 0ULL && host_pointers_valid) {
        const std::uint64_t progress[2] = {1ULL, 1ULL};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), progress, sizeof(progress));
      }
      return kOrbisOk;
    }
    case HleStubId::PlayGoGetEta: {
      if (arg3 != 0ULL && host_pointers_valid) {
        const std::int64_t eta = 0;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &eta, sizeof(eta));
      }
      return kOrbisOk;
    }
    case HleStubId::PlayGoGetChunkId: {
      if (host_pointers_valid) {
        if (arg1 != 0ULL && arg2 > 0ULL) {
          const std::uint16_t chunk0 = 0U;
          std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &chunk0, sizeof(chunk0));
        }
        if (arg3 != 0ULL) {
          const std::uint32_t count = 1U;
          std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &count, sizeof(count));
        }
      }
      return kOrbisOk;
    }
    case HleStubId::PlayGoGetLanguageMask: {
      if (arg1 != 0ULL && host_pointers_valid) {
        const std::uint64_t mask = ~0ULL;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &mask, sizeof(mask));
      }
      return kOrbisOk;
    }
    case HleStubId::PlayGoGetInstallSpeed: {
      if (arg1 != 0ULL && host_pointers_valid) {
        const std::int32_t speed = 2;  // FULL
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &speed, sizeof(speed));
      }
      return kOrbisOk;
    }
    case HleStubId::RtcGetCurrentClockLocalTime:
    case HleStubId::RtcGetCurrentClockUtc: {
      if (arg0 != 0ULL && host_pointers_valid) {
        struct timespec ts {};
        (void)clock_gettime(CLOCK_REALTIME, &ts);
        std::tm tm_val{};
        if (stub_id == HleStubId::RtcGetCurrentClockLocalTime) {
          (void)localtime_r(&ts.tv_sec, &tm_val);
        } else {
          (void)gmtime_r(&ts.tv_sec, &tm_val);
        }
        struct GuestRtcDateTime {
          std::uint16_t year;
          std::uint16_t month;
          std::uint16_t day;
          std::uint16_t hour;
          std::uint16_t minute;
          std::uint16_t second;
          std::uint32_t microsecond;
        } dt{
            static_cast<std::uint16_t>(tm_val.tm_year + 1900),
            static_cast<std::uint16_t>(tm_val.tm_mon + 1),
            static_cast<std::uint16_t>(tm_val.tm_mday),
            static_cast<std::uint16_t>(tm_val.tm_hour),
            static_cast<std::uint16_t>(tm_val.tm_min),
            static_cast<std::uint16_t>(tm_val.tm_sec),
            static_cast<std::uint32_t>(ts.tv_nsec / 1000L),
        };
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &dt, sizeof(dt));
      }
      return kOrbisOk;
    }
    case HleStubId::RtcGetCurrentTick: {
      if (arg0 != 0ULL && host_pointers_valid) {
        struct timespec ts {};
        (void)clock_gettime(CLOCK_REALTIME, &ts);
        constexpr std::uint64_t kUnixEpochTick = 719162ULL * 86400ULL * 1000000ULL;
        const std::uint64_t tick =
            kUnixEpochTick + static_cast<std::uint64_t>(ts.tv_sec) * 1000000ULL +
            static_cast<std::uint64_t>(ts.tv_nsec / 1000L);
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &tick, sizeof(tick));
      }
      return kOrbisOk;
    }
    case HleStubId::RtcGetDayOfWeek: {
      const int year = static_cast<int>(arg0);
      const int month = static_cast<int>(arg1);
      const int day = static_cast<int>(arg2);
      if (year < 1 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80B50003U));
      }
      static constexpr int kOffsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
      const int y = year - (month < 3 ? 1 : 0);
      return static_cast<std::int64_t>((y + y / 4 - y / 100 + y / 400 + kOffsets[month - 1] + day) % 7);
    }
    case HleStubId::RtcGetTickResolution:
      return 1000000LL;
    case HleStubId::UserServiceGetUserName: {
      if (arg1 != 0ULL && arg2 > 0ULL && host_pointers_valid) {
        static constexpr char kName[] = "Player1";
        const std::size_t n = std::min<std::size_t>(sizeof(kName), static_cast<std::size_t>(arg2));
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), kName, n);
        reinterpret_cast<char*>(static_cast<std::uintptr_t>(arg1))[n - 1U] = '\0';
      }
      return kOrbisOk;
    }
    case HleStubId::UserServiceGetGamePresets: {
      if (arg1 != 0ULL && host_pointers_valid) {
        // Preserve caller's this_size at +0, zero the 8 uint32_t preset fields at +8..+40.
        std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1 + 8ULL)), 0, 32U);
      }
      return kOrbisOk;
    }
    case HleStubId::UserServiceGetAccessibilitySetting: {
      // gemini 32v (Claude Round 102 item 1): stock PS5 accessibility defaults OFF (0);
      // set PS5_SYS_ACCESSIBILITY_ON=1 to force 1 for A/B.
      static const bool kForceAccOn = (std::getenv("PS5_SYS_ACCESSIBILITY_ON") != nullptr &&
                                       std::atoi(std::getenv("PS5_SYS_ACCESSIBILITY_ON")) != 0);
      const std::int32_t enabled = kForceAccOn ? 1 : 0;
      if (arg1 != 0ULL && host_pointers_valid) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &enabled, sizeof(enabled));
      }
      static std::atomic<std::uint32_t> s_acc_logs{0U};
      if (s_acc_logs.fetch_add(1U, std::memory_order_relaxed) < 64U) {
        std::fprintf(stderr, "[sys-param] f%llu stub=UserServiceGetAccessibilitySetting user=%#llx out_enabled=%d rc=0\n",
                     static_cast<unsigned long long>(video_out.flip_count()),
                     static_cast<unsigned long long>(arg0), enabled);
      }
      return kOrbisOk;
    }
    case HleStubId::NpEntitlementAccessGetSkuFlag: {
      if (arg0 != 0ULL && host_pointers_valid) {
        const std::uint32_t full = 3U;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &full, sizeof(full));
      }
      return kOrbisOk;
    }
    case HleStubId::NpEntitlementAccessGetAddcontList: {
      if (arg3 != 0ULL && host_pointers_valid) {
        const std::uint32_t hit_num = 0U;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &hit_num, sizeof(hit_num));
      }
      return kOrbisOk;
    }
    case HleStubId::NpReturnSignedOut:
      return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80550006U));
    case HleStubId::NpHasSignedUp: {
      if (arg1 != 0ULL && host_pointers_valid) {
        const bool signed_up = false;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &signed_up, sizeof(signed_up));
      }
      return kOrbisOk;
    }
    case HleStubId::NpGetAccountCountryA: {
      if (arg1 != 0ULL && host_pointers_valid) {
        static constexpr char kCountry[3] = {'u', 's', '\0'};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), kCountry, sizeof(kCountry));
      }
      return kOrbisOk;
    }
    case HleStubId::KernelOpen: {
      char path[1024];
      for (std::size_t i = 0; i < sizeof(path); ++i) {
        if (arg0 == 0 || arg0 > UINT64_MAX - i) return static_cast<OrbisResult>(0x8002000eU);
        if (guest_buffer_hook != nullptr) {
          const auto* ch = guest_buffer_hook(guest_mem_user_data, arg0 + i, 1);
          if (ch == nullptr) return static_cast<OrbisResult>(0x8002000eU);
          path[i] = static_cast<char>(*ch);
        } else {
          mach_vm_size_t copied = 0;
          if (!host_pointers_valid ||
              mach_vm_read_overwrite(mach_task_self(), arg0 + i, 1,
                                     reinterpret_cast<mach_vm_address_t>(&path[i]), &copied) != KERN_SUCCESS ||
              copied != 1) return static_cast<OrbisResult>(0x8002000eU);
        }
        if (path[i] == 0) {
          int fd = -1;
          int error = 0;
          {
            auto* sync = ensure_sync_table(sync_table);
            std::lock_guard<std::mutex> lock(sync->vm_mu);
            fd = app_files.open(path, static_cast<unsigned>(arg1));
            error = errno;
          }
          if (std::getenv("PS5_TRACE_FILES"))
            std::fprintf(stderr, "[app0] open %s -> %d\n", path, fd);
          return fd < 0 ? static_cast<OrbisResult>(0x80020000U | error) : fd;
        }
      }
      return static_cast<OrbisResult>(0x8002003fU); // ENAMETOOLONG
    }
    case HleStubId::KernelRead:
    case HleStubId::KernelPread:
    case HleStubId::KernelClose:
    case HleStubId::KernelLseek:
    case HleStubId::KernelFsync:
    case HleStubId::PosixClose:
    case HleStubId::PosixLseek:
    case HleStubId::PosixFsync: {
      int fd = -1;
      {
        auto* sync = ensure_sync_table(sync_table);
        std::lock_guard<std::mutex> lock(sync->vm_mu);
        fd = app_files.native_fd(arg0);
      }
      std::int64_t result = -1;
      if (fd >= 0) {
        if (stub_id == HleStubId::KernelRead || stub_id == HleStubId::KernelPread) {
          if (arg2 == 0) return 0;
          if (arg2 > SSIZE_MAX) return kSceKernelErrorEinval;
          void* buf = guest_buffer_hook ? guest_buffer_hook(guest_mem_user_data, arg1, arg2)
                                        : (host_pointers_valid ? reinterpret_cast<void*>(arg1) : nullptr);
          if (!buf) return static_cast<OrbisResult>(0x8002000eU);
          g_inflight_kernel_reads.fetch_add(1U, std::memory_order_relaxed);
          g_total_kernel_reads.fetch_add(1ULL, std::memory_order_relaxed);
          result = stub_id == HleStubId::KernelRead
                       ? ::read(fd, buf, arg2)
                       : ::pread(fd, buf, arg2, static_cast<off_t>(arg3));
          g_inflight_kernel_reads.fetch_sub(1U, std::memory_order_relaxed);
        } else if (stub_id == HleStubId::KernelLseek || stub_id == HleStubId::PosixLseek) {
          result = ::lseek(fd, static_cast<off_t>(arg1), static_cast<int>(arg2));
        } else if (stub_id == HleStubId::KernelClose || stub_id == HleStubId::PosixClose) {
          auto* sync = ensure_sync_table(sync_table);
          std::lock_guard<std::mutex> lock(sync->vm_mu);
          result = app_files.close(arg0);
        } else {
          result = 0; // All mounted files are read-only.
        }
      }
      if (trace_threads_on() && result < 0)
        std::fprintf(stderr, "[thr] file op %u fd=%llu native=%d failed errno=%d\n", static_cast<unsigned>(stub_id),
                     static_cast<unsigned long long>(arg0), fd, errno);
      if (result >= 0) return result;
      if (stub_id == HleStubId::PosixLseek || stub_id == HleStubId::PosixClose ||
          stub_id == HleStubId::PosixFsync) {
        guest_errno = errno;
        return -1;
      }
      return static_cast<OrbisResult>(0x80020000U | errno);
    }
    case HleStubId::PosixClockGettime: {
      if (arg1 == 0ULL || !host_pointers_valid) {
        guest_errno = EFAULT;
        return -1LL;
      }
      struct timespec ts {};
      const clockid_t host_clk = (arg0 == 0ULL) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
      if (clock_gettime(host_clk, &ts) != 0) {
        guest_errno = errno;
        return -1LL;
      }
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &ts, sizeof(ts));
      return kOrbisOk;
    }
    case HleStubId::KernelCreateEqueue: {
      if (arg0 == 0ULL || (guest_write_u64_hook == nullptr && !host_pointers_valid)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      auto eq = std::make_shared<HostEqueue>();
      std::uint64_t handle = 0ULL;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        handle = sync->next_equeue++;
        sync->equeues.emplace(handle, std::move(eq));
      }
      if (!write_guest_u64(host_pointers_valid, guest_write_u64_hook, guest_mem_user_data, arg0,
                           handle)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelDeleteEqueue: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEqueue> eq;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        const auto it = sync->equeues.find(arg0);
        if (it != sync->equeues.end()) {
          eq = std::move(it->second);
          sync->equeues.erase(it);
        }
      }
      if (eq) {
        std::lock_guard<std::mutex> qlock(eq->mu);
        eq->deleted = true;
        eq->cv.notify_all();
      }
      return kOrbisOk;
    }
    case HleStubId::KernelAddUserEvent: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEqueue> eq;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->equeues.find(arg0); it != sync->equeues.end()) {
          eq = it->second;
        }
      }
      if (!eq) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::lock_guard<std::mutex> qlock(eq->mu);
      eq->user_udata[arg1] = 0ULL;
      return kOrbisOk;
    }
    case HleStubId::KernelDeleteUserEvent: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEqueue> eq;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->equeues.find(arg0); it != sync->equeues.end()) {
          eq = it->second;
        }
      }
      if (eq) {
        std::lock_guard<std::mutex> qlock(eq->mu);
        eq->user_udata.erase(arg1);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelTriggerUserEvent: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEqueue> eq;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->equeues.find(arg0); it != sync->equeues.end()) {
          eq = it->second;
        }
      }
      if (!eq) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::lock_guard<std::mutex> qlock(eq->mu);
      eq->pending.push_back(GuestKernelEvent{
          .ident = arg1,
          .filter = kEvfiltUser,
          .flags = 0U,
          .fflags = 0U,
          .data = 0LL,
          .udata = arg2,
      });
      eq->cv.notify_all();
      return kOrbisOk;
    }
    case HleStubId::KernelAddAmprEvent: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEqueue> eq;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->equeues.find(arg0); it != sync->equeues.end()) {
          eq = it->second;
        }
      }
      if (!eq) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::lock_guard<std::mutex> qlock(eq->mu);
      eq->ampr_udata[arg1] = arg2;
      return kOrbisOk;
    }
    case HleStubId::KernelDeleteAmprEvent: {
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEqueue> eq;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->equeues.find(arg0); it != sync->equeues.end()) {
          eq = it->second;
        }
      }
      if (eq) {
        std::lock_guard<std::mutex> qlock(eq->mu);
        eq->ampr_udata.erase(arg1);
      }
      return kOrbisOk;
    }
    case HleStubId::KernelWaitEqueue: {
      const auto max_events = static_cast<std::int32_t>(arg2);
      if (max_events < 1 || arg1 == 0ULL || arg3 == 0ULL || !host_pointers_valid) {
        if (arg3 != 0ULL && host_pointers_valid) {
          const std::int32_t zero = 0;
          std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &zero,
                      sizeof(zero));
        }
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::shared_ptr<HostEqueue> eq;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        if (const auto it = sync->equeues.find(arg0); it != sync->equeues.end()) {
          eq = it->second;
        }
      }
      if (!eq) {
        const std::int32_t zero = 0;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &zero, sizeof(zero));
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      std::uint32_t timeout_us = 0U;
      const bool has_timeout = (arg4 != 0ULL);
      if (has_timeout) {
        std::memcpy(&timeout_us, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg4)),
                    sizeof(timeout_us));
      }
      std::unique_lock<std::mutex> qlock(eq->mu);
      if (eq->pending.empty() && !eq->deleted) {
        ScopedWaitTrack wt(sync, "equeue", arg0, timeout_us, 0ULL, has_timeout);
        if (has_timeout) {
          if (timeout_us > 0U) {
            (void)eq->cv.wait_for(qlock, std::chrono::microseconds(timeout_us),
                                  [&] { return !eq->pending.empty() || eq->deleted; });
          }
        } else {
          eq->cv.wait(qlock, [&] { return !eq->pending.empty() || eq->deleted; });
        }
      }
      static const bool kFlipDiagEq = (std::getenv("PS5_FLIP_DIAG") != nullptr && std::atoi(std::getenv("PS5_FLIP_DIAG")) != 0);
      const std::uint64_t fnow_eq = video_out.flip_count();
      if (eq->pending.empty()) {
        const std::int32_t zero = 0;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &zero, sizeof(zero));
        const auto rc_out = static_cast<std::int64_t>(static_cast<std::int32_t>(
            eq->deleted ? kSceKernelErrorEinval : kSceKernelErrEtimedout));
        if (kFlipDiagEq && fnow_eq >= 820ULL) {
          static std::atomic<std::uint32_t> s_eqw_to{0U};
          if (s_eqw_to.fetch_add(1U, std::memory_order_relaxed) < 24U) {
            std::fprintf(stderr, "[flip-eq-wait] f%llu eq=%#llx host=%p TIMEOUT rc=%#x timed=%d to_us=%u caller=%#llx\n",
                         static_cast<unsigned long long>(fnow_eq), static_cast<unsigned long long>(arg0),
                         static_cast<void*>(pthread_self()), static_cast<unsigned>(rc_out),
                         has_timeout ? 1 : 0, timeout_us, static_cast<unsigned long long>(diag_current_caller()));
          }
        }
        return rc_out;
      }
      const std::int32_t count =
          static_cast<std::int32_t>(std::min<std::size_t>(eq->pending.size(), max_events));
      auto* dst = reinterpret_cast<GuestKernelEvent*>(static_cast<std::uintptr_t>(arg1));
      for (std::int32_t i = 0; i < count; ++i) {
        dst[i] = eq->pending.front();
        eq->pending.pop_front();
      }
      if (kFlipDiagEq && fnow_eq >= 820ULL) {
        static std::atomic<std::uint32_t> s_eqw_ok{0U};
        if (s_eqw_ok.fetch_add(1U, std::memory_order_relaxed) < 32U) {
          std::fprintf(stderr, "[flip-eq-wait] f%llu eq=%#llx host=%p OK count=%d ev0_filter=%d ev0_data=%#llx ev0_udata=%#llx caller=%#llx\n",
                       static_cast<unsigned long long>(fnow_eq), static_cast<unsigned long long>(arg0),
                       static_cast<void*>(pthread_self()), count, static_cast<int>(dst[0].filter),
                       static_cast<unsigned long long>(dst[0].data), static_cast<unsigned long long>(dst[0].udata),
                       static_cast<unsigned long long>(diag_current_caller()));
        }
      }
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &count, sizeof(count));
      return kOrbisOk;
    }
    case HleStubId::KernelGetEventId: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestKernelEvent ev{};
      std::memcpy(&ev, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(ev));
      return static_cast<std::int64_t>(ev.ident);
    }
    case HleStubId::KernelGetEventData: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestKernelEvent ev{};
      std::memcpy(&ev, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(ev));
      return ev.data;
    }
    case HleStubId::KernelGetEventFflags: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestKernelEvent ev{};
      std::memcpy(&ev, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(ev));
      return static_cast<std::int64_t>(ev.fflags);
    }
    case HleStubId::KernelGetEventFilter: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestKernelEvent ev{};
      std::memcpy(&ev, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(ev));
      return static_cast<std::int64_t>(ev.filter);
    }
    case HleStubId::KernelGetEventError: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestKernelEvent ev{};
      std::memcpy(&ev, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(ev));
      return ev.fflags == 0U ? 0LL : static_cast<std::int64_t>(0x80020000U + ev.fflags);
    }
    case HleStubId::KernelGetEventUserData: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestKernelEvent ev{};
      std::memcpy(&ev, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(ev));
      return static_cast<std::int64_t>(ev.udata);
    }
    case HleStubId::AmprCommandBufferSetBuffer: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      GuestAmprCmdBuffer cb{};
      std::memcpy(&cb, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(cb));
      cb.base = arg1;
      cb.size = static_cast<std::uint32_t>(arg2);
      cb.offset = 0U;
      cb.num_commands = 0U;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &cb, sizeof(cb));
      auto* sync = ensure_sync_table(sync_table);
      std::lock_guard<std::mutex> lock(sync->mu);
      sync->ampr_queues[arg0].clear();
      if (arg1 != 0ULL) {
        sync->ampr_base_to_cb[arg1] = arg0;
      }
      return kOrbisOk;
    }
    case HleStubId::AmprCommandBufferReset: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      GuestAmprCmdBuffer cb{};
      std::memcpy(&cb, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(cb));
      cb.offset = 0U;
      cb.num_commands = 0U;
      cb.recording = 0U;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &cb, sizeof(cb));
      auto* sync = ensure_sync_table(sync_table);
      std::lock_guard<std::mutex> lock(sync->mu);
      sync->ampr_queues[arg0].clear();
      if (cb.base != 0ULL) {
        sync->ampr_base_to_cb[cb.base] = arg0;
      }
      return kOrbisOk;
    }
    case HleStubId::AmprCommandBufferGetSize: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestAmprCmdBuffer cb{};
      std::memcpy(&cb, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(cb));
      return static_cast<std::int64_t>(cb.size);
    }
    case HleStubId::AmprCommandBufferGetCurrentOffset: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestAmprCmdBuffer cb{};
      std::memcpy(&cb, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(cb));
      return static_cast<std::int64_t>(cb.offset);
    }
    case HleStubId::AmprCommandBufferGetNumCommands: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestAmprCmdBuffer cb{};
      std::memcpy(&cb, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(cb));
      return static_cast<std::int64_t>(cb.num_commands);
    }
    case HleStubId::AmprCommandBufferGetBufferBaseAddress: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return 0LL;
      }
      GuestAmprCmdBuffer cb{};
      std::memcpy(&cb, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(cb));
      return static_cast<std::int64_t>(cb.base);
    }
    case HleStubId::AmprCommandBufferWriteAddress:
    case HleStubId::AmprCommandBufferWriteKernelEventQueue:
    case HleStubId::AmprCommandBufferWaitOnAddress:
    case HleStubId::AmprAmmCommandBufferMap:
    case HleStubId::AmprAmmCommandBufferUnmap:
    case HleStubId::AmprAprCommandBufferReadFile: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      GuestAmprEncodedCmd cmd{};
      if (stub_id == HleStubId::AmprCommandBufferWriteAddress) {
        cmd.op = GuestAmprOp::WriteAddress;
        cmd.a0 = arg1;
        cmd.a1 = arg2;
        cmd.arg_u32 = static_cast<std::uint32_t>(arg3);
      } else if (stub_id == HleStubId::AmprCommandBufferWriteKernelEventQueue) {
        cmd.op = GuestAmprOp::WriteKernelEventQueue;
        cmd.a0 = arg1;
        cmd.a1 = arg2;
        cmd.a2 = arg3;
      } else if (stub_id == HleStubId::AmprCommandBufferWaitOnAddress) {
        cmd.op = GuestAmprOp::WaitOnAddress;
        cmd.a0 = arg1;
        cmd.a1 = arg2;
        cmd.arg_u32 = static_cast<std::uint32_t>(arg3);
      } else if (stub_id == HleStubId::AmprAmmCommandBufferMap) {
        cmd.op = GuestAmprOp::AmmMap;
        cmd.a0 = arg1;
        cmd.a1 = arg2;
        cmd.a2 = arg3;
        cmd.arg_u32 = static_cast<std::uint32_t>(arg4);
      } else if (stub_id == HleStubId::AmprAmmCommandBufferUnmap) {
        cmd.op = GuestAmprOp::AmmUnmap;
        cmd.a0 = arg1;
        cmd.a1 = arg2;
      } else {
        const std::uint64_t* active_stack_args =
            g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
        cmd.op = GuestAmprOp::ReadFile;
        cmd.arg_u32 = static_cast<std::uint32_t>(arg3);
        cmd.a0 = arg4;
        cmd.a1 = arg5;
        cmd.a2 = active_stack_args != nullptr ? active_stack_args[0] : 0ULL;
      }
      auto* sync = ensure_sync_table(sync_table);
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        sync->ampr_queues[arg0].push_back(cmd);
        GuestAmprCmdBuffer cb{};
        std::memcpy(&cb, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)),
                    sizeof(cb));
        if (cb.base != 0ULL) {
          sync->ampr_base_to_cb[cb.base] = arg0;
        }
        cb.num_commands += 1U;
        if (cb.size > cb.offset) {
          cb.offset = std::min<std::uint32_t>(cb.size, cb.offset + 40U);
        }
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &cb, sizeof(cb));
      }
      return kOrbisOk;
    }
    case HleStubId::AmprAmmSubmitCommandBuffer:
    case HleStubId::KernelAprSubmitCommandBuffer:
    case HleStubId::KernelAprSubmitCommandBufferAndGetId:
    case HleStubId::KernelAprSubmitCommandBufferAndGetResult: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::vector<GuestAmprEncodedCmd> cmds;
      {
        std::lock_guard<std::mutex> lock(sync->mu);
        auto it = sync->ampr_queues.find(arg0);
        if (it == sync->ampr_queues.end()) {
          if (const auto bit = sync->ampr_base_to_cb.find(arg0);
              bit != sync->ampr_base_to_cb.end()) {
            it = sync->ampr_queues.find(bit->second);
          }
        }
        if (it != sync->ampr_queues.end()) {
          cmds = std::move(it->second);
          it->second.clear();
        }
      }
      if (cmds.empty() && std::getenv("PS5_TRACE_MEMORY") != nullptr) {
        std::fprintf(stderr, "[memory] ampr submit EMPTY arg0=%#llx arg1=%#llx stub=%u\n",
                     static_cast<unsigned long long>(arg0),
                     static_cast<unsigned long long>(arg1),
                     static_cast<unsigned>(stub_id));
      }
      const bool is_amm = (stub_id == HleStubId::AmprAmmSubmitCommandBuffer);
      auto& wq = is_amm ? sync->amm_worker : sync->apr_worker;
      std::uint32_t submit_id = 1U;
      {
        std::lock_guard<std::mutex> slock(wq.submit_mu);
        bool queued = false;
        {
          std::lock_guard<std::mutex> qlock(wq.mu);
          submit_id = wq.next_id++;
          wq.outstanding.insert(submit_id);
          queued = wq.running || !wq.pending.empty();
        }
        auto enqueue_deferred = [&](std::size_t cursor) {
          std::lock_guard<std::mutex> qlock(wq.mu);
          if (!wq.started) {
            wq.started = true;
            HleRuntime* rt_ptr = this;
            wq.worker = std::thread([rt_ptr, sync, &wq]() {
              for (;;) {
                SyncTable::AmprWorkerQueue::Job job;
                {
                  std::unique_lock<std::mutex> lk(wq.mu);
                  wq.cv.wait(lk, [&]() { return wq.stop || !wq.pending.empty(); });
                  if (wq.stop && wq.pending.empty()) {
                    return;
                  }
                  job = std::move(wq.pending.front());
                  wq.pending.pop_front();
                  wq.running = true;
                }
                (void)execute_ampr_cmds(*rt_ptr, sync, job.cmds, job.cursor, false);
                {
                  std::lock_guard<std::mutex> lk(wq.mu);
                  wq.running = false;
                  wq.outstanding.erase(job.id);
                }
                wq.done_cv.notify_all();
              }
            });
          }
          wq.pending.push_back(SyncTable::AmprWorkerQueue::Job{
              .cmds = std::move(cmds),
              .cursor = cursor,
              .id = submit_id,
          });
          wq.cv.notify_one();
        };
        if (queued) {
          enqueue_deferred(0U);
        } else {
          const std::size_t done_idx = execute_ampr_cmds(*this, sync, cmds, 0U, true);
          if (done_idx < cmds.size()) {
            enqueue_deferred(done_idx);
          } else {
            std::lock_guard<std::mutex> qlock(wq.mu);
            wq.outstanding.erase(submit_id);
            wq.done_cv.notify_all();
          }
        }
      }
      if (stub_id == HleStubId::KernelAprSubmitCommandBufferAndGetId && arg2 >= 0x10000ULL) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg2)), &submit_id,
                    sizeof(submit_id));
      } else if (stub_id == HleStubId::KernelAprSubmitCommandBufferAndGetResult) {
        if (arg2 >= 0x10000ULL) {
          const std::uint32_t result_ok = 0U;
          std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg2)), &result_ok,
                      sizeof(result_ok));
        }
        if (arg3 >= 0x10000ULL) {
          std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg3)), &submit_id,
                      sizeof(submit_id));
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelAprResolveFilepathsToIds:
    case HleStubId::KernelAprResolveFilepathsToIdsAndFileSizes: {
      const std::uint32_t count = static_cast<std::uint32_t>(arg1);
      if (!host_pointers_valid || (count > 0U && (arg0 == 0ULL || arg2 == 0ULL))) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      const auto* paths =
          reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(arg0));
      auto* ids = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(arg2));
      const bool with_sizes = (stub_id == HleStubId::KernelAprResolveFilepathsToIdsAndFileSizes);
      auto* sizes = with_sizes
                        ? reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(arg3))
                        : nullptr;
      const std::uint64_t err_idx_va = with_sizes ? arg4 : arg3;
      std::lock_guard<std::mutex> lock(sync->vm_mu);
      for (std::uint32_t i = 0U; i < count; ++i) {
        const char* p = reinterpret_cast<const char*>(static_cast<std::uintptr_t>(paths[i]));
        if (p == nullptr) {
          if (err_idx_va != 0ULL) {
            std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(err_idx_va)), &i,
                        sizeof(i));
          }
          return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80020002U));
        }
        const std::string key(p);
        std::uint32_t apr_id = 0U;
        int fd = -1;
        if (const auto pit = sync->apr_path_to_id.find(key); pit != sync->apr_path_to_id.end()) {
          apr_id = pit->second;
          fd = sync->apr_id_to_fd[apr_id];
        } else {
          fd = app_files.open(p, 0U);
          if (fd < 0) {
            if (err_idx_va != 0ULL) {
              std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(err_idx_va)), &i,
                          sizeof(i));
            }
            return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80020002U));
          }
          apr_id = sync->next_apr_id++;
          sync->apr_path_to_id.emplace(key, apr_id);
          sync->apr_id_to_fd.emplace(apr_id, fd);
        }
        ids[i] = apr_id;
        if (sizes != nullptr) {
          const int nfd = app_files.native_fd(fd);
          const off_t cur = nfd >= 0 ? ::lseek(nfd, 0, SEEK_END) : 0;
          sizes[i] = cur > 0 ? static_cast<std::uint64_t>(cur) : 0ULL;
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelAprGetFileSize: {
      if (arg1 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::lock_guard<std::mutex> lock(sync->vm_mu);
      const auto it = sync->apr_id_to_fd.find(static_cast<std::uint32_t>(arg0));
      if (it == sync->apr_id_to_fd.end()) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80020002U));
      }
      const int nfd = app_files.native_fd(it->second);
      const off_t len = nfd >= 0 ? ::lseek(nfd, 0, SEEK_END) : 0;
      const std::uint64_t size = len > 0 ? static_cast<std::uint64_t>(len) : 0ULL;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &size, sizeof(size));
      return kOrbisOk;
    }
    case HleStubId::KernelAprWaitCommandBuffer: {
      auto* sync = ensure_sync_table(sync_table);
      const std::uint32_t id = static_cast<std::uint32_t>(arg0);
      std::unique_lock<std::mutex> lk(sync->apr_worker.mu);
      sync->apr_worker.done_cv.wait(lk, [&]() {
        return sync->shutting_down.load(std::memory_order_acquire) ||
               !sync->apr_worker.outstanding.contains(id);
      });
      return kOrbisOk;
    }
    case HleStubId::KernelReturnPositiveHandle: {
      static std::int64_t next_handle = 1;
      return next_handle++;
    }
    case HleStubId::AmprAmmGetVirtualAddressRanges: {
      if (arg0 == 0ULL || arg1 == 0ULL || arg2 == 0ULL || arg3 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const std::uint64_t destinations[] = {arg0, arg1, arg2, arg3};
      std::uint64_t ranges[4];
      if (!host_pointers_valid || !vm.amm_ranges(ranges))
        return static_cast<OrbisResult>(0x8002000cU);
      for (std::size_t i = 0; i < 4; ++i) {
        if (guest_write_u64_hook != nullptr) {
          if (!guest_write_u64_hook(guest_mem_user_data, destinations[i], ranges[i])) {
            return static_cast<std::int64_t>(kSceKernelErrorEinval);
          }
        } else if (host_pointers_valid) {
          std::memcpy(reinterpret_cast<void*>(destinations[i]), &ranges[i], sizeof(ranges[i]));
        } else {
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
      }
      return kOrbisOk;
    }
    case HleStubId::KernelAllocateDirectMemory:
    case HleStubId::AmprAmmGiveDirectMemory: {
      constexpr std::uint64_t kPageMask = 16384U - 1U;
      if (arg5 == 0 || (stub_id == HleStubId::AmprAmmGiveDirectMemory && arg4 > 1) || ((arg2 | arg3) & kPageMask) != 0 ||
          (guest_write_u64_hook == nullptr && !host_pointers_valid)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto region = [&]() {
        auto* sync = ensure_sync_table(sync_table);
        std::lock_guard<std::mutex> lock(sync->vm_mu);
        return libkernel.allocate_direct_memory(arg2, arg3, arg0, arg1);
      }();
      if (!region) {
        return static_cast<std::int64_t>(region.error() == HleError::InvalidArgument
                                            ? kSceKernelErrorEinval : kOrbisErrOutOfMemory);
      }
      if (guest_write_u64_hook != nullptr) {
        if (!guest_write_u64_hook(guest_mem_user_data, arg5, region->phys_addr)) {
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
      } else {
        std::memcpy(reinterpret_cast<void*>(arg5), &region->phys_addr, sizeof(region->phys_addr));
      }
      return kOrbisOk;
    }
    case HleStubId::VideoOutOpen: {
      auto res = video_out.open();
      if (!res.has_value()) {
        return std::unexpected(res.error());
      }
      return static_cast<std::int64_t>(*res);
    }
    case HleStubId::VideoOutRegisterBuffers:
    case HleStubId::VideoOutRegisterBuffers2: {
      std::uint32_t width = 1280U;
      std::uint32_t height = 720U;
      std::uint32_t pitch = 0U;
      std::uint32_t tiling = 0U;
      std::uint64_t pixfmt = 0ULL;
      const bool is_v2 = (stub_id == HleStubId::VideoOutRegisterBuffers2);
      const std::uint32_t start_idx =
          is_v2 ? static_cast<std::uint32_t>(arg2) : static_cast<std::uint32_t>(arg1);
      const std::uint32_t count =
          is_v2 ? ((arg4 > 0ULL && arg4 <= 16ULL) ? static_cast<std::uint32_t>(arg4) : 2U)
                : ((arg3 > 0ULL && arg3 <= 16ULL) ? static_cast<std::uint32_t>(arg3) : 2U);
      if (is_v2 && host_pointers_valid && arg5 != 0ULL) {
        struct GuestBufferAttribute2Read {
          std::uint32_t reserved0;
          std::uint32_t tiling_mode;
          std::uint32_t aspect_ratio;
          std::uint32_t width;
          std::uint32_t height;
          std::uint32_t pitch_in_pixel;
          std::uint64_t option;
          std::uint64_t pixel_format;
        } attr{};
        std::memcpy(&attr, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg5)),
                    sizeof(attr));
        if (attr.width > 0U && attr.width <= 7680U && attr.height > 0U && attr.height <= 4320U) {
          width = attr.width;
          height = attr.height;
          pitch = attr.pitch_in_pixel > 0U ? attr.pitch_in_pixel : attr.width;
          tiling = attr.tiling_mode;
          pixfmt = attr.pixel_format;
        }
      }
      const auto rc = video_out.register_buffers(
          static_cast<std::int32_t>(arg0), std::min<std::uint32_t>(16U, start_idx + count), width,
          height);
      if (rc == kOrbisOk && host_pointers_valid) {
        if (is_v2 && arg3 != 0ULL) {
          struct GuestVideoOutBuffers {
            std::uint64_t data;
            std::uint64_t metadata;
            std::uint64_t reserved[2];
          };
          const auto* bufs =
              reinterpret_cast<const GuestVideoOutBuffers*>(static_cast<std::uintptr_t>(arg3));
          for (std::uint32_t i = 0U; i < count && (start_idx + i) < 16U; ++i) {
            video_out.set_buffer_slot(
                start_idx + i, VideoOutBufferSlot{
                                   .addr = bufs[i].data,
                                   .metadata_addr = bufs[i].metadata,
                                   .width = width,
                                   .height = height,
                                   .pitch_in_pixel = pitch > 0U ? pitch : width,
                                   .tiling_mode = tiling,
                                   .pixel_format = pixfmt,
                                   .set_index = static_cast<std::uint32_t>(arg1),
                                   .registered = bufs[i].data != 0ULL,
                               });
          }
          static std::atomic<std::uint32_t> s_vo_reg2_logs{0U};
          if (std::getenv("PS5_TRACE_GPU") != nullptr ||
              s_vo_reg2_logs.fetch_add(1U, std::memory_order_relaxed) < 8U) {
            std::fprintf(
                stderr,
                "[r143-videoout] RegisterBuffers2 set=%u start=%u count=%u %ux%u pitch=%u fmt=%#llx tile=%u buf[0]=%#llx\n",
                static_cast<unsigned>(arg1), start_idx, count, width, height, pitch,
                static_cast<unsigned long long>(pixfmt), tiling,
                static_cast<unsigned long long>(count > 0U ? bufs[0].data : 0ULL));
          }
        } else if (!is_v2 && arg2 != 0ULL) {
          const auto* addrs =
              reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(arg2));
          for (std::uint32_t i = 0U; i < count && (start_idx + i) < 16U; ++i) {
            video_out.set_buffer_slot(
                start_idx + i, VideoOutBufferSlot{
                                   .addr = addrs[i],
                                   .metadata_addr = 0ULL,
                                   .width = width,
                                   .height = height,
                                   .pitch_in_pixel = width,
                                   .tiling_mode = tiling,
                                   .pixel_format = pixfmt,
                                   .registered = addrs[i] != 0ULL,
                               });
          }
        }
      }
      return rc;
    }
    case HleStubId::VideoOutSubmitFlip:
      return dispatch_flip_and_events(video_out, sync_table, libkernel, video_out_flip_hook,
                                      video_out_flip_user_data, static_cast<std::int32_t>(arg0),
                                      static_cast<std::uint32_t>(arg1),
                                      static_cast<std::int64_t>(arg3));
    case HleStubId::VideoOutIsFlipPending:
      if (!video_out.valid_handle(arg0)) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80290001U));
      }
      return 0LL;
    case HleStubId::VideoOutGetFlipStatus: {
      if (!video_out.valid_handle(arg0)) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80290001U));
      }
      if (arg1 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80290002U));
      }
      struct GuestFlipStatus {
        std::uint64_t count = 0ULL;
        std::uint64_t process_time = 0ULL;
        std::uint64_t reserved0 = 0ULL;
        std::int64_t flip_arg = 0;
        std::uint64_t reserved1 = 0ULL;
        std::uint64_t process_time_counter = 0ULL;
        std::int32_t gc_queue_num = 0;
        std::int32_t flip_pending_num = 0;
        std::int32_t current_buffer = 0;
        std::uint32_t reserved2 = 0U;
        std::uint64_t submit_process_time_counter = 0ULL;
        std::uint64_t reserved3[7]{};
      } st{};
      static_assert(sizeof(GuestFlipStatus) == 128U);
      auto* sync = ensure_sync_table(sync_table);
      const std::uint64_t t = sync->last_flip_time_us.load(std::memory_order_relaxed);
      const std::uint64_t now = t != 0ULL ? t : libkernel.get_process_time_us();
      st.count = video_out.flip_count();
      st.process_time = now;
      st.flip_arg = sync->last_flip_arg.load(std::memory_order_relaxed);
      st.process_time_counter = now;
      st.current_buffer = static_cast<std::int32_t>(video_out.active_buffer_index());
      st.submit_process_time_counter = now;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &st, sizeof(st));
      static const bool kFlipDiagSt = (std::getenv("PS5_FLIP_DIAG") != nullptr && std::atoi(std::getenv("PS5_FLIP_DIAG")) != 0);
      if (kFlipDiagSt && st.count >= 820ULL) {
        static std::atomic<std::uint32_t> s_fs_logs{0U};
        if (s_fs_logs.fetch_add(1U, std::memory_order_relaxed) < 24U) {
          std::fprintf(stderr, "[flip-status] f%llu host=%p count=%llu arg=%#llx cur_buf=%d pending=%d caller=%#llx\n",
                       static_cast<unsigned long long>(st.count), static_cast<void*>(pthread_self()),
                       static_cast<unsigned long long>(st.count), static_cast<unsigned long long>(st.flip_arg),
                       st.current_buffer, st.flip_pending_num, static_cast<unsigned long long>(diag_current_caller()));
        }
      }
      return kOrbisOk;
    }
    case HleStubId::VideoOutAddFlipEvent: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      auto* sync = ensure_sync_table(sync_table);
      std::lock_guard<std::mutex> lock(sync->mu);
      if (!sync->equeues.contains(arg0)) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      sync->flip_events.push_back(SyncTable::VideoOutFlipRegistration{
          .equeue = arg0,
          .handle = static_cast<std::int32_t>(arg1),
          .udata = arg2,
      });
      return kOrbisOk;
    }
    case HleStubId::VideoOutGetVblankStatus: {
      if (arg1 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80290002U));
      }
      auto* sync = ensure_sync_table(sync_table);
      struct GuestVblankStatus {
        std::uint64_t count;
        std::uint64_t process_time;
        std::uint64_t reserved;
        std::uint64_t process_time_counter;
        std::uint8_t flags;
        std::uint8_t phase;
        std::uint8_t pad[6];
      } st{};
      static_assert(sizeof(GuestVblankStatus) == 40U);
      const std::uint64_t us = libkernel.get_process_time_us();
      st.count = sync->vblank_count.fetch_add(1ULL, std::memory_order_relaxed);
      st.process_time = us;
      st.process_time_counter = us;
      st.flags = 0U;
      st.phase = 0U;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &st, sizeof(st));
      return kOrbisOk;
    }
    case HleStubId::VideoOutGetOutputStatus: {
      if (arg1 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80290002U));
      }
      static const bool kVideoOutSdr = [] {
        const char* e = std::getenv("PS5_VIDEO_OUT_SDR");
        return e != nullptr && std::atoi(e) != 0;
      }();
      struct GuestOutputStatus {
        std::uint32_t resolution = 2U;
        std::uint32_t dynamic_range = 1U;
        std::uint64_t refresh_rate = 0x10000ULL;
        std::uint64_t flags = 0ULL;
        std::uint64_t reserved[3] = {};
      } st{};
      if (kVideoOutSdr) st.dynamic_range = 0U;
      static std::atomic<std::uint32_t> s_vo_outst_logs{0U};
      if (s_vo_outst_logs.fetch_add(1U, std::memory_order_relaxed) < 4U) {
        std::fprintf(stderr, "[r143-videoout] GetOutputStatus res=%u dyn_range=%u rr=%#llx flags=%#llx sdr_sw=%d\n",
                     st.resolution, st.dynamic_range,
                     static_cast<unsigned long long>(st.refresh_rate),
                     static_cast<unsigned long long>(st.flags), kVideoOutSdr ? 1 : 0);
      }
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &st, sizeof(st));
      return kOrbisOk;
    }
    case HleStubId::VideoOutSetBufferAttribute2: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return kOrbisOk;
      }
      struct GuestBufferAttribute2 {
        std::uint32_t reserved0 = 0U;
        std::uint32_t tiling_mode = 0U;
        std::uint32_t aspect_ratio = 0U;
        std::uint32_t width = 0U;
        std::uint32_t height = 0U;
        std::uint32_t pitch_in_pixel = 0U;
        std::uint64_t option = 0ULL;
        std::uint64_t pixel_format = 0ULL;
        std::uint64_t dcc_cb_clear_color = 0ULL;
        std::uint32_t dcc_control = 0U;
        std::uint32_t pad0 = 0U;
        std::uint64_t reserved1[3] = {};
      } attr{};
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      attr.pixel_format = arg1;
      attr.tiling_mode = static_cast<std::uint32_t>(arg2);
      attr.width = static_cast<std::uint32_t>(arg3);
      attr.height = static_cast<std::uint32_t>(arg4);
      attr.option = arg5;
      attr.dcc_control =
          active_stack_args != nullptr ? static_cast<std::uint32_t>(active_stack_args[0]) : 0U;
      attr.dcc_cb_clear_color = active_stack_args != nullptr ? active_stack_args[1] : 0ULL;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &attr, sizeof(attr));
      return kOrbisOk;
    }
    case HleStubId::VideoOutSubmitChangeBufferAttribute2: {
      if (!video_out.valid_handle(arg0)) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80290001U));
      }
      if (arg2 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80290002U));
      }
      struct GuestBufferAttribute2Read {
        std::uint32_t reserved0;
        std::uint32_t tiling_mode;
        std::uint32_t aspect_ratio;
        std::uint32_t width;
        std::uint32_t height;
        std::uint32_t pitch_in_pixel;
        std::uint64_t option;
        std::uint64_t pixel_format;
      } attr{};
      std::memcpy(&attr, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg2)),
                  sizeof(attr));
      const auto set_idx = static_cast<std::uint32_t>(arg1);
      std::uint32_t updated_slots = 0U;
      if (attr.width > 0U && attr.width <= 7680U && attr.height > 0U && attr.height <= 4320U) {
        for (std::uint32_t i = 0U; i < 16U; ++i) {
          auto slot = video_out.buffer_slot(i);
          if (!slot.registered || slot.set_index != set_idx) {
            continue;
          }
          slot.width = attr.width;
          slot.height = attr.height;
          if (attr.pitch_in_pixel > 0U) {
            slot.pitch_in_pixel = attr.pitch_in_pixel;
          }
          slot.tiling_mode = attr.tiling_mode;
          if (attr.pixel_format != 0ULL) {
            slot.pixel_format = attr.pixel_format;
          }
          video_out.set_buffer_slot(i, slot);
          ++updated_slots;
        }
      }
      if (std::getenv("PS5_TRACE_GPU") != nullptr) {
        std::fprintf(
            stderr,
            "[gpu] VideoOutSubmitChangeBufferAttribute2 set=%u %ux%u pitch=%u fmt=%#llx tile=%u updated=%u\n",
            set_idx, attr.width, attr.height, attr.pitch_in_pixel,
            static_cast<unsigned long long>(attr.pixel_format), attr.tiling_mode, updated_slots);
      }
      return kOrbisOk;
    }
    case HleStubId::VideoOutIsOutputSupported: {
      static const bool kVideoOutSdr = [] {
        const char* e = std::getenv("PS5_VIDEO_OUT_SDR");
        return e != nullptr && std::atoi(e) != 0;
      }();
      const std::int64_t rc = kVideoOutSdr ? 0LL : 1LL;
      static std::atomic<std::uint32_t> s_vo_sup_logs{0U};
      if (s_vo_sup_logs.fetch_add(1U, std::memory_order_relaxed) < 8U) {
        std::fprintf(stderr, "[r143-videoout] IsOutputSupported handle=%lld opt=%#llx arg2=%#llx -> %lld (sdr_sw=%d)\n",
                     static_cast<long long>(arg0), static_cast<unsigned long long>(arg1),
                     static_cast<unsigned long long>(arg2), static_cast<long long>(rc),
                     kVideoOutSdr ? 1 : 0);
      }
      return rc;
    }
    case HleStubId::VideoOutInitializeOutputOptions: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80290002U));
      }
      std::array<std::uint32_t, 16> opts{};
      opts[0] = 0x00FF0000U;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), opts.data(),
                  sizeof(opts));
      return kOrbisOk;
    }
    case HleStubId::UserServiceInitialize:
    case HleStubId::UserServiceTerminate:
      return kOrbisOk;
    case HleStubId::UserServiceGetInitialUser: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const std::int32_t user_id = 0x10000000;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &user_id,
                  sizeof(user_id));
      return kOrbisOk;
    }
    case HleStubId::UserServiceGetLoginUserIdList: {
      if (arg0 == 0ULL || !host_pointers_valid) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const std::int32_t ids[4] = {0x10000000, -1, -1, -1};
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), ids, sizeof(ids));
      return kOrbisOk;
    }
    case HleStubId::UserServiceGetEvent: {
      static const bool kLoginEv = (std::getenv("PS5_USER_LOGIN_EVENT") != nullptr &&
                                    std::atoi(std::getenv("PS5_USER_LOGIN_EVENT")) != 0);
      static std::atomic<bool> s_login_sent{false};
      if (kLoginEv && arg0 != 0ULL && host_pointers_valid && !s_login_sent.exchange(true, std::memory_order_acq_rel)) {
        struct SceUserServiceEvent { std::int32_t event_type; std::int32_t user_id; } ev{0, 1};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &ev, sizeof(ev));
        std::fprintf(stderr, "[user-login] delivered synthetic LOGIN event (user_id=1)\n");
        return kOrbisOk;
      }
      return static_cast<std::int64_t>(static_cast<std::int32_t>(0x80960007U));
    }
    case HleStubId::SaveDataAsyncPrepare2mfS: {
      std::int32_t user = 0;
      if (arg0 != 0ULL && host_pointers_valid) std::memcpy(&user, reinterpret_cast<const void*>(arg0), 4);
      g_savedata_event_user.store(user);
      g_savedata_pending_type5.fetch_add(1);
      std::fprintf(stderr, "[savedata] 2mfS(param=%#llx user=%#x) -> 0, queued event type 5\n",
                   static_cast<unsigned long long>(arg0), static_cast<unsigned>(user));
      return kOrbisOk;
    }
    case HleStubId::SaveDataMount3: {
      bool ok = false;
      {
        auto* sync = ensure_sync_table(sync_table);
        std::lock_guard<std::mutex> lock(sync->vm_mu);
        ok = app_files.ensure_savedata();
      }
      if (arg1 != 0ULL && host_pointers_valid) {
        char mp[16] = "/savedata0";
        std::memcpy(reinterpret_cast<void*>(arg1), mp, sizeof(mp));
      }
      std::fprintf(stderr, "[savedata] Mount3(param=%#llx result=%#llx) -> /savedata0 host_ok=%d\n",
                   static_cast<unsigned long long>(arg0), static_cast<unsigned long long>(arg1), ok ? 1 : 0);
      return kOrbisOk;
    }
    case HleStubId::KernelWrite: {
      if (arg0 < 3ULL) return static_cast<std::int64_t>(arg2);  // stdio: swallow like the old stub
      int fd = -1;
      {
        auto* sync = ensure_sync_table(sync_table);
        std::lock_guard<std::mutex> lock(sync->vm_mu);
        fd = app_files.native_fd(arg0);
      }
      if (fd < 0) return static_cast<OrbisResult>(0x80020009U);  // EBADF
      if (arg2 == 0) return 0;
      if (arg2 > SSIZE_MAX) return kSceKernelErrorEinval;
      const void* buf = guest_buffer_hook ? guest_buffer_hook(guest_mem_user_data, arg1, arg2)
                                          : (host_pointers_valid ? reinterpret_cast<const void*>(arg1) : nullptr);
      if (!buf) return static_cast<OrbisResult>(0x8002000eU);
      const auto n = ::write(fd, buf, arg2);
      if (n < 0) return static_cast<OrbisResult>(0x80020000U | errno);
      return static_cast<std::int64_t>(n);
    }
    case HleStubId::SaveDataGetEventResult: {
      static std::atomic<std::uint32_t> s_logs{0U};
      int pending = g_savedata_pending_type5.load();
      while (pending > 0 && !g_savedata_pending_type5.compare_exchange_weak(pending, pending - 1)) {}
      if (pending <= 0) return static_cast<OrbisResult>(0x809F0018U);  // no event yet
      if (arg1 != 0ULL && host_pointers_valid) {
        std::uint8_t ev[0x68] = {};
        const std::uint32_t type = 5U;
        const std::int32_t err = 0;
        const std::int32_t user = g_savedata_event_user.load();
        std::memcpy(ev + 0, &type, 4);
        std::memcpy(ev + 4, &err, 4);
        std::memcpy(ev + 8, &user, 4);
        std::memcpy(reinterpret_cast<void*>(arg1), ev, sizeof(ev));
      }
      if (s_logs.fetch_add(1U) < 16U)
        std::fprintf(stderr, "[savedata] GetEventResult -> type 5 err 0\n");
      return kOrbisOk;
    }
    case HleStubId::SaveDataDirNameSearch: {
      if (arg1 != 0ULL && host_pointers_valid) {
        const std::uint32_t hit_num = 0U;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &hit_num,
                    sizeof(hit_num));
      }
      return kOrbisOk;
    }
    case HleStubId::PadInit:
      return pad.init();
    case HleStubId::PadOpen: {
      auto res = pad.open(static_cast<std::int32_t>(arg0));
      if (!res.has_value()) {
        return std::unexpected(res.error());
      }
      return static_cast<std::int64_t>(*res);
    }
    case HleStubId::PadReadState:
    case HleStubId::PadRead: {
      auto res = pad.read_state(static_cast<std::int32_t>(arg0));
      // grokie iter17: PS5_PAD_AUTOPRESS=mask[,start_ms[,period_ms[,hold_ms]]] injects a
      // synthetic button press (e.g. 0x4000 = Cross, 0x8 = Options) on a wall-clock schedule.
      static const struct PadAuto { std::uint32_t mask, start, period, hold; } s_pad_auto = [] {
        PadAuto a{0U, 60000U, 8000U, 2000U};
        if (const char* v = std::getenv("PS5_PAD_AUTOPRESS"); v != nullptr && v[0] != '\0') {
          long m = 0;
          unsigned long st = a.start, pe = a.period, ho = a.hold;
          (void)std::sscanf(v, "%li,%lu,%lu,%lu", &m, &st, &pe, &ho);
          a = PadAuto{static_cast<std::uint32_t>(m), static_cast<std::uint32_t>(st),
                      static_cast<std::uint32_t>(pe == 0 ? 1 : pe), static_cast<std::uint32_t>(ho)};
          std::fprintf(stderr, "[pad-auto] mask=%#x start=%ums period=%ums hold=%ums\n", a.mask, a.start,
                       a.period, a.hold);
        }
        return a;
      }();
      std::uint32_t auto_buttons = 0U;
      if (s_pad_auto.mask != 0U) {
        static const auto t0 = std::chrono::steady_clock::now();
        const auto ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count());
        if (ms >= s_pad_auto.start && ((ms - s_pad_auto.start) % s_pad_auto.period) < s_pad_auto.hold) {
          auto_buttons = s_pad_auto.mask;
        }
        static std::atomic<std::uint32_t> s_pad_logs{0U};
        static std::atomic<std::uint32_t> s_pad_last{0U};
        if (auto_buttons != 0U && g_pad_first_press_ms.load(std::memory_order_relaxed) == 0ULL) {
          const auto now_ep_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch()).count());
          std::uint64_t z = 0ULL;
          (void)g_pad_first_press_ms.compare_exchange_strong(z, now_ep_ms, std::memory_order_relaxed);
        }
        if (s_pad_last.exchange(auto_buttons) != auto_buttons && s_pad_logs.fetch_add(1U) < 40U) {
          std::fprintf(stderr, "[pad-auto] t=%llums buttons=%#x (stub=%d handle=%lld)\n",
                       static_cast<unsigned long long>(ms), auto_buttons, static_cast<int>(stub_id),
                       static_cast<long long>(arg0));
        }
      }
      const std::uint32_t kbd_buttons = g_kbd_pad.buttons.load(std::memory_order_relaxed);
      const std::uint32_t buttons = (res.has_value() ? res->buttons : 0U) | auto_buttons | kbd_buttons;
      if (arg1 != 0ULL && host_pointers_valid) {
        struct GuestPadData {
          std::uint32_t buttons;
          std::uint8_t left_stick_x;
          std::uint8_t left_stick_y;
          std::uint8_t right_stick_x;
          std::uint8_t right_stick_y;
          std::uint8_t l2;
          std::uint8_t r2;
          std::uint8_t padding[2];
          float orientation_x;
          float orientation_y;
          float orientation_z;
          float orientation_w;
          float acceleration_x;
          float acceleration_y;
          float acceleration_z;
          float angular_velocity_x;
          float angular_velocity_y;
          float angular_velocity_z;
          std::uint8_t touch_num;
          std::uint8_t touch_reserve[3];
          std::uint32_t touch_reserve1;
          std::uint16_t touch0_x;
          std::uint16_t touch0_y;
          std::uint8_t touch0_id;
          std::uint8_t touch0_reserve[3];
          std::uint16_t touch1_x;
          std::uint16_t touch1_y;
          std::uint8_t touch1_id;
          std::uint8_t touch1_reserve[3];
          bool connected;
          std::uint64_t timestamp;
          std::uint32_t ext_unit_id;
          std::uint8_t ext_reserve;
          std::uint8_t ext_data_len;
          std::uint8_t ext_data[10];
          std::uint8_t connected_count;
          std::uint8_t reserve[2];
          std::uint8_t device_unique_len;
          std::uint8_t device_unique[12];
        };
        GuestPadData data{};
        data.buttons = buttons;
        data.left_stick_x = g_kbd_pad.lx.load(std::memory_order_relaxed);
        data.left_stick_y = g_kbd_pad.ly.load(std::memory_order_relaxed);
        data.right_stick_x = 0x80U;
        data.right_stick_y = 0x80U;
        data.l2 = g_kbd_pad.l2.load(std::memory_order_relaxed);
        data.r2 = g_kbd_pad.r2.load(std::memory_order_relaxed);
        data.orientation_w = 1.0f;
        data.connected = true;
        data.timestamp = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        data.connected_count = 1U;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &data, sizeof(data));
        return (stub_id == HleStubId::PadRead) ? 1LL : static_cast<std::int64_t>(kOrbisOk);
      }
      if (!res.has_value()) {
        return std::unexpected(res.error());
      }
      return static_cast<std::int64_t>(res->buttons);
    }
    case HleStubId::PadGetControllerInformation: {
      if (arg1 != 0ULL && host_pointers_valid) {
        struct GuestPadControllerInfo {
          float pixel_density;
          std::uint16_t touch_res_x;
          std::uint16_t touch_res_y;
          std::uint8_t dead_zone_left;
          std::uint8_t dead_zone_right;
          std::uint8_t connection_type;
          std::uint8_t connected_count;
          bool connected;
          std::uint8_t pad_bytes[3];
          std::int32_t device_class;
          std::uint8_t reserve[8];
        };
        GuestPadControllerInfo info{};
        info.pixel_density = 44.86f;
        info.touch_res_x = 1920U;
        info.touch_res_y = 1080U;
        info.dead_zone_left = 13U;
        info.dead_zone_right = 13U;
        info.connection_type = 0U;
        info.connected_count = 1U;
        info.connected = true;
        info.device_class = 0;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &info, sizeof(info));
      }
      return kOrbisOk;
    }
    case HleStubId::PadGetHandle: {
      auto res = pad.open(static_cast<std::int32_t>(arg0));
      return res.has_value() ? static_cast<std::int64_t>(*res) : 1LL;
    }
    case HleStubId::AudioOutInit:
      return audio_out.init();
    case HleStubId::AudioOutOpen: {
      auto res = audio_out.open();
      if (!res.has_value()) {
        return std::unexpected(res.error());
      }
      return static_cast<std::int64_t>(*res);
    }
    case HleStubId::AudioOutOutput:
      return audio_out.output(static_cast<std::int32_t>(arg0),
                              static_cast<std::uint32_t>(arg1));
    case HleStubId::AudioOut2ContextQueryMemory:
    case HleStubId::AudioOut2ContextCreate:
    case HleStubId::AudioOut2ContextDestroy:
    case HleStubId::AudioOut2ContextResetParam:
    case HleStubId::AudioOut2ContextGetQueueLevel:
    case HleStubId::AudioOut2ContextAdvance:
    case HleStubId::AudioOut2ContextPush:
    case HleStubId::AudioOut2PortCreate:
    case HleStubId::AudioOut2PortDestroy:
    case HleStubId::AudioOut2PortGetState:
    case HleStubId::AudioOut2PortSetAttributes:
    case HleStubId::AudioOut2Terminate:
      if (!audio_out2) return kOrbisErrNotInitialized;
      {
        // grokie iter23: PS5_TRACE_AUDIOOUT2=<n> logs the first n AudioOut2 calls (+ all failures
        // up to n) with args/rc; guest-side boot abort "Audio device initialization failed!".
        static const long s_trace_a2 = [] {
          const char* v = std::getenv("PS5_TRACE_AUDIOOUT2");
          return v != nullptr ? std::strtol(v, nullptr, 0) : 0L;
        }();
        const std::int64_t a2rc = audio_out2->invoke(*this, stub_id, arg0, arg1, arg2, arg3);
        if (s_trace_a2 > 0) {
          static std::atomic<long> s_a2_logs{0};
          if (s_a2_logs.fetch_add(1) < s_trace_a2 ||
              (a2rc != 0 && s_a2_logs.load() < 4 * s_trace_a2)) {
            std::uint32_t pw[16] = {};
            if (host_pointers_valid && arg0 > 0x10000ULL &&
                (stub_id == HleStubId::AudioOut2ContextCreate || stub_id == HleStubId::AudioOut2ContextQueryMemory ||
                 stub_id == HleStubId::AudioOut2ContextResetParam)) {
              std::memcpy(pw, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)), sizeof(pw));
            } else if (host_pointers_valid && arg1 > 0x10000ULL && stub_id == HleStubId::AudioOut2PortCreate) {
              std::memcpy(pw, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg1)), sizeof(pw));
            }
            std::fprintf(stderr, "[audioout2] id=%u a0=%#llx a1=%#llx a2=%#llx a3=%#llx rc=%#llx p=%08x %08x %08x %08x %08x %08x %08x %08x\n",
                         static_cast<unsigned>(stub_id), (unsigned long long)arg0, (unsigned long long)arg1,
                         (unsigned long long)arg2, (unsigned long long)arg3, (unsigned long long)a2rc,
                         pw[0], pw[1], pw[2], pw[3], pw[4], pw[5], pw[6], pw[7]);
          }
        }
        return a2rc;
      }
    case HleStubId::AudioOut2UserCreate: {
      if (arg1 != 0ULL && host_pointers_valid) {
        static std::atomic<std::uint64_t> s_next_user{1ULL};
        const std::uint64_t handle = s_next_user.fetch_add(1ULL, std::memory_order_relaxed);
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)), &handle, sizeof(handle));
      }
      return kOrbisOk;
    }
    case HleStubId::AudioOut2GetSpeakerInfo: {
      if (arg0 != 0ULL && host_pointers_valid) {
        struct GuestSpeakerAngle {
          std::int16_t azimuth;
          std::int16_t elevation;
        };
        struct GuestAudioOut2SpeakerInfo {
          std::uint8_t type = 0U;  // TV
          std::uint8_t pad1 = 0U;
          std::int16_t pad2 = 0;
          std::uint32_t available_bits = 0x3U;  // FL + FR
          std::uint32_t flags = 0U;
          std::uint32_t pad3 = 0U;
          GuestSpeakerAngle speaker_angle[16];
        } info{};
        for (auto& a : info.speaker_angle) {
          a = {-360, -360};
        }
        info.speaker_angle[0] = {30, 0};
        info.speaker_angle[1] = {-30, 0};
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &info, sizeof(info));
      }
      return kOrbisOk;
    }
    case HleStubId::GnmSubmitCommandBuffers:
      if (gnm_submit_hook == nullptr) {
        return kOrbisErrNotInitialized;
      }
      return gnm_submit_hook(gnm_submit_user_data, arg0, static_cast<std::uint32_t>(arg1));
    case HleStubId::SysmoduleLoadModule:
      if (std::getenv("PS5_TRACE_MODLOAD"))
        std::fprintf(stderr, "[modload] sceSysmoduleLoadModule id=%#llx\n", static_cast<unsigned long long>(arg0));
      return sysmodule.load_module(static_cast<std::uint16_t>(arg0));
    case HleStubId::AgcGetRegisterDefaults:
      return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(
          get_agc_register_defaults(13U, false, false)));
    case HleStubId::AgcGetRegisterDefaultsInternal:
      return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(
          get_agc_register_defaults(0U, true, true)));
    case HleStubId::AgcGetRegisterDefaults2:
      return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(
          get_agc_register_defaults(static_cast<std::uint32_t>(arg0), false, true)));
    case HleStubId::AgcGetRegisterDefaults2Internal:
      return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(
          get_agc_register_defaults(static_cast<std::uint32_t>(arg0), true, true)));
    case HleStubId::AgcGetIsTrinityMode: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const std::uint8_t zero = 0U;
      if (guest_buffer_hook != nullptr) {
        auto* dst = guest_buffer_hook(guest_mem_user_data, arg0, 1U);
        if (dst == nullptr) {
          return static_cast<std::int64_t>(kSceKernelErrorEinval);
        }
        *dst = zero;
      } else if (host_pointers_valid) {
        std::memcpy(reinterpret_cast<void*>(arg0), &zero, 1U);
      } else {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      return kOrbisOk;
    }
    case HleStubId::AgcCreateShader:
      return host_pointers_valid ? agc_create_shader(arg0, arg1, arg2)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcGetDataPacketPayloadAddress:
      return host_pointers_valid
                 ? agc_get_data_packet_payload_address(arg0, arg1, static_cast<std::int32_t>(arg2))
                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcCbSetShRegisterRangeDirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_cb_set_register_range_direct(
                       arg0, 0x76U, static_cast<std::uint32_t>(arg1), arg2,
                       static_cast<std::uint32_t>(arg3)))
                 : 0LL;
    case HleStubId::AgcCbSetUcRegisterRangeDirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_cb_set_register_range_direct(
                       arg0, 0x79U, static_cast<std::uint32_t>(arg1), arg2,
                       static_cast<std::uint32_t>(arg3)))
                 : 0LL;
    case HleStubId::AgcGetFusedShaderSize:
      return host_pointers_valid ? agc_get_fused_shader_size(arg0, arg1, arg2)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcFuseShaderHalves:
      return host_pointers_valid ? agc_fuse_shader_halves(arg0, arg1, arg2, arg3)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcCreateInterpolantMapping10000:
      return host_pointers_valid ? agc_create_interpolant_mapping(arg0, arg1, arg2, true, true)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcCreateInterpolantMapping0100:
      return host_pointers_valid ? agc_create_interpolant_mapping(arg0, arg1, arg2, false, true)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcUpdateInterpolantMapping10000:
      return host_pointers_valid ? agc_create_interpolant_mapping(arg0, arg1, arg2, true, false)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcUpdateInterpolantMapping0100:
      return host_pointers_valid ? agc_create_interpolant_mapping(arg0, arg1, arg2, false, false)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcCreatePrimState:
      return host_pointers_valid
                 ? agc_create_prim_state(arg0, arg1, arg2, arg3, static_cast<std::uint32_t>(arg4))
                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcUpdatePrimState:
      return host_pointers_valid
                 ? agc_update_prim_state(arg0, arg1, static_cast<std::uint32_t>(arg2))
                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcDcbSetShRegistersIndirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_cb_set_indirect_registers(
                       arg0, 0x63U, arg1, static_cast<std::uint32_t>(arg2)))
                 : 0LL;
    case HleStubId::AgcDcbSetCxRegistersIndirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_cb_set_indirect_registers(
                       arg0, 0x9FU, arg1, static_cast<std::uint32_t>(arg2)))
                 : 0LL;
    case HleStubId::AgcDcbSetUcRegistersIndirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_cb_set_indirect_registers(
                       arg0, 0x64U, arg1, static_cast<std::uint32_t>(arg2)))
                 : 0LL;
    case HleStubId::AgcPatchIndirectAddress:
      return host_pointers_valid ? agc_patch_indirect_registers_addr(arg0, arg1)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcPatchIndirectAddRegisters:
      return host_pointers_valid
                 ? agc_patch_indirect_registers_count(arg0, static_cast<std::uint32_t>(arg1), true)
                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcPatchIndirectSetNumRegisters:
      return host_pointers_valid
                 ? agc_patch_indirect_registers_count(arg0, static_cast<std::uint32_t>(arg1), false)
                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcCbAllocNop0:
      return host_pointers_valid ? static_cast<std::int64_t>(agc_cb_alloc_nop(arg0, 0U)) : 0LL;
    case HleStubId::AgcCbAllocNop2:
      return host_pointers_valid ? static_cast<std::int64_t>(agc_cb_alloc_nop(arg0, 2U)) : 0LL;
    case HleStubId::AgcCbAllocNop8:
      return host_pointers_valid ? static_cast<std::int64_t>(agc_cb_alloc_nop(arg0, 8U)) : 0LL;
    case HleStubId::AgcCbDispatch:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_cb_dispatch(
                       arg0, static_cast<std::uint32_t>(arg1), static_cast<std::uint32_t>(arg2),
                       static_cast<std::uint32_t>(arg3), static_cast<std::uint32_t>(arg4)))
                 : 0LL;
    case HleStubId::AgcCbReleaseMem: {
      if (!host_pointers_valid) {
        return 0LL;
      }
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      const std::uint8_t data_select =
          active_stack_args != nullptr ? static_cast<std::uint8_t>(active_stack_args[0] & 0xFFU) : 0U;
      const std::uint64_t data = active_stack_args != nullptr ? active_stack_args[1] : 0ULL;
      return static_cast<std::int64_t>(agc_cb_release_mem(
          arg0, static_cast<std::uint8_t>(arg1), static_cast<std::uint16_t>(arg2),
          static_cast<std::uint8_t>(arg3), static_cast<std::uint8_t>(arg4), arg5, data_select,
          data));
    }
    case HleStubId::AgcDcbWriteData:
    case HleStubId::AgcAcbWriteData: {
      if (!host_pointers_valid) {
        return 0LL;
      }
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      const std::uint8_t increment =
          active_stack_args != nullptr ? static_cast<std::uint8_t>(active_stack_args[0] & 0xFFU) : 0U;
      const std::uint8_t write_confirm =
          active_stack_args != nullptr ? static_cast<std::uint8_t>(active_stack_args[1] & 0xFFU) : 0U;
      if (stub_id == HleStubId::AgcAcbWriteData) {
        return static_cast<std::int64_t>(agc_acb_write_data(
            arg0, static_cast<std::uint8_t>(arg1), static_cast<std::uint8_t>(arg2), arg3, arg4,
            static_cast<std::uint32_t>(arg5), increment, write_confirm));
      }
      return static_cast<std::int64_t>(agc_dcb_write_data(
          arg0, static_cast<std::uint8_t>(arg1), static_cast<std::uint8_t>(arg2), arg3, arg4,
          static_cast<std::uint32_t>(arg5), increment, write_confirm));
    }
    case HleStubId::AgcDcbEventWrite:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(
                       agc_dcb_event_write(arg0, static_cast<std::uint8_t>(arg1), arg2))
                 : 0LL;
    case HleStubId::AgcAcbEventWrite:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(
                       agc_acb_event_write(arg0, static_cast<std::uint8_t>(arg1), arg2))
                 : 0LL;
    case HleStubId::AgcQueueEopPatchAddress:
      return host_pointers_valid ? agc_queue_eop_patch_address(arg0, arg1)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcWriteDataPatchAddress:
      return host_pointers_valid ? agc_write_data_patch_address(arg0, arg1)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcDcbWaitRegMem: {
      if (!host_pointers_valid) {
        return 0LL;
      }
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      const std::uint64_t ref = active_stack_args != nullptr ? active_stack_args[0] : 0ULL;
      const std::uint64_t mask = active_stack_args != nullptr ? active_stack_args[1] : ~0ULL;
      const std::uint32_t poll =
          active_stack_args != nullptr ? static_cast<std::uint32_t>(active_stack_args[2]) : 0x40U;
      return static_cast<std::int64_t>(agc_cb_wait_reg_mem(
          arg0, false, static_cast<std::uint8_t>(arg1), static_cast<std::uint8_t>(arg2),
          static_cast<std::uint8_t>(arg3), static_cast<std::uint8_t>(arg4), arg5, ref, mask, poll));
    }
    case HleStubId::AgcAcbWaitRegMem: {
      if (!host_pointers_valid) {
        return 0LL;
      }
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      const std::uint64_t mask = active_stack_args != nullptr ? active_stack_args[0] : ~0ULL;
      const std::uint32_t poll =
          active_stack_args != nullptr ? static_cast<std::uint32_t>(active_stack_args[1]) : 0x40U;
      return static_cast<std::int64_t>(agc_cb_wait_reg_mem(
          arg0, true, static_cast<std::uint8_t>(arg1), static_cast<std::uint8_t>(arg2), 0U,
          static_cast<std::uint8_t>(arg3), arg4, arg5, mask, poll));
    }
    case HleStubId::AgcWaitRegMemPatchAddress:
      return host_pointers_valid ? agc_wait_reg_mem_patch_address(arg0, arg1)
                                 : static_cast<std::int64_t>(kSceKernelErrorEinval);
    case HleStubId::AgcDcbDmaData: {
      if (!host_pointers_valid) {
        return 0LL;
      }
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      const std::uint8_t src_cache =
          active_stack_args != nullptr ? static_cast<std::uint8_t>(active_stack_args[0]) : 0U;
      const std::uint64_t src_addr = active_stack_args != nullptr ? active_stack_args[1] : 0ULL;
      const std::uint32_t num_bytes =
          active_stack_args != nullptr ? static_cast<std::uint32_t>(active_stack_args[2]) : 0U;
      const std::uint8_t wait_prev =
          active_stack_args != nullptr ? static_cast<std::uint8_t>(active_stack_args[3]) : 0U;
      const std::uint8_t write_confirm =
          active_stack_args != nullptr ? static_cast<std::uint8_t>(active_stack_args[4]) : 0U;
      return static_cast<std::int64_t>(agc_cb_dma_data(
          arg0, false, static_cast<std::uint8_t>(arg2), static_cast<std::uint8_t>(arg3), arg4,
          static_cast<std::uint8_t>(arg5), src_cache, src_addr, num_bytes, wait_prev,
          write_confirm));
    }
    case HleStubId::AgcAcbDmaData: {
      if (!host_pointers_valid) {
        return 0LL;
      }
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      const std::uint64_t src_addr = active_stack_args != nullptr ? active_stack_args[0] : 0ULL;
      const std::uint32_t num_bytes =
          active_stack_args != nullptr ? static_cast<std::uint32_t>(active_stack_args[1]) : 0U;
      const std::uint8_t wait_prev =
          active_stack_args != nullptr ? static_cast<std::uint8_t>(active_stack_args[2]) : 0U;
      const std::uint8_t write_confirm =
          active_stack_args != nullptr ? static_cast<std::uint8_t>(active_stack_args[3]) : 0U;
      return static_cast<std::int64_t>(agc_cb_dma_data(
          arg0, true, static_cast<std::uint8_t>(arg1), static_cast<std::uint8_t>(arg2), arg3,
          static_cast<std::uint8_t>(arg4), static_cast<std::uint8_t>(arg5), src_addr, num_bytes,
          wait_prev, write_confirm));
    }
    case HleStubId::AgcCbSetShRegisterRangeDirectGetSize:
      return static_cast<std::int64_t>((arg0 + 2ULL) * 4ULL);
    case HleStubId::AgcCbSetShRegistersDirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_cb_set_sh_registers_direct(
                       arg0, arg1, static_cast<std::uint32_t>(arg2)))
                 : 0LL;
    case HleStubId::AgcDcbDrawIndexAuto:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_draw_index_auto(
                       arg0, static_cast<std::uint32_t>(arg1), arg2))
                 : 0LL;
    case HleStubId::AgcDcbDrawIndex:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_draw_index(
                       arg0, static_cast<std::uint32_t>(arg1), arg2, arg3))
                 : 0LL;
    case HleStubId::AgcDcbDrawIndexOffset:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_draw_index_offset(
                       arg0, static_cast<std::uint32_t>(arg1), static_cast<std::uint32_t>(arg2),
                       arg3))
                 : 0LL;
    case HleStubId::AgcDcbSetIndexBuffer:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_set_index_buffer(arg0, arg1))
                 : 0LL;
    case HleStubId::AgcDcbSetIndexCount:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(
                       agc_dcb_set_index_count(arg0, static_cast<std::uint32_t>(arg1)))
                 : 0LL;
    case HleStubId::AgcDcbSetIndexSize:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_set_index_size(
                       arg0, static_cast<std::uint8_t>(arg1), static_cast<std::uint8_t>(arg2)))
                 : 0LL;
    case HleStubId::AgcDcbSetBaseIndirectArgs:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_set_base_indirect_args(
                       arg0, static_cast<std::uint32_t>(arg1), arg2))
                 : 0LL;
    case HleStubId::AgcDcbDrawIndirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_draw_indirect(
                       arg0, static_cast<std::uint32_t>(arg1), arg2))
                 : 0LL;
    case HleStubId::AgcDcbDrawIndexIndirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_draw_index_indirect(
                       arg0, static_cast<std::uint32_t>(arg1), arg2))
                 : 0LL;
    case HleStubId::AgcDcbDrawIndirectMulti: {
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      const std::uint64_t modifier = active_stack_args != nullptr ? active_stack_args[0] : 0ULL;
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_draw_indirect_multi(
                       arg0, static_cast<std::uint32_t>(arg1), static_cast<std::uint32_t>(arg2),
                       static_cast<std::uint32_t>(arg3), arg4, static_cast<std::uint32_t>(arg5),
                       modifier))
                 : 0LL;
    }
    case HleStubId::AgcDcbDrawIndexIndirectMulti: {
      const std::uint64_t* active_stack_args =
          g_tls_guest_stack_args != nullptr ? g_tls_guest_stack_args : guest_stack_args;
      const std::uint64_t modifier = active_stack_args != nullptr ? active_stack_args[0] : 0ULL;
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_draw_index_indirect_multi(
                       arg0, static_cast<std::uint32_t>(arg1), static_cast<std::uint32_t>(arg2),
                       static_cast<std::uint32_t>(arg3), arg4, static_cast<std::uint32_t>(arg5),
                       modifier))
                 : 0LL;
    }
    case HleStubId::AgcDcbSetNumInstances:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(
                       agc_dcb_set_num_instances(arg0, static_cast<std::uint32_t>(arg1)))
                 : 0LL;
    case HleStubId::AgcDcbDispatchIndirect:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_dispatch_indirect(
                       arg0, static_cast<std::uint32_t>(arg1), static_cast<std::uint32_t>(arg2)))
                 : 0LL;
    case HleStubId::AgcAcbDispatchIndirect:
      // iter16: real libSceAgc sceAgcAcbDispatchIndirect (agc.asm 0x670) emits
      // {0xc0021600, lo32(rsi), hi32(rsi), (edx&0xa038)|flags|0x41}: rsi is a 64-bit args POINTER.
      if (std::getenv("PS5_TRACE_ACB_DISPATCH") != nullptr) {
        static std::atomic<std::uint32_t> s_acb_logs{0};
        std::uint32_t dims[3] = {0U, 0U, 0U};
        mach_vm_size_t got = 0;
        (void)mach_vm_read_overwrite(mach_task_self(), arg1, sizeof(dims),
                                     reinterpret_cast<mach_vm_address_t>(dims), &got);
        if (s_acb_logs.fetch_add(1U, std::memory_order_relaxed) < 200U) {
          std::uint64_t ret = 0, rbp = 0;
          if (DiagThread* d = g_tls_diag; d != nullptr) {
            ret = d->pending_caller;
            rbp = d->rbp.load(std::memory_order_relaxed);
          }
          std::fprintf(stderr, "[acb-disp] ptr=%#llx flags=%#llx dims_now=(%u,%u,%u) ret=%#llx chain:",
                       static_cast<unsigned long long>(arg1), static_cast<unsigned long long>(arg2),
                       dims[0], dims[1], dims[2], static_cast<unsigned long long>(ret));
          std::uint64_t fp = rbp;
          for (int depth = 0; depth < 8 && fp >= 0x10000ULL; ++depth) {
            std::uint64_t pr[2] = {0, 0};
            mach_vm_size_t g2 = 0;
            if (mach_vm_read_overwrite(mach_task_self(), fp, 16, reinterpret_cast<mach_vm_address_t>(pr), &g2) !=
                    KERN_SUCCESS || g2 != 16) break;
            std::fprintf(stderr, " %#llx", static_cast<unsigned long long>(pr[1]));
            if (pr[0] <= fp) break;
            fp = pr[0];
          }
          std::fprintf(stderr, "\n");
        }
      }
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_acb_dispatch_indirect_ptr(
                       arg0, arg1, static_cast<std::uint32_t>(arg2)))
                 : 0LL;
    case HleStubId::AgcDcbSetFlip:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_set_flip(
                       arg0, static_cast<std::uint32_t>(arg1), static_cast<std::int32_t>(arg2),
                       static_cast<std::uint32_t>(arg3), static_cast<std::int64_t>(arg4)))
                 : 0LL;
    case HleStubId::AgcDcbWaitUntilSafeForRendering:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(agc_dcb_wait_until_safe_for_rendering(
                       arg0, static_cast<std::uint32_t>(arg1), static_cast<std::uint32_t>(arg2)))
                 : 0LL;
    case HleStubId::AgcSetNop:
      return host_pointers_valid
                 ? static_cast<std::int64_t>(
                       agc_cb_alloc_nop(arg0, static_cast<std::uint32_t>(arg1)))
                 : 0LL;
    case HleStubId::AgcDriverQueryResourceMemReqs: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      constexpr std::uint64_t kReqBytes = 0x4000ULL;
      if (guest_write_u64_hook != nullptr) {
        (void)guest_write_u64_hook(guest_mem_user_data, arg0, kReqBytes);
      } else if (host_pointers_valid) {
        std::memcpy(reinterpret_cast<void*>(arg0), &kReqBytes, sizeof(kReqBytes));
      } else {
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      return kOrbisOk;
    }
    case HleStubId::AgcSubmitDcb:
      trace_agc_submit("SubmitDcb", arg0, arg1, arg2, arg3);
      return agc.submit_dcb(arg0, static_cast<std::uint32_t>(arg1));
    case HleStubId::AgcDriverSubmitAcb:
      trace_agc_submit("SubmitAcb", arg0, arg1, arg2, arg3);
      if (arg0 < 0x20 || arg0 >= 0x59) {
        // grokie iter22: a rejected ACB silently drops its compute work; make it visible.
        static std::atomic<int> n_rej{0};
        if (n_rej.fetch_add(1) < 64) {
          std::fprintf(stderr, "[agc] SubmitAcb REJECTED queue=%#llx pkt=%#llx (EINVAL)\n",
                       static_cast<unsigned long long>(arg0), static_cast<unsigned long long>(arg1));
        }
        return kSceKernelErrorEinval;
      }
      if (ps5_gpu_set_submit_queue != nullptr) ps5_gpu_set_submit_queue(1U, arg0);
      arg0 = arg1;
      [[fallthrough]];
    case HleStubId::AgcSubmitDcbPacket: {
      trace_agc_submit("SubmitDcbPacket", arg0, arg1, arg2, arg3);
      if (!host_pointers_valid || arg0 == 0ULL) {
        if (ps5_gpu_set_submit_queue != nullptr) ps5_gpu_set_submit_queue(0U, 0ULL);
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      struct GuestAgcPacket {
        std::uint64_t addr;
        std::uint32_t dw_num;
        std::uint32_t flags_and_reserved;
      };
      GuestAgcPacket pkt{};
      std::memcpy(&pkt, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arg0)),
                  sizeof(pkt));
      if (!pkt.addr || pkt.dw_num > UINT32_MAX / 4) {
        if (ps5_gpu_set_submit_queue != nullptr) ps5_gpu_set_submit_queue(0U, 0ULL);
        return kSceKernelErrorEinval;
      }
      if (static const bool pm4ops = std::getenv("PS5_TRACE_SUBMIT_PM4") != nullptr; pm4ops) {
        // grokie iter22: opcode list of each submitted DCB/ACB (type-3 op[:count]); diag only.
        static const char* sub_env = std::getenv("PS5_TRACE_SUBMIT");
        static const double from_ms = sub_env != nullptr ? std::strtod(sub_env, nullptr) : 0.0;
        static const double t0 = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now().time_since_epoch()).count();
        const double now = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - t0 >= from_ms) {
          std::string ops;
          const auto* w = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(pkt.addr));
          std::uint32_t i = 0, n = 0;
          while (i < pkt.dw_num && n < 800U) {
            const std::uint32_t h = w[i];
            const std::uint32_t ty = h >> 30U;
            char b[32];
            if (ty == 3U) {
              const std::uint32_t cnt = ((h >> 16U) & 0x3FFFU) + 1U;
              std::snprintf(b, sizeof(b), " %02x", (h >> 8U) & 0xFFU);
              ops += b;
              if (((h >> 8U) & 0xFFU) == 0x15U && i + 3 < pkt.dw_num) {  // DISPATCH_DIRECT dims
                std::snprintf(b, sizeof(b), "(%u,%u,%u)", w[i + 1], w[i + 2], w[i + 3]);
                ops += b;
              }
              i += cnt + 1U;
            } else if (ty == 2U) {
              ops += " T2";
              i += 1U;
            } else {
              std::snprintf(b, sizeof(b), " T%u:%08x", ty, h);
              ops += b;
              break;
            }
            ++n;
          }
          std::fprintf(stderr, "[agc-pm4] t=%.3f addr=%#llx dw=%u ops:%s\n", now,
                       static_cast<unsigned long long>(pkt.addr), pkt.dw_num, ops.c_str());
        }
      }
      const auto res = agc.submit_dcb(pkt.addr, pkt.dw_num * 4U);
      if (res != kOrbisOk) return res;
      // grokie iter22: snapshot the DCB before the HLE pass executes it. Games place GPU
      // scratch labels inside already-consumed command-buffer dwords (WRITE_DATA 0 /
      // RELEASE_MEM 1 / WAIT_REG_MEM on the packet's own header slot); executing those writes
      // first corrupted the stream the Metal parser then read (DCB parsed as empty -> the
      // ProcessReprojection readback CS never ran -> main spun forever at flip ~2380).
      const std::uint64_t hook_addr = snapshot_dcb_for_hook(pkt.addr, pkt.dw_num);
      static const bool kEarlyLabels = (std::getenv("PS5_EARLY_LABELS") != nullptr &&
                                        std::atoi(std::getenv("PS5_EARLY_LABELS")) != 0);
      const bool defer_labels = (!kEarlyLabels && gnm_submit_hook != nullptr);
      AgcPm4SubmitSummary summary{};
      agc_execute_pm4_dcb(pkt.addr, pkt.dw_num, &summary, defer_labels);
      if (gnm_submit_hook != nullptr &&
          (summary.draws > 0U || summary.dispatches > 0U || summary.has_flip ||
           (defer_labels && summary.releases > 0U))) {
        (void)gnm_submit_hook(gnm_submit_user_data, hook_addr, pkt.dw_num * 4U);
      }
      if (ps5_gpu_set_submit_queue != nullptr) ps5_gpu_set_submit_queue(0U, 0ULL);
      if (summary.has_flip) {
        (void)dispatch_flip_and_events(video_out, sync_table, libkernel, video_out_flip_hook,
                                       video_out_flip_user_data, summary.flip_handle,
                                       summary.flip_buffer_index, summary.flip_arg);
      }
      return res;
    }
    case HleStubId::AgcDriverSubmitMultiAcbs:
      trace_agc_submit("SubmitMultiAcbs", arg0, arg1, arg2, arg3);
      if (arg3 == 0) return kOrbisOk;
      if (arg0 < 0x20 || arg0 >= 0x58 || !host_pointers_valid) {
        static std::atomic<int> n_rej{0};
        if (n_rej.fetch_add(1) < 64) {
          std::fprintf(stderr, "[agc] SubmitMultiAcbs REJECTED queue=%#llx n=%llu (EINVAL)\n",
                       static_cast<unsigned long long>(arg0), static_cast<unsigned long long>(arg3));
        }
        return kSceKernelErrorEinval;
      }
      if (ps5_gpu_set_submit_queue != nullptr) ps5_gpu_set_submit_queue(1U, arg0);
      arg0 = arg1;
      arg1 = arg2;
      arg2 = arg3;
      [[fallthrough]];
    case HleStubId::AgcSubmitMultiDcbs: {
      trace_agc_submit("SubmitMultiDcbs", arg0, arg1, arg2, arg3);
      if (!host_pointers_valid || arg2 == 0ULL) {
        if (ps5_gpu_set_submit_queue != nullptr) ps5_gpu_set_submit_queue(0U, 0ULL);
        return kOrbisOk;
      }
      if (arg0 == 0ULL || arg1 == 0ULL) {
        if (ps5_gpu_set_submit_queue != nullptr) ps5_gpu_set_submit_queue(0U, 0ULL);
        return static_cast<std::int64_t>(kSceKernelErrorEinval);
      }
      const auto* addrs =
          reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(arg0));
      const auto* sizes =
          reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(arg1));
      const std::uint32_t count = static_cast<std::uint32_t>(arg2);
      for (std::uint32_t i = 0U; i < count; ++i) {
        if (sizes[i] != 0U && addrs[i] != 0ULL) {
          (void)agc.submit_dcb(addrs[i], sizes[i] * 4U);
          const std::uint64_t hook_addr = snapshot_dcb_for_hook(addrs[i], sizes[i]);  // grokie iter22
          static const bool kEarlyLabels = (std::getenv("PS5_EARLY_LABELS") != nullptr &&
                                            std::atoi(std::getenv("PS5_EARLY_LABELS")) != 0);
          const bool defer_labels = (!kEarlyLabels && gnm_submit_hook != nullptr);
          AgcPm4SubmitSummary summary{};
          agc_execute_pm4_dcb(addrs[i], sizes[i], &summary, defer_labels);
          if (gnm_submit_hook != nullptr &&
              (summary.draws > 0U || summary.dispatches > 0U || summary.has_flip ||
               (defer_labels && summary.releases > 0U))) {
            (void)gnm_submit_hook(gnm_submit_user_data, hook_addr, sizes[i] * 4U);
          }
          if (summary.has_flip) {
            (void)dispatch_flip_and_events(video_out, sync_table, libkernel, video_out_flip_hook,
                                           video_out_flip_user_data, summary.flip_handle,
                                           summary.flip_buffer_index, summary.flip_arg);
          }
        }
      }
      if (ps5_gpu_set_submit_queue != nullptr) ps5_gpu_set_submit_queue(0U, 0ULL);
      return kOrbisOk;
    }
    case HleStubId::FiberOptParamInitialize: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrNull));
      }
      if (host_pointers_valid) {
        std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), 0, 0x80U);
        const std::uint32_t magic = 0xBB40E64DU;
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &magic, sizeof(magic));
      }
      return kOrbisOk;
    }
    case HleStubId::FiberInitialize: {
      if (!host_pointers_valid || arg0 == 0ULL || arg2 == 0ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(
            (arg0 == 0ULL || arg2 == 0ULL) ? kSceFiberErrNull : kSceFiberErrInvalid));
      }
      if ((arg4 != 0ULL && (arg4 & 15ULL) != 0ULL) || (arg5 & 15ULL) != 0ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrAlignment));
      }
      if (arg4 == 0ULL || arg5 < 512ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(
            arg4 == 0ULL ? kSceFiberErrInvalid : kSceFiberErrRange));
      }
      auto* table = ensure_fiber_table(fiber_table);
      auto rec = std::make_shared<FiberRecord>();
      rec->object_va = arg0;
      rec->entry = arg2;
      rec->arg_on_init = arg3;
      rec->guest_context = arg4;
      rec->guest_context_size = arg5;
      rec->state = GuestFiberState::Idle;
      const bool need_host_stack = (guest_fiber_call_hook != nullptr) || (arg5 < 65536ULL);
      if (need_host_stack) {
        void* mem = mmap(nullptr, kHostFiberStackBytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mem == MAP_FAILED) {
          return static_cast<std::int64_t>(kOrbisErrOutOfMemory);
        }
        rec->host_stack = mem;
        rec->host_stack_size = kHostFiberStackBytes;
      } else {
        rec->host_stack = reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg4));
        rec->host_stack_size = static_cast<std::size_t>(arg5);
      }
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &kFiberMagic,
                  sizeof(kFiberMagic));
      {
        std::lock_guard<std::mutex> lock(table->mu);
        table->entries[arg0] = std::move(rec);
      }
      return kOrbisOk;
    }
    case HleStubId::FiberFinalize: {
      if (!host_pointers_valid || arg0 == 0ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrNull));
      }
      if (!fiber_table) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrInvalid));
      }
      auto* table = static_cast<FiberTable*>(fiber_table.get());
      {
        std::lock_guard<std::mutex> lock(table->mu);
        const auto it = table->entries.find(arg0);
        if (it == table->entries.end()) {
          return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrInvalid));
        }
        if (it->second->state == GuestFiberState::Running) {
          return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrState));
        }
        table->entries.erase(it);
      }
      const std::uint64_t zero = 0ULL;
      std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)), &zero, sizeof(zero));
      return kOrbisOk;
    }
    case HleStubId::FiberRun: {
      if (!host_pointers_valid || arg0 == 0ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrNull));
      }
      if (g_thread_fiber.current != nullptr) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrPermission));
      }
      if (!fiber_table) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrInvalid));
      }
      auto* table = static_cast<FiberTable*>(fiber_table.get());
      std::shared_ptr<FiberRecord> target_holder;
      bool starting = false;
      {
        std::lock_guard<std::mutex> lock(table->mu);
        const auto it = table->entries.find(arg0);
        if (it == table->entries.end()) {
          return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrInvalid));
        }
        target_holder = it->second;
        if (target_holder->state == GuestFiberState::Running) {
          return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrState));
        }
        starting = (target_holder->state == GuestFiberState::Idle);
        target_holder->state = GuestFiberState::Running;
      }
      FiberRecord* target = target_holder.get();
      if (starting) {
        prepare_fiber_initial_stack(target);
      }
      g_thread_fiber.current = target;
      g_thread_fiber.transfer = arg1;
      g_thread_fiber.active_runtime = this;
      if (guest_fiber_cpu_swap_hook != nullptr) {
        guest_fiber_cpu_swap_hook(guest_fiber_user_data, g_thread_fiber.thread_bbcpu,
                                  starting ? nullptr : &target->bbcpu_state, starting);
      }
      ps5_fiber_swap_stack(&g_thread_fiber.thread_sp, target->saved_sp);
      complete_pending_fiber_suspend();
      if (arg2 != 0ULL) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg2)),
                    &g_thread_fiber.transfer, sizeof(g_thread_fiber.transfer));
      }
      return kOrbisOk;
    }
    case HleStubId::FiberSwitch: {
      if (!host_pointers_valid || arg0 == 0ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrNull));
      }
      FiberRecord* self = g_thread_fiber.current;
      if (self == nullptr) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrPermission));
      }
      if (!fiber_table) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrInvalid));
      }
      auto* table = static_cast<FiberTable*>(fiber_table.get());
      std::shared_ptr<FiberRecord> target_holder;
      bool starting = false;
      {
        std::lock_guard<std::mutex> lock(table->mu);
        const auto it = table->entries.find(arg0);
        if (it == table->entries.end()) {
          return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrInvalid));
        }
        target_holder = it->second;
        if (target_holder.get() == self) {
          if (arg2 != 0ULL) {
            std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg2)), &arg1,
                        sizeof(arg1));
          }
          return kOrbisOk;
        }
        if (target_holder->state == GuestFiberState::Running) {
          return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrState));
        }
        starting = (target_holder->state == GuestFiberState::Idle);
        target_holder->state = GuestFiberState::Running;
      }
      FiberRecord* target = target_holder.get();
      if (starting) {
        prepare_fiber_initial_stack(target);
      }
      g_thread_fiber.pending_suspend = self;
      g_thread_fiber.current = target;
      g_thread_fiber.transfer = arg1;
      g_thread_fiber.active_runtime = this;
      if (guest_fiber_cpu_swap_hook != nullptr) {
        guest_fiber_cpu_swap_hook(guest_fiber_user_data, self->bbcpu_state,
                                  starting ? nullptr : &target->bbcpu_state, starting);
      }
      ps5_fiber_swap_stack(&self->saved_sp, target->saved_sp);
      complete_pending_fiber_suspend();
      if (arg2 != 0ULL) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg2)),
                    &g_thread_fiber.transfer, sizeof(g_thread_fiber.transfer));
      }
      return kOrbisOk;
    }
    case HleStubId::FiberReturnToThread: {
      FiberRecord* self = g_thread_fiber.current;
      if (self == nullptr) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrPermission));
      }
      g_thread_fiber.pending_suspend = self;
      g_thread_fiber.current = nullptr;
      g_thread_fiber.transfer = arg0;
      if (guest_fiber_cpu_swap_hook != nullptr) {
        guest_fiber_cpu_swap_hook(guest_fiber_user_data, self->bbcpu_state,
                                  &g_thread_fiber.thread_bbcpu, false);
      }
      ps5_fiber_swap_stack(&self->saved_sp, g_thread_fiber.thread_sp);
      complete_pending_fiber_suspend();
      if (arg1 != 0ULL && host_pointers_valid) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg1)),
                    &g_thread_fiber.transfer, sizeof(g_thread_fiber.transfer));
      }
      return kOrbisOk;
    }
    case HleStubId::FiberGetSelf: {
      if (arg0 == 0ULL) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrNull));
      }
      if (g_thread_fiber.current == nullptr) {
        return static_cast<std::int64_t>(static_cast<std::int32_t>(kSceFiberErrPermission));
      }
      if (host_pointers_valid) {
        std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(arg0)),
                    &g_thread_fiber.current->object_va, sizeof(g_thread_fiber.current->object_va));
      }
      return kOrbisOk;
    }
  }
  return std::unexpected(HleError::UnsupportedCall);
  };
  const auto result = dispatch();
  if (is_last_flip_thr) {
    auto& lfs = last_flip_thread_state();
    lfs.rc.store(result.value_or(-1), std::memory_order_relaxed);
    lfs.in_call.store(false, std::memory_order_release);
  }
  if (diag) diag_end(stub_id, arg0, arg1, arg2, result.value_or(-1));
  // gemini 32u (Claude Round 99 item 3): log audio/voice/accessibility/system/user HLE calls after prompt appears.
  if (g_prompt_active_flip.load(std::memory_order_relaxed) != 0U) {
    const auto sid_u = static_cast<std::uint16_t>(stub_id);
    const std::string& sname = stub_display_name(sid_u);
    const bool is_interesting = (sname.find("Audio") != std::string::npos ||
                                 sname.find("Voice") != std::string::npos ||
                                 sname.find("Speech") != std::string::npos ||
                                 sname.find("Tts") != std::string::npos ||
                                 sname.find("Access") != std::string::npos ||
                                 sname.find("SystemService") != std::string::npos ||
                                 sname.find("UserService") != std::string::npos ||
                                 sname.find("CommonDialog") != std::string::npos ||
                                 sname.find("Ajm") != std::string::npos ||
                                 sname.find("Acm") != std::string::npos);
    if (is_interesting) {
      static std::mutex s_pa_mu;
      static std::unordered_map<std::uint64_t, std::uint32_t> s_pa_cnt;
      static std::uint32_t s_pa_total = 0U;
      const std::int64_t rc_v = result.value_or(-1);
      const std::uint64_t key = (static_cast<std::uint64_t>(sid_u) << 32U) | static_cast<std::uint32_t>(rc_v);
      std::uint32_t seen = 0U;
      bool do_log = false;
      {
        std::lock_guard<std::mutex> lk(s_pa_mu);
        if (s_pa_total < 120U) {
          seen = ++s_pa_cnt[key];
          if (seen <= 3U) { ++s_pa_total; do_log = true; }
        }
      }
      if (do_log) {
        std::fprintf(stderr, "[prompt-audio-hle] f%llu host=%#llx stub=%s #%u a0=%#llx a1=%#llx rc=%#llx\n",
                     static_cast<unsigned long long>(video_out.flip_count()),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(pthread_self())),
                     sname.c_str(), seen,
                     static_cast<unsigned long long>(arg0), static_cast<unsigned long long>(arg1),
                     static_cast<unsigned long long>(rc_v));
      }
    }
  }
  // gemini 32p/32q (Claude Round 93 item 4): whole-run HLE error census by (stub, rc) with first/last flip.
  static const bool kHleErrLog = (std::getenv("PS5_HLE_ERR_LOG") != nullptr && std::atoi(std::getenv("PS5_HLE_ERR_LOG")) != 0);
  if (kHleErrLog && (!result.has_value() || *result < 0)) {
    const std::uint64_t fnow_err = video_out.flip_count();
    const std::int64_t rc_e = result.value_or(-1);
    struct ErrRec { std::uint64_t cnt = 0, first_f = 0, last_f = 0; std::uint16_t sid = 0; std::uint32_t rc = 0; };
    static std::mutex s_err_mu;
    static std::unordered_map<std::uint64_t, ErrRec> s_err_map;
    static std::uint32_t s_err_dumped = 0U;
    const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint16_t>(stub_id)) << 32U) |
                              static_cast<std::uint32_t>(rc_e);
    bool dump_now = false;
    const char* dtag = nullptr;
    {
      std::lock_guard<std::mutex> lk(s_err_mu);
      auto& r = s_err_map[key];
      if (r.cnt == 0ULL) { r.first_f = fnow_err; r.sid = static_cast<std::uint16_t>(stub_id); r.rc = static_cast<std::uint32_t>(rc_e); }
      r.last_f = fnow_err;
      ++r.cnt;
      if (fnow_err == 830ULL && (s_err_dumped & 1U) == 0U) { s_err_dumped |= 1U; dump_now = true; dtag = "f830"; }
      else if (fnow_err == 1000ULL && (s_err_dumped & 2U) == 0U) { s_err_dumped |= 2U; dump_now = true; dtag = "f1000"; }
    }
    if (dump_now) {
      std::lock_guard<std::mutex> lk(s_err_mu);
      std::fprintf(stderr, "[hle-err-census %s] unique_pairs=%zu\n", dtag, s_err_map.size());
      for (const auto& [k, r] : s_err_map) {
        std::fprintf(stderr, "[hle-err-row %s] stub=%s rc=%#x cnt=%llu f=%llu..%llu\n",
                     dtag, stub_display_name(r.sid).c_str(), r.rc,
                     static_cast<unsigned long long>(r.cnt),
                     static_cast<unsigned long long>(r.first_f),
                     static_cast<unsigned long long>(r.last_f));
      }
    }
  }
  if (counter != nullptr) {
    const bool ok = result.has_value() && *result == kOrbisOk;
    counter->last_rc.store(result.value_or(-1), std::memory_order_relaxed);
    if (ok && (stub_id == HleStubId::KernelCreateSema ||
               stub_id == HleStubId::KernelCreateEventFlag ||
               stub_id == HleStubId::KernelPthreadCondInit)) {
      std::uint64_t handle = 0;
      (void)read_guest_u64(host_pointers_valid, guest_read_u64_hook, guest_mem_user_data, arg0, handle);
      counter->output_handle.store(handle, std::memory_order_relaxed);
    }
    (ok ? counter->ok : counter->errors).fetch_add(1, std::memory_order_relaxed);
  }
  return result;
}

std::uint64_t HleRuntime::register_tls_module(std::vector<std::uint8_t> init_data,
                                              std::uint64_t memsz,
                                              std::uint64_t align) noexcept {
  if (tls_runtime_id == 0ULL) {
    tls_runtime_id = g_next_tls_runtime_id.fetch_add(1ULL, std::memory_order_relaxed);
  }
  const std::uint64_t eff_memsz = std::max<std::uint64_t>(memsz, init_data.size());
  const std::uint64_t eff_align = is_power_of_two(align) && align > 16ULL ? align : 16ULL;
  tls_modules.push_back(TlsModuleTemplate{
      .init_data = std::move(init_data),
      .memsz = eff_memsz,
      .align = eff_align,
  });
  return static_cast<std::uint64_t>(tls_modules.size());
}

std::uint64_t HleRuntime::tls_get_addr(std::uint64_t index_addr) const noexcept {
  if (index_addr == 0ULL || (guest_read_u64_hook == nullptr && !host_pointers_valid)) {
    return 0ULL;
  }
  std::uint64_t mod_id = 0ULL;
  std::uint64_t offset = 0ULL;
  if (guest_read_u64_hook != nullptr) {
    if (!guest_read_u64_hook(guest_mem_user_data, index_addr, mod_id) ||
        !guest_read_u64_hook(guest_mem_user_data, index_addr + 8ULL, offset)) {
      return 0ULL;
    }
  } else {
    std::memcpy(&mod_id, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(index_addr)),
                sizeof(mod_id));
    std::memcpy(&offset,
                reinterpret_cast<const void*>(static_cast<std::uintptr_t>(index_addr + 8ULL)),
                sizeof(offset));
  }
  if (mod_id == 0ULL || mod_id > tls_modules.size()) {
    return 0ULL;
  }

  const std::uint64_t cache_key = (tls_runtime_id << 32U) | (mod_id & 0xFFFFFFFFULL);
  auto& blocks = g_thread_tls_cache.blocks;
  auto it = blocks.find(cache_key);
  if (it == blocks.end()) {
    const auto& tmpl = tls_modules[static_cast<std::size_t>(mod_id - 1ULL)];
    const std::size_t eff_align = static_cast<std::size_t>(std::max<std::uint64_t>(tmpl.align, 16ULL));
    const std::size_t min_bytes = static_cast<std::size_t>(std::max<std::uint64_t>(tmpl.memsz, 16ULL));
    const std::size_t alloc_bytes = ((min_bytes + eff_align - 1U) / eff_align) * eff_align;
    void* blk = std::aligned_alloc(eff_align, alloc_bytes);
    if (blk == nullptr) {
      return 0ULL;
    }
    std::memset(blk, 0, alloc_bytes);
    if (!tmpl.init_data.empty()) {
      const std::size_t copy_bytes = std::min(tmpl.init_data.size(), min_bytes);
      std::memcpy(blk, tmpl.init_data.data(), copy_bytes);
    }
    it = blocks.emplace(cache_key, blk).first;
  }
  return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(it->second)) + offset;
}

const std::uint64_t* HleRuntime::swap_thread_guest_stack_args(const std::uint64_t* args) noexcept {
  const std::uint64_t* prev = g_tls_guest_stack_args;
  g_tls_guest_stack_args = args;
  return prev;
}

void HleRuntime::set_thread_pthread_self(std::uint64_t thread_block) noexcept {
  g_tls_pthread_self = thread_block;
}

void HleRuntime::request_shutdown() noexcept {
  if (sync_table) {
    auto* sync = static_cast<SyncTable*>(sync_table.get());
    sync->shutting_down.store(true, std::memory_order_release);
    std::vector<std::shared_ptr<HostCondRecord>> conds;
    std::vector<std::shared_ptr<HostEventFlag>> evfs;
    std::vector<std::shared_ptr<HostEqueue>> eqs;
    {
      std::lock_guard<std::mutex> lock(sync->mu);
      conds.reserve(sync->cond_by_handle.size() + sync->cond_by_guest_addr.size());
      for (const auto& [_, c] : sync->cond_by_handle) {
        if (c) conds.push_back(c);
      }
      for (const auto& [_, c] : sync->cond_by_guest_addr) {
        if (c) conds.push_back(c);
      }
      evfs.reserve(sync->event_flags.size());
      for (const auto& [_, e] : sync->event_flags) {
        if (e) evfs.push_back(e);
      }
      eqs.reserve(sync->equeues.size());
      for (const auto& [_, q] : sync->equeues) {
        if (q) eqs.push_back(q);
      }
    }
    for (const auto& c : conds) {
      (void)pthread_cond_broadcast(&c->cv);
    }
    {
      std::lock_guard<std::mutex> ulock(sync->umtx_mu);
      sync->umtx_cv.notify_all();
    }
    for (auto* wq : {&sync->amm_worker, &sync->apr_worker}) {
      {
        std::lock_guard<std::mutex> lk(wq->mu);
        wq->stop = true;
      }
      wq->cv.notify_all();
      wq->done_cv.notify_all();
    }
    for (const auto& e : evfs) {
      std::lock_guard<std::mutex> elock(e->mu);
      e->deleted = true;
      e->cv.notify_all();
    }
    for (const auto& q : eqs) {
      std::lock_guard<std::mutex> qlock(q->mu);
      q->deleted = true;
      q->cv.notify_all();
    }
  }
  if (sema_table) {
    auto* semas = static_cast<SemaTable*>(sema_table.get());
    {
      std::lock_guard<std::mutex> lock(semas->mu);
      semas->shutting_down = true;
    }
    semas->cv.notify_all();
  }
}

namespace {
// iter21 (grokie): PS5_PEEK="[E+]ADDR[>OFF...]:LEN[!],..." dumps guest memory at stall-dump time
// (E+ = relative to the eboot load base).
// Each ">OFF" step replaces the cursor with the u64 stored at the cursor, plus OFF.
// A trailing '!' also prints the first u64 behind each non-zero dumped qword (vtable probe).
// Reads go through mach_vm_read_overwrite so bad addresses cannot fault. Inert when unset.
bool peek_safe_u64(std::uint64_t addr, std::uint64_t& out) noexcept {
  mach_vm_size_t got = 0;
  return mach_vm_read_overwrite(mach_task_self(), addr, sizeof(out),
                                reinterpret_cast<mach_vm_address_t>(&out), &got) == KERN_SUCCESS &&
         got == sizeof(out);
}
void dump_peek_env(std::FILE* out) noexcept {
  const char* env = std::getenv("PS5_PEEK");
  if (env == nullptr || *env == '\0') return;
  std::fprintf(out, "=== PS5_PEEK ===\n");
  std::string spec(env);
  std::size_t pos = 0;
  while (pos < spec.size()) {
    std::size_t comma = spec.find(',', pos);
    if (comma == std::string::npos) comma = spec.size();
    const std::string item = spec.substr(pos, comma - pos);
    pos = comma + 1;
    const char* c = item.c_str();
    char* end = nullptr;
    std::uint64_t ebase = 0;
    if (c[0] == 'E' && c[1] == '+') {  // eboot-relative vaddr (PS5_EBOOT_BASE set by the app)
      if (const char* eb = std::getenv("PS5_EBOOT_BASE")) ebase = std::strtoull(eb, nullptr, 0);
      c += 2;
    }
    std::uint64_t cur = std::strtoull(c, &end, 0) + ebase;
    bool ok = end != c;
    while (ok && end != nullptr && *end == '>') {
      const char* o = end + 1;
      const std::uint64_t off = std::strtoull(o, &end, 0);
      std::uint64_t v = 0;
      ok = peek_safe_u64(cur, v);
      cur = v + off;
    }
    std::uint64_t len = 0x40;
    if (ok && end != nullptr && *end == ':') len = std::strtoull(end + 1, &end, 0);
    const bool probe = ok && end != nullptr && *end == '!';
    if (len > 0x1000) len = 0x1000;
    std::fprintf(out, "  [%s] base=%#llx%s\n", item.c_str(), static_cast<unsigned long long>(cur),
                 ok ? "" : " (deref failed)");
    if (!ok) continue;
    for (std::uint64_t o = 0; o < len; o += 8) {
      std::uint64_t v = 0;
      if (!peek_safe_u64(cur + o, v)) {
        std::fprintf(out, "    +%#05llx: <unreadable>\n", static_cast<unsigned long long>(o));
        break;
      }
      if (probe && v != 0) {
        std::uint64_t first = 0;
        const bool pr = peek_safe_u64(v, first);
        std::fprintf(out, "    +%#05llx: %016llx  -> %s%016llx\n", static_cast<unsigned long long>(o),
                     static_cast<unsigned long long>(v), pr ? "" : "?",
                     static_cast<unsigned long long>(first));
      } else {
        std::fprintf(out, "    +%#05llx: %016llx\n", static_cast<unsigned long long>(o),
                     static_cast<unsigned long long>(v));
      }
    }
  }
}
}  // namespace

void HleRuntime::dump_stall_diagnostics(std::FILE* out) const noexcept {
  if (out == nullptr || !sync_table) {
    return;
  }
  dump_peek_env(out);
  auto* sync = static_cast<SyncTable*>(sync_table.get());
  if (std::getenv("PS5_TRACE_LATE") != nullptr) agc_trace_late_dump(out);
  if (diag_on()) diag_dump(out);
  {  // iter22: semaphore/cond/evf tables are dumped even without PS5_SYNC_COUNTERS
    if (sync->counters) sync->counters->dump(out);
    if (sema_table) {
      auto* semas = static_cast<SemaTable*>(sema_table.get());
      std::lock_guard<std::mutex> lock(semas->mu);
      std::fprintf(out, "=== CURRENT SEMAPHORES ===\n");
      for (const auto& [handle, state] : semas->entries) {
        std::fprintf(out, "  obj=%#llx name=\"%s\" count=%d max=%d queued=%zu create_caller=%#llx signals=%llu units=%llu rejected=%llu(last +%d) last_sig_caller=%#llx waits=%llu wunits=%llu timeouts=%llu polls_ok=%llu last_wait_caller=%#llx\n",
                     static_cast<unsigned long long>(handle), state.name.c_str(), state.count,
                     state.max_count, state.waiting.size(),
                     static_cast<unsigned long long>(state.create_caller),
                     static_cast<unsigned long long>(state.signals),
                     static_cast<unsigned long long>(state.signal_units),
                     static_cast<unsigned long long>(state.signal_rejected), state.last_rejected_signal,
                     static_cast<unsigned long long>(state.last_signal_caller),
                     static_cast<unsigned long long>(state.waits),
                     static_cast<unsigned long long>(state.wait_units),
                     static_cast<unsigned long long>(state.wait_timeouts),
                     static_cast<unsigned long long>(state.polls_ok),
                     static_cast<unsigned long long>(state.last_wait_caller));
      }
    }
    std::vector<std::pair<std::uint64_t, std::shared_ptr<HostEventFlag>>> flags;
    {
      std::lock_guard<std::mutex> lock(sync->mu);
      std::fprintf(out, "=== CURRENT CONDITION OBJECTS (guest -> host) ===\n");
      for (const auto& [guest, cond] : sync->cond_by_guest_addr) {
        std::fprintf(out, "  obj=%#llx host=%p\n", static_cast<unsigned long long>(guest),
                     static_cast<void*>(cond.get()));
      }
      for (const auto& entry : sync->event_flags) flags.push_back(entry);
    }
    std::fprintf(out, "=== CURRENT EVENT FLAGS ===\n");
    for (const auto& [handle, flag] : flags) {
      std::lock_guard<std::mutex> lock(flag->mu);
      std::fprintf(out, "  obj=%#llx pattern=%#llx deleted=%d\n",
                   static_cast<unsigned long long>(handle),
                   static_cast<unsigned long long>(flag->pattern), flag->deleted ? 1 : 0);
    }
  }
  {
    std::lock_guard<std::mutex> lk(sync->wait_mu);
    std::fprintf(out, "=== BLOCKED HLE WAITS (%zu) ===\n", sync->active_waits.size());
    for (const auto& [tid, w] : sync->active_waits) {
      std::fprintf(out, "  tid=%#llx kind=%-6s target=%#llx a1=%#llx a2=%#llx timed=%d\n",
                   static_cast<unsigned long long>(tid), w.kind,
                   static_cast<unsigned long long>(w.target),
                   static_cast<unsigned long long>(w.a1),
                   static_cast<unsigned long long>(w.a2), w.has_timeout ? 1 : 0);
    }
  }
  const std::uint64_t total_reads = sync->recent_reads_idx.load(std::memory_order_relaxed);
  std::fprintf(out, "=== RECENT APR READS (total=%llu) ===\n",
               static_cast<unsigned long long>(total_reads));
  const std::uint64_t start = total_reads > 16ULL ? total_reads - 16ULL : 0ULL;
  std::unordered_map<std::uint32_t, std::string> id_to_path;
  {
    std::lock_guard<std::mutex> lk(sync->vm_mu);
    for (const auto& [p, id] : sync->apr_path_to_id) {
      id_to_path[id] = p;
    }
  }
  for (std::uint64_t i = start; i < total_reads; ++i) {
    const auto& r = sync->recent_reads[i % 16ULL];
    const auto pit = id_to_path.find(r.file_id);
    std::fprintf(out, "  [%llu] file_id=%u (%s) off=%#llx size=%#llx dst=%#llx done=%zu\n",
                 static_cast<unsigned long long>(i), r.file_id,
                 pit != id_to_path.end() ? pit->second.c_str() : "?",
                 static_cast<unsigned long long>(r.offset),
                 static_cast<unsigned long long>(r.size),
                 static_cast<unsigned long long>(r.dst), r.done);
  }
}

// R300: host thread id of the last guest thread that called submit_flip (for the PS5_FLIP_PC_SAMPLE sampler).
extern "C" std::uint64_t ps5_hle_last_flip_host_tid() noexcept { return last_flip_thread_state().host_tid.load(std::memory_order_relaxed); }

extern "C" void ps5_hle_dump_last_flip_thread(std::int64_t frozen_ms, std::uint64_t stuck_flips) noexcept {
  auto& lfs = last_flip_thread_state();
  const std::uint64_t htid = lfs.host_tid.load(std::memory_order_relaxed);
  const std::uint16_t sid = lfs.stub.load(std::memory_order_relaxed);
  const bool in_call = lfs.in_call.load(std::memory_order_acquire);
  const std::uint64_t a0 = lfs.a0.load(std::memory_order_relaxed);
  const std::uint64_t a1 = lfs.a1.load(std::memory_order_relaxed);
  const std::uint64_t calls = lfs.calls.load(std::memory_order_relaxed);
  const std::int64_t rc = lfs.rc.load(std::memory_order_relaxed);
  std::fprintf(stderr,
               "[typeb-flip-thread] frozen_ms=%lld stuck_flips=%llu host=%#llx in_call=%d stub=%s a0=%#llx a1=%#llx rc=%#llx calls=%llu\n",
               static_cast<long long>(frozen_ms), static_cast<unsigned long long>(stuck_flips),
               static_cast<unsigned long long>(htid), in_call ? 1 : 0, stub_display_name(sid).c_str(),
               static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
               static_cast<unsigned long long>(rc), static_cast<unsigned long long>(calls));
  std::shared_ptr<void> slot;
  {
    std::lock_guard<std::mutex> lk(lfs.sync_mu);
    slot = lfs.sync_slot;
  }
  if (slot != nullptr) {
    auto* sync = static_cast<SyncTable*>(slot.get());
    std::lock_guard<std::mutex> lk(sync->wait_mu);
    const auto it = sync->active_waits.find(htid);
    if (it != sync->active_waits.end()) {
      const auto& w = it->second;
      std::fprintf(stderr,
                   "[typeb-flip-thread]   WAIT kind=%s target=%#llx a1=%#llx a2=%#llx timed=%d (total_blocked=%zu)\n",
                   w.kind, static_cast<unsigned long long>(w.target),
                   static_cast<unsigned long long>(w.a1), static_cast<unsigned long long>(w.a2),
                   w.has_timeout ? 1 : 0, sync->active_waits.size());
    } else {
      std::fprintf(stderr, "[typeb-flip-thread]   WAIT=none (running or spinning in guest; total_blocked=%zu)\n",
                   sync->active_waits.size());
    }
  }
  std::fflush(stderr);
}

void hle_diag_note_caller(std::uint64_t guest_ret_addr, std::uint64_t guest_rbp) noexcept {
  if (!diag_on()) return;
  if (DiagThread* d = g_tls_diag; d != nullptr) {
    d->pending_caller = guest_ret_addr;
    d->rbp.store(guest_rbp, std::memory_order_relaxed);
  }
}

int hle_diag_format_current_thread(char* buf, std::size_t cap) noexcept {
  if (buf == nullptr || cap == 0) return 0;
  buf[0] = '\0';
  // Signal-handler path: only touches this thread's already-initialised record.
  const DiagThread* d = diag_on() ? g_tls_diag : nullptr;
  if (d == nullptr) return 0;
  const int n = std::snprintf(buf, cap, " gtid=%u gname=\"%s\" hle_last=stub#%u(%#llx,%#llx,%#llx)->%lld",
                              d->gtid.load(std::memory_order_relaxed), d->name,
                              static_cast<unsigned>(d->stub.load(std::memory_order_relaxed)),
                              static_cast<unsigned long long>(d->a0.load(std::memory_order_relaxed)),
                              static_cast<unsigned long long>(d->a1.load(std::memory_order_relaxed)),
                              static_cast<unsigned long long>(d->a2.load(std::memory_order_relaxed)),
                              static_cast<long long>(d->rc.load(std::memory_order_relaxed)));
  return n < 0 ? 0 : n;
}

namespace {
bool name_matches_ui_interest(const std::string& nm) noexcept {
  if (nm.empty()) return false;
  std::string lo;
  lo.reserve(nm.size());
  for (unsigned char c : nm) lo.push_back(static_cast<char>(std::tolower(c)));
  return lo.find("ui") != std::string::npos || lo.find("renoir") != std::string::npos ||
         lo.find("coherent") != std::string::npos || lo.find("render") != std::string::npos ||
         lo.find("main") != std::string::npos || lo.find("title") != std::string::npos;
}

void dump_ui_thread_snapshot(const char* tag, const char* file_path) noexcept {
  std::vector<DiagThread*> all_threads;
  std::vector<DiagThread*> ui_threads;
  {
    std::lock_guard<std::mutex> lock(g_diag_mu);
    all_threads = g_diag_threads;
  }
  {
    std::lock_guard<std::mutex> lock(g_ui_diag_mu);
    ui_threads = g_ui_diag_threads;
  }
  auto is_marked_ui = [&](const DiagThread* d) noexcept {
    for (const DiagThread* u : ui_threads) {
      if (u == d) return true;
    }
    return false;
  };
  static const std::uint64_t eb = [] {
    const char* e = std::getenv("PS5_EBOOT_BASE");
    return e != nullptr ? std::strtoull(e, nullptr, 0) : 0ULL;
  }();
  auto rd64 = [](std::uint64_t a, std::uint64_t& v) noexcept {
    mach_vm_size_t got = 0;
    return a >= 0x10000ULL && mach_vm_read_overwrite(mach_task_self(), a, 8, reinterpret_cast<mach_vm_address_t>(&v), &got) == KERN_SUCCESS && got == 8;
  };
  std::fprintf(stderr, "[ui-thr-snap %s] marked_ui=%zu total_threads=%zu\n", tag, ui_threads.size(), all_threads.size());
  for (const DiagThread* d : all_threads) {
    const std::uint64_t self = d->self.load(std::memory_order_relaxed);
    const std::string nm = thread_name_of(self);
    const bool marked = is_marked_ui(d);
    if (!marked && !name_matches_ui_interest(nm)) continue;
    const std::uint16_t sid = d->stub.load(std::memory_order_relaxed);
    const std::uint64_t a0 = d->a0.load(std::memory_order_relaxed);
    const std::uint64_t a1 = d->a1.load(std::memory_order_relaxed);
    const std::uint64_t a2 = d->a2.load(std::memory_order_relaxed);
    const std::uint64_t caller = d->caller.load(std::memory_order_relaxed);
    const bool in_hle = d->in_call.load(std::memory_order_acquire);
    std::fprintf(stderr, "[ui-thr %s] %s host=%#llx gtid=%u name=\"%s\" in_hle=%d calls=%llu %s=%s(%#llx,%#llx,%#llx) rc=%lld caller=%#llx\n",
                 tag, marked ? "UI-SUBMIT" : "WATCH", static_cast<unsigned long long>(d->host_tid),
                 thread_tid_of(self), nm.c_str(), in_hle ? 1 : 0,
                 static_cast<unsigned long long>(d->calls.load(std::memory_order_relaxed)),
                 in_hle ? "CUR" : "LAST", stub_display_name(sid).c_str(),
                 static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
                 static_cast<unsigned long long>(a2),
                 static_cast<long long>(d->rc.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(caller));
    std::uint64_t fp = d->rbp.load(std::memory_order_relaxed);
    std::fprintf(stderr, "[ui-thr-chain %s] gtid=%u chain:", tag, thread_tid_of(self));
    for (int k = 0; k < 10 && fp >= 0x10000ULL; ++k) {
      std::uint64_t ret = 0, next = 0;
      if (!rd64(fp + 8, ret) || !rd64(fp, next)) break;
      if (eb != 0 && ret >= eb && ret < eb + 0xe3c8000ULL) {
        std::fprintf(stderr, " m3:%#llx", static_cast<unsigned long long>(ret - eb));
      } else {
        std::fprintf(stderr, " %#llx", static_cast<unsigned long long>(ret));
      }
      if (next <= fp) break;
      fp = next;
    }
    std::fprintf(stderr, "\n");
    if (a0 >= 0x10000ULL) {
      std::uint64_t p0 = 0, p1 = 0, p2 = 0, p3 = 0;
      if (rd64(a0, p0)) {
        (void)rd64(a0 + 8, p1); (void)rd64(a0 + 16, p2); (void)rd64(a0 + 24, p3);
        std::fprintf(stderr, "[ui-thr-mem %s] gtid=%u *a0(%#llx)=[%#llx %#llx %#llx %#llx]\n",
                     tag, thread_tid_of(self), static_cast<unsigned long long>(a0),
                     static_cast<unsigned long long>(p0), static_cast<unsigned long long>(p1),
                     static_cast<unsigned long long>(p2), static_cast<unsigned long long>(p3));
      }
    }
    if (in_hle && sid == static_cast<std::uint16_t>(HleStubId::KernelPthreadMutexLock)) {
      const MutexOwn* m = mutex_own(a0, false);
      const DiagThread* o = (m != nullptr) ? m->owner.load(std::memory_order_relaxed) : nullptr;
      if (o != nullptr) {
        const std::uint64_t os = o->self.load(std::memory_order_relaxed);
        std::fprintf(stderr, "[ui-thr-mtx %s] gtid=%u mtx=%#llx owner_gtid=%u owner=\"%s\" depth=%d owner_in=%d owner_stub=%s\n",
                     tag, thread_tid_of(self), static_cast<unsigned long long>(a0), thread_tid_of(os),
                     thread_name_of(os).c_str(), m->depth.load(std::memory_order_relaxed),
                     o->in_call.load(std::memory_order_relaxed) ? 1 : 0,
                     stub_display_name(o->stub.load(std::memory_order_relaxed)).c_str());
      }
    }
    if (d->poll) {
      std::vector<std::pair<std::uint32_t, std::uint16_t>> top;
      for (std::uint16_t s = 0; s < kStubHist; ++s) {
        if (d->hist[s] > 0) top.push_back({d->hist[s], s});
      }
      std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
      std::fprintf(stderr, "[ui-thr-hist %s] gtid=%u guest_ticks=%llu top:", tag, thread_tid_of(self),
                   static_cast<unsigned long long>(d->guest_ticks));
      for (std::size_t i = 0; i < top.size() && i < 8U; ++i) {
        std::fprintf(stderr, " %s=%u", stub_display_name(top[i].second).c_str(), top[i].first);
      }
      std::fprintf(stderr, "\n");
      const std::uint64_t rn = d->ring_n.load(std::memory_order_acquire);
      const std::uint64_t rstart = (rn > 12ULL) ? (rn - 12ULL) : 0ULL;
      for (std::uint64_t i = rstart; i < rn; ++i) {
        const PollEntry& e = d->ring[i % kPollRing];
        std::fprintf(stderr, "[ui-thr-ring %s] gtid=%u #%llu %s(%#llx,%#llx,%#llx)=%lld x%llu caller=%#llx\n",
                     tag, thread_tid_of(self), static_cast<unsigned long long>(e.seq),
                     stub_display_name(e.stub).c_str(), static_cast<unsigned long long>(e.a0),
                     static_cast<unsigned long long>(e.a1), static_cast<unsigned long long>(e.a2),
                     static_cast<long long>(e.rc), static_cast<unsigned long long>(e.repeats + 1ULL),
                     static_cast<unsigned long long>(e.caller));
      }
    }
  }
  if (const HleRuntime* hle = g_diag_hle_runtime.load(std::memory_order_acquire); hle != nullptr && file_path != nullptr) {
    if (FILE* f = std::fopen(file_path, "wb")) {
      hle->dump_stall_diagnostics(f);
      std::fclose(f);
    }
  }
}
}  // namespace

}  // namespace ps5::hle_os

extern "C" void ps5_hle_note_ui_draw_thread(std::uint32_t flip, std::uint32_t op, std::uint64_t cb0) noexcept {
  if (!ps5::hle_os::ui_thread_diag_on()) return;
  ps5::hle_os::DiagThread* d = ps5::hle_os::diag_thread_refresh();
  if (d == nullptr) return;
  d->poll = true;
  {
    std::lock_guard<std::mutex> lock(ps5::hle_os::g_ui_diag_mu);
    bool seen = false;
    for (const auto* u : ps5::hle_os::g_ui_diag_threads) {
      if (u == d) { seen = true; break; }
    }
    if (!seen && ps5::hle_os::g_ui_diag_threads.size() < 8U) {
      ps5::hle_os::g_ui_diag_threads.push_back(d);
    }
  }
  static std::atomic<std::uint32_t> s_ui_thr_logs{0U};
  if (s_ui_thr_logs.fetch_add(1U, std::memory_order_relaxed) < 32U) {
    const std::uint64_t self = d->self.load(std::memory_order_relaxed);
    const std::string nm = ps5::hle_os::thread_name_of(self);
    std::fprintf(stderr, "[ui4k-thr] f%u op=%u cb0=%#llx host=%#llx gtid=%u name=\"%s\" caller=%#llx\n",
                 flip, op, static_cast<unsigned long long>(cb0),
                 static_cast<unsigned long long>(d->host_tid), ps5::hle_os::thread_tid_of(self),
                 nm.c_str(), static_cast<unsigned long long>(d->pending_caller));
  }
  if (flip >= 805U && op >= 4U) {
    static std::atomic<bool> s_snap_started{false};
    if (!s_snap_started.exchange(true, std::memory_order_acq_rel)) {
      std::thread([]() noexcept {
        ::sleep(5U);
        ps5::hle_os::dump_ui_thread_snapshot("t+5s", "/tmp/ui-thread-diag-t5.txt");
        ::sleep(5U);
        ps5::hle_os::dump_ui_thread_snapshot("t+10s", "/tmp/ui-thread-diag-t10.txt");
      }).detach();
    }
  }
}

// gemini 33d (Claude Round 117 item 4): report in-flight file reads / APR / AMM jobs at arm frame.
extern "C" void ps5_hle_dump_inflight_io(std::uint32_t flip, const char* tag) noexcept {
  auto* sync = ps5::hle_os::g_last_sync_table_ptr.load(std::memory_order_acquire);
  const std::uint32_t kr_in = ps5::hle_os::g_inflight_kernel_reads.load(std::memory_order_relaxed);
  const std::uint64_t kr_tot = ps5::hle_os::g_total_kernel_reads.load(std::memory_order_relaxed);
  if (sync == nullptr) {
    std::fprintf(stderr, "[r117-io] tag=%s f%u kread_in=%u kread_tot=%llu sync=null\n",
                 tag ? tag : "?", flip, kr_in, static_cast<unsigned long long>(kr_tot));
    return;
  }
  std::size_t apr_out = 0U, apr_pend = 0U, amm_out = 0U, amm_pend = 0U;
  bool apr_run = false, amm_run = false;
  {
    std::lock_guard<std::mutex> lk(sync->apr_worker.mu);
    apr_out = sync->apr_worker.outstanding.size();
    apr_pend = sync->apr_worker.pending.size();
    apr_run = sync->apr_worker.running;
  }
  {
    std::lock_guard<std::mutex> lk(sync->amm_worker.mu);
    amm_out = sync->amm_worker.outstanding.size();
    amm_pend = sync->amm_worker.pending.size();
    amm_run = sync->amm_worker.running;
  }
  std::uint32_t io_waits = 0U;
  {
    std::lock_guard<std::mutex> lk(sync->wait_mu);
    for (const auto& [tid, aw] : sync->active_waits) {
      if (aw.kind != nullptr && (std::strstr(aw.kind, "Apr") != nullptr ||
                                 std::strstr(aw.kind, "Ampr") != nullptr ||
                                 std::strstr(aw.kind, "Zlib") != nullptr ||
                                 std::strstr(aw.kind, "Read") != nullptr)) {
        ++io_waits;
      }
    }
  }
  const std::uint64_t ridx = sync->recent_reads_idx.load(std::memory_order_relaxed);
  std::fprintf(stderr,
               "[r117-io] tag=%s f%u kread_in=%u kread_tot=%llu apr=(out=%zu pend=%zu run=%d) amm=(out=%zu pend=%zu run=%d) io_waits=%u apr_reads=%llu\n",
               tag ? tag : "?", flip, kr_in, static_cast<unsigned long long>(kr_tot),
               apr_out, apr_pend, apr_run ? 1 : 0,
               amm_out, amm_pend, amm_run ? 1 : 0,
               io_waits, static_cast<unsigned long long>(ridx));
  const std::uint64_t nshow = std::min<std::uint64_t>(ridx, 4ULL);
  for (std::uint64_t k = 0ULL; k < nshow; ++k) {
    const auto& rn = sync->recent_reads[(ridx - 1ULL - k) & 15ULL];
    std::fprintf(stderr, "[r117-io-recent] #%llu fid=%u off=%#llx sz=%llu done=%zu\n",
                 static_cast<unsigned long long>(k), rn.file_id,
                 static_cast<unsigned long long>(rn.offset),
                 static_cast<unsigned long long>(rn.size), rn.done);
  }
  std::fflush(stderr);
}
