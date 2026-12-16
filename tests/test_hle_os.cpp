#include "ps5/hle_os/stubs.hpp"
#include "ps5/hle_os/agc_register_defaults.hpp"
#include "ps5/hle_os/guest_vm.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/mman.h>
#include <mach/mach_time.h>

namespace {

ps5::hle_os::HleRuntime* g_fiber_test_rt = nullptr;
std::uint64_t g_fiber_a_va = 0ULL;
std::uint64_t g_fiber_b_va = 0ULL;
std::string g_fiber_trace;

void test_fiber_entry_a(std::uint64_t arg_init, std::uint64_t arg_run) {
  std::uint64_t self = 0ULL;
  (void)g_fiber_test_rt->invoke(ps5::hle_os::HleStubId::FiberGetSelf,
                                reinterpret_cast<std::uintptr_t>(&self));
  if (self != g_fiber_a_va) {
    g_fiber_trace += "ERR_SELF_A";
    return;
  }
  g_fiber_trace += "A1(" + std::to_string(arg_init) + "," + std::to_string(arg_run) + ")->";
  std::uint64_t from_b = 0ULL;
  (void)g_fiber_test_rt->invoke(ps5::hle_os::HleStubId::FiberSwitch, g_fiber_b_va, 200ULL,
                                reinterpret_cast<std::uintptr_t>(&from_b));
  g_fiber_trace += "A2(" + std::to_string(from_b) + ")";
}

void test_fiber_entry_b(std::uint64_t arg_init, std::uint64_t arg_run) {
  g_fiber_trace += "B1(" + std::to_string(arg_init) + "," + std::to_string(arg_run) + ")->";
  std::uint64_t resume_arg = 0ULL;
  (void)g_fiber_test_rt->invoke(ps5::hle_os::HleStubId::FiberReturnToThread, 300ULL,
                                reinterpret_cast<std::uintptr_t>(&resume_arg));
  g_fiber_trace += "B2(" + std::to_string(resume_arg) + ")->";
  (void)g_fiber_test_rt->invoke(ps5::hle_os::HleStubId::FiberSwitch, g_fiber_a_va, 500ULL, 0ULL);
}

}  // namespace

int main() {
  (void)setenv("PS5_SYNC_COUNTERS", "1", 1);
  ps5::hle_os::HleRuntime runtime;
  if (runtime.initialize() != ps5::hle_os::kOrbisOk) {
    std::fprintf(stderr, "HleRuntime::initialize failed\n");
    return 1;
  }

  const auto dmem = runtime.libkernel.allocate_direct_memory(65536, 16384);
  if (!dmem.has_value() || (dmem->phys_addr & 16383ULL) != 0) {
    std::fprintf(stderr, "allocate_direct_memory failed or misaligned\n");
    return 1;
  }

  if (runtime.video_out.register_buffers(1, 2, 1920, 1080) != ps5::hle_os::kOrbisOk ||
      runtime.video_out.submit_flip(1, 1) != ps5::hle_os::kOrbisOk ||
      runtime.video_out.flip_count() != 1 ||
      runtime.video_out.active_buffer_index() != 1) {
    std::fprintf(stderr, "VideoOutStub flip checks failed\n");
    return 1;
  }

  runtime.pad.set_synthetic_buttons(0x0040U);
  const auto pad_state = runtime.pad.read_state(1);
  if (!pad_state.has_value() || pad_state->buttons != 0x0040U) {
    std::fprintf(stderr, "PadStub read_state failed\n");
    return 1;
  }

  const auto sdk_stub = runtime.resolve_nid("libkernel", 0x0F4B5A1200000001ULL);
  if (!sdk_stub.has_value()) {
    std::fprintf(stderr, "Failed to resolve libkernel SDK version NID\n");
    return 1;
  }
  const auto sdk_ver = runtime.invoke(*sdk_stub);
  if (!sdk_ver.has_value() || *sdk_ver != 0x05000000LL) {
    std::fprintf(stderr, "Unexpected SDK version from NID dispatch\n");
    return 1;
  }

  const auto missing = runtime.resolve_nid("libkernel", 0xDEADBEEFCAFEBABEULL);
  if (missing.has_value() || missing.error() != ps5::hle_os::HleError::UnknownNid) {
    std::fprintf(stderr, "Expected UnknownNid error\n");
    return 1;
  }

  // Verify real PS5 SHA-1 NID computation matches Prospero import NIDs
  if (ps5::hle_os::compute_ps5_nid("sceVideoOutOpen") != 0x529dfa3d393af3b1ULL ||
      ps5::hle_os::compute_ps5_nid("sceSysmoduleLoadModule") != 0x83c70cdfd11467aaULL ||
      ps5::hle_os::compute_ps5_nid("pthread_mutex_lock") != 0xec7d224ce7224cbaULL) {
    std::fprintf(stderr, "Real PS5 SHA-1 NID computation mismatch\n");
    return 1;
  }
  const auto freq_stub =
      runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelGetProcessTimeCounterFrequency"));
  const char* cu_env = std::getenv("PS5_CLOCK_UNIFY");
  const std::int64_t expected_ptcf = (cu_env != nullptr && cu_env[0] == '1') ? 1600000000LL : 1000000LL;
  if (!freq_stub.has_value() || runtime.invoke(*freq_stub) != expected_ptcf) {
    std::fprintf(stderr, "Failed to resolve/invoke sceKernelGetProcessTimeCounterFrequency NID\n");
    return 1;
  }

  // Verify 1FGvU0i9saQ (0xd451af5348bdb1a4) = scePthreadMutexattrSetprotocol
  if (ps5::hle_os::compute_ps5_nid("scePthreadMutexattrSetprotocol") != 0xd451af5348bdb1a4ULL) {
    std::fprintf(stderr, "scePthreadMutexattrSetprotocol NID mismatch\n");
    return 1;
  }
  const auto mutexattr_init_stub =
      runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("scePthreadMutexattrInit"));
  const auto mutexattr_proto_stub =
      runtime.resolve_nid("libkernel", 0xd451af5348bdb1a4ULL);
  if (!mutexattr_init_stub.has_value() || !mutexattr_proto_stub.has_value()) {
    std::fprintf(stderr, "Failed to resolve mutexattr NIDs\n");
    return 1;
  }
  runtime.host_pointers_valid = true;
  std::uint64_t mutexattr = 0;
  const auto einval = static_cast<std::int64_t>(ps5::hle_os::kSceKernelErrorEinval);
  // Null attr or null *attr -> EINVAL; invalid protocol (-1 / 3) -> EINVAL
  if (runtime.invoke(*mutexattr_proto_stub, 0ULL, 1ULL) != einval ||
      runtime.invoke(*mutexattr_proto_stub, reinterpret_cast<std::uint64_t>(&mutexattr), 1ULL) != einval ||
      runtime.invoke(*mutexattr_init_stub, reinterpret_cast<std::uint64_t>(&mutexattr)) != ps5::hle_os::kOrbisOk ||
      mutexattr == 0ULL ||
      runtime.invoke(*mutexattr_proto_stub, reinterpret_cast<std::uint64_t>(&mutexattr), 3ULL) != einval ||
      runtime.invoke(*mutexattr_proto_stub, reinterpret_cast<std::uint64_t>(&mutexattr),
                     static_cast<std::uint64_t>(-1LL)) != einval ||
      runtime.invoke(*mutexattr_proto_stub, reinterpret_cast<std::uint64_t>(&mutexattr), 0ULL) != ps5::hle_os::kOrbisOk ||
      runtime.invoke(*mutexattr_proto_stub, reinterpret_cast<std::uint64_t>(&mutexattr), 1ULL) != ps5::hle_os::kOrbisOk ||
      runtime.invoke(*mutexattr_proto_stub, reinterpret_cast<std::uint64_t>(&mutexattr), 2ULL) != ps5::hle_os::kOrbisOk) {
    std::fprintf(stderr, "scePthreadMutexattrSetprotocol validation checks failed\n");
    return 1;
  }

  const auto proc_param_stub = runtime.resolve_nid("libkernel", 0xf79f6aadaccf22b8ULL);
  const auto pthread_self_stub = runtime.resolve_nid("libkernel", 0x688f8e782cfcc6b4ULL);
  const auto errno_stub = runtime.resolve_nid("libkernel", 0xf41703ca43e6a352ULL);
  if (!proc_param_stub.has_value() || !pthread_self_stub.has_value() || !errno_stub.has_value() ||
      runtime.invoke(*proc_param_stub).value_or(0) == 0 ||
      runtime.invoke(*pthread_self_stub).value_or(0) == 0 ||
      runtime.invoke(*errno_stub).value_or(0) == 0) {
    std::fprintf(stderr, "sceKernelGetProcParam / scePthreadSelf / __error NID checks failed\n");
    return 1;
  }

  // Verify libSceAmpr AMM virtual address range and positive-handle Net/Ssl/Http stubs.
  if (ps5::hle_os::compute_ps5_nid("sceAmprAmmGetVirtualAddressRanges") != 0xc24411f7ec5314a6ULL) {
    std::fprintf(stderr, "sceAmprAmmGetVirtualAddressRanges NID mismatch\n");
    return 1;
  }
  const auto ampr_va_stub = runtime.resolve_nid(
      "libSceAmpr", ps5::hle_os::compute_ps5_nid("sceAmprAmmGetVirtualAddressRanges"));
  const auto net_pool_stub =
      runtime.resolve_nid("libSceNet", ps5::hle_os::compute_ps5_nid("sceNetPoolCreate"));
  if (!ampr_va_stub.has_value() || !net_pool_stub.has_value()) {
    std::fprintf(stderr, "Expected libSceAmpr / libSceNet stubs to resolve\n");
    return 1;
  }
  std::uint64_t ampr_ranges[8] = {};
  const auto ampr_res = runtime.invoke(*ampr_va_stub,
      reinterpret_cast<std::uintptr_t>(&ampr_ranges[0]),
      reinterpret_cast<std::uintptr_t>(&ampr_ranges[2]),
      reinterpret_cast<std::uintptr_t>(&ampr_ranges[4]),
      reinterpret_cast<std::uintptr_t>(&ampr_ranges[6]));
  const auto net_pool_res = runtime.invoke(*net_pool_stub);
  if (!ampr_res.has_value() || *ampr_res != 0 ||
      ampr_ranges[0] == 0ULL || ampr_ranges[2] <= ampr_ranges[0] ||
      ampr_ranges[2] != ampr_ranges[4] || ampr_ranges[6] <= ampr_ranges[4] ||
      ampr_ranges[1] != 0ULL || ampr_ranges[3] != 0ULL ||
      ampr_ranges[5] != 0ULL || ampr_ranges[7] != 0ULL ||
      !net_pool_res.has_value() || *net_pool_res <= 0) {
    std::fprintf(stderr, "libSceAmpr / libSceNet HLE behavior check failed\n");
    return 1;
  }
  const auto ampr_give = runtime.resolve_nid("libSceAmpr", 0x434ec9ed7a6f86b5ULL);
  std::uint64_t direct_offset = 0;
  const auto offset_ptr = reinterpret_cast<std::uintptr_t>(&direct_offset);
  if (!ampr_give || runtime.invoke(*ampr_give, 0, 0x200000000ULL, 0, 0x4000, 1, offset_ptr)
                        .value_or(0) != ps5::hle_os::kSceKernelErrorEinval ||
      runtime.invoke(*ampr_give, 0, 0x200000000ULL, 0x4000, 0x4000, 1, offset_ptr)
          .value_or(-1) != 0 ||
      direct_offset == 0 || (direct_offset & 0x3fff) != 0) {
    std::fprintf(stderr, "AMM direct memory allocation returned an invalid result\n");
    return 1;
  }

  // An allocation can be mapped at two VM addresses. Writes must reach the
  // same underlying pages, and a conflicting fixed reservation must fail.
  using VmId = ps5::hle_os::HleStubId;
  std::uint64_t physical = 0, first = 0, second = 0;
  auto ptr = [](auto& value) { return reinterpret_cast<std::uintptr_t>(&value); };
  if (runtime.invoke(VmId::KernelAllocateDirectMemory, 0, 8ULL << 30,
                     0x8000, 0x4000, 12, ptr(physical)) != 0 ||
      runtime.invoke(VmId::KernelReserveVirtualRange, ptr(first), 0x4000, 0, 0x4000) != 0 ||
      runtime.invoke(VmId::KernelReserveVirtualRange, ptr(first), 0x4000, 0x10, 0x4000) == 0 ||
      runtime.invoke(VmId::KernelMapDirectMemory, ptr(first), 0x4000, 3, 0x10, physical + 0x4000, 0) != 0 ||
      runtime.invoke(VmId::KernelMapDirectMemory, ptr(second), 0x4000, 3, 0, physical + 0x4000, 0) != 0 ||
      first == second) {
    std::fprintf(stderr, "Direct memory reservation or alias creation failed\n");
    return 1;
  }
  *reinterpret_cast<volatile std::uint32_t*>(first) = 0x21575350;
  if (*reinterpret_cast<volatile std::uint32_t*>(second) != 0x21575350 ||
      runtime.invoke(VmId::KernelMapDirectMemory, ptr(second), 0x8000, 3, 0x10, physical + 0x4000, 0) == 0) {
    std::fprintf(stderr, "Direct memory alias or bounds check failed\n");
    return 1;
  }

  char temp_dir[] = "/tmp/ps5-app0-XXXXXX";
  if (!mkdtemp(temp_dir)) return 1;
  const std::filesystem::path directory(temp_dir);
  struct Cleanup {
    std::filesystem::path directory;
    ~Cleanup() { std::error_code ec; std::filesystem::remove_all(directory, ec); }
  } cleanup{directory};
  const auto file = directory / "settings";
  std::FILE* stream = std::fopen(file.c_str(), "wb");
  if (!stream) return 1;
  std::fputs("abcdef", stream);
  std::fclose(stream);
  if (symlink(file.c_str(), (directory / "alias").c_str()) != 0 ||
      !runtime.app_files.mount(temp_dir)) return 1;
  using Id = ps5::hle_os::HleStubId;
  {
    const auto nid = ps5::hle_os::compute_ps5_nid("fixtureFunction");
    runtime.register_module_exports("/app0/eboot.bin", {{nid, 0x1234}});
    runtime.register_module_exports("/app0/settings", {{nid, 0x5678}});
    std::filesystem::create_directory(directory / "subdir");
    std::filesystem::copy_file(file, directory / "subdir/settings");
    const auto load = [&](const char* path) {
      return runtime.invoke(Id::KernelLoadStartModule, reinterpret_cast<std::uintptr_t>(path)).value_or(-1);
    };
    const auto handle = load("/app0/./settings");
    std::uint64_t result = 0;
    const auto output = reinterpret_cast<std::uintptr_t>(&result);
    const auto lookup = [&](std::uint64_t module, const char* name, std::uintptr_t out) {
      return runtime.invoke(Id::KernelDlsym, module, reinterpret_cast<std::uintptr_t>(name), out);
    };
    constexpr auto esrch = static_cast<std::int32_t>(0x80020003U);
    constexpr auto efault = static_cast<std::int32_t>(0x8002000eU);
    if (handle <= 0 || load("/app0/settings") != handle || load("/app0/subdir/settings") >= 0 ||
        load("/app0/missing") >= 0 || lookup(0, "fixtureFunction", output) != 0 || result != 0x1234 ||
        lookup(handle, "fixtureFunction", output) != 0 || result != 0x5678 ||
        lookup(handle, "absent", output) != esrch || lookup(999, "fixtureFunction", output) != esrch ||
        lookup(handle, nullptr, output) != efault || lookup(handle, "fixtureFunction", 1) != efault ||
        result != 0x5678) {
      std::fprintf(stderr, "Module handle, scoped export or bad address check failed\n");
      return 1;
    }
    std::array<std::uint8_t, 0x161> info{};
    const std::uint64_t info_size = 0x160;
    std::memcpy(info.data(), &info_size, sizeof(info_size));
    info.back() = 0x7e;
    if (runtime.invoke(Id::KernelGetModuleInfo, handle, reinterpret_cast<std::uintptr_t>(info.data())) != 0 ||
        std::strcmp(reinterpret_cast<const char*>(info.data() + 8), "settings") != 0 || info.back() != 0x7e) {
      std::fprintf(stderr, "Module info did not match the lookup handle or ABI size\n");
      return 1;
    }
    const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    auto* pages = static_cast<char*>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
                                          MAP_PRIVATE | MAP_ANON, -1, 0));
    if (pages == MAP_FAILED || mprotect(pages + page, page, PROT_NONE) != 0) return 1;
    constexpr char symbol[] = "fixtureFunction";
    auto* end_name = pages + page - sizeof(symbol);
    std::memcpy(end_name, symbol, sizeof(symbol));
    const bool found = lookup(handle, end_name, output) == 0 && result == 0x5678;
    pages[page - 1] = 'x';
    const bool unterminated = lookup(handle, end_name, output) == efault;
    munmap(pages, 2 * page);
    if (!found || !unterminated) {
      std::fprintf(stderr, "A symbol at the end of a readable page was handled incorrectly\n");
      return 1;
    }
  }
  {
    mach_timebase_info_data_t scale{};
    mach_timebase_info(&scale);
    const auto microseconds = [&](std::uint64_t ticks) {
      return static_cast<std::uint64_t>(static_cast<unsigned __int128>(ticks) * scale.numer /
                                        scale.denom / 1000);
    };
    const auto before = microseconds(mach_absolute_time());
    const auto guest_time = runtime.invoke(Id::KernelGetProcessTime).value_or(-1);
    const auto after = microseconds(mach_absolute_time());
    if (guest_time < 0 || static_cast<std::uint64_t>(guest_time) < before ||
        static_cast<std::uint64_t>(guest_time) > after) {
      std::fprintf(stderr, "Guest clock is outside the host microsecond interval\n");
      return 1;
    }
  }
  auto open_guest = [&](const char* path, unsigned flags = 0) {
    return runtime.invoke(Id::KernelOpen, reinterpret_cast<std::uintptr_t>(path), flags).value_or(-1);
  };
  const auto fd = open_guest("/app0/settings");
  char buffer[4] = {};
  auto dest = reinterpret_cast<std::uintptr_t>(buffer);
  if (fd < 3 || open_guest("/app0/../settings") >= 0 || open_guest("/app0/alias") >= 0 ||
      open_guest("/app0/settings", 1) >= 0 || open_guest("/etc/hosts") >= 0 ||
      runtime.invoke(Id::PosixLseek, fd, 0, SEEK_END) != 6 ||
      runtime.invoke(Id::KernelLseek, fd, 1, SEEK_SET) != 1 ||
      runtime.invoke(Id::KernelPread, fd, dest, 2, 4) != 2 || std::strcmp(buffer, "ef") != 0 ||
      runtime.invoke(Id::KernelRead, fd, dest, 3) != 3 || std::strcmp(buffer, "bcd") != 0 ||
      runtime.invoke(Id::KernelClose, fd) != 0 || runtime.invoke(Id::PosixClose, fd) != -1 ||
      runtime.invoke(Id::KernelRead, fd, dest, 1).value_or(0) >= 0) {
    std::fprintf(stderr, "Read-only /app0 file operations failed\n");
    return 1;
  }

  const std::uint64_t t0 = runtime.libkernel.get_process_time_us();
  const std::uint64_t t1 = runtime.libkernel.get_process_time_us();
  if (t0 == 0ULL || t1 < t0) {
    std::fprintf(stderr, "get_process_time_us monotonic check failed\n");
    return 1;
  }

  // Verify KernelPthreadCreate rejects null pointers and populates ScePthreadStubBlock
  std::uint64_t created_pthread = 0ULL;
  if (runtime.invoke(Id::KernelPthreadCreate, 0ULL, 0ULL, 0ULL, 0ULL) != einval ||
      runtime.invoke(Id::KernelPthreadCreate, reinterpret_cast<std::uintptr_t>(&created_pthread),
                     0ULL, 0ULL, 0ULL) != ps5::hle_os::kOrbisOk ||
      created_pthread == 0ULL) {
    std::fprintf(stderr, "KernelPthreadCreate check failed\n");
    return 1;
  }
  std::uint32_t created_tid = 0U;
  std::memcpy(&created_tid, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(created_pthread)),
              sizeof(created_tid));
  if (created_tid < 100002U) {
    std::fprintf(stderr, "KernelPthreadCreate unexpected tid\n");
    return 1;
  }

  // Verify dynamic TLS registration and __tls_get_addr NID dispatch across threads
  const auto tls_stub =
      runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("__tls_get_addr"));
  if (!tls_stub.has_value()) {
    std::fprintf(stderr, "Failed to resolve __tls_get_addr NID\n");
    return 1;
  }
  const std::vector<std::uint8_t> tls_init = {0x11U, 0x22U, 0x33U, 0x44U};
  const std::uint64_t tls_mod_id = runtime.register_tls_module(tls_init, 0x80U, 16U);
  struct GuestTlsIndex {
    std::uint64_t mod_id;
    std::uint64_t offset;
  } tls_idx{tls_mod_id, 0x10ULL};
  const std::uint64_t main_tls =
      static_cast<std::uint64_t>(runtime.invoke(*tls_stub, reinterpret_cast<std::uintptr_t>(&tls_idx)).value_or(0));
  GuestTlsIndex tls_idx0{tls_mod_id, 0ULL};
  const std::uint64_t main_tls0 =
      static_cast<std::uint64_t>(runtime.invoke(*tls_stub, reinterpret_cast<std::uintptr_t>(&tls_idx0)).value_or(0));
  if (tls_mod_id == 0ULL || main_tls == 0ULL || main_tls0 == 0ULL || main_tls != main_tls0 + 0x10ULL ||
      std::memcmp(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(main_tls0)), tls_init.data(),
                  tls_init.size()) != 0) {
    std::fprintf(stderr, "Main-thread __tls_get_addr validation failed\n");
    return 1;
  }
  std::uint64_t worker_tls0 = 0ULL;
  bool worker_data_ok = false;
  std::thread([&]() {
    worker_tls0 =
        static_cast<std::uint64_t>(runtime.invoke(*tls_stub, reinterpret_cast<std::uintptr_t>(&tls_idx0)).value_or(0));
    worker_data_ok =
        worker_tls0 != 0ULL &&
        std::memcmp(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(worker_tls0)), tls_init.data(),
                    tls_init.size()) == 0;
  }).join();
  if (!worker_data_ok || worker_tls0 == main_tls0) {
    std::fprintf(stderr, "Worker-thread __tls_get_addr isolation failed\n");
    return 1;
  }

  // Verify libSceAgc PM4 Dispatch + ReleaseMem builder and DCB fence execution
  if (ps5::hle_os::get_agc_register_defaults(13U, false, false) == nullptr ||
      runtime.invoke(Id::AgcGetRegisterDefaults).value_or(0) == 0) {
    std::fprintf(stderr, "AgcGetRegisterDefaults failed\n");
    return 1;
  }
  struct TestAgcCommandBuffer {
    std::uint32_t* bottom;
    std::uint32_t* top;
    std::uint32_t* cursor_up;
    std::uint32_t* cursor_down;
    void* callback;
    void* user_data;
    std::uint32_t reserved_dw;
  };
  std::array<std::uint32_t, 64> dcb_buf{};
  TestAgcCommandBuffer cb{
      .bottom = dcb_buf.data(),
      .top = dcb_buf.data() + dcb_buf.size(),
      .cursor_up = dcb_buf.data(),
      .cursor_down = dcb_buf.data() + dcb_buf.size(),
      .callback = nullptr,
      .user_data = nullptr,
      .reserved_dw = 0U,
  };
  const std::uintptr_t cb_va = reinterpret_cast<std::uintptr_t>(&cb);
  std::uint64_t fence_word = 0ULL;
  const std::uint64_t fence_va = reinterpret_cast<std::uintptr_t>(&fence_word);
  const std::array<std::uint64_t, 2> release_stack_args = {0x02ULL, 0xDEADBEEFCAFE1234ULL};
  runtime.guest_stack_args = release_stack_args.data();
  (void)runtime.invoke(Id::AgcCbDispatch, cb_va, 4ULL, 1ULL, 1ULL, 0ULL);
  (void)runtime.invoke(Id::AgcCbReleaseMem, cb_va, 0ULL, 0ULL, 0ULL, 0ULL, fence_va);
  runtime.guest_stack_args = nullptr;
  const std::uint32_t written_dwords = static_cast<std::uint32_t>(cb.cursor_up - cb.bottom);
  struct TestAgcDcbPacket {
    std::uint64_t addr;
    std::uint32_t dw_num;
    std::uint32_t flags;
  } dcb_pkt{
      .addr = reinterpret_cast<std::uintptr_t>(dcb_buf.data()),
      .dw_num = written_dwords,
      .flags = 0U,
  };
  if (written_dwords == 0U ||
      runtime.invoke(Id::AgcSubmitDcbPacket, reinterpret_cast<std::uintptr_t>(&dcb_pkt)).value_or(-1) !=
          ps5::hle_os::kOrbisOk ||
      fence_word != 0xDEADBEEFCAFE1234ULL || runtime.agc.dcb_submissions() != 1ULL) {
    std::fprintf(stderr, "libSceAgc DCB build/submit/RELEASE_MEM check failed\n");
    return 1;
  }

  // Verify libSceFiber initialization, Run, Switch, ReturnToThread, resume, and Finalize
  {
    std::array<std::uint64_t, 32> fiber_a_obj{};
    std::array<std::uint64_t, 32> fiber_b_obj{};
    alignas(16) std::array<std::uint8_t, 65536> fiber_a_stack{};
    alignas(16) std::array<std::uint8_t, 65536> fiber_b_stack{};
    g_fiber_test_rt = &runtime;
    g_fiber_a_va = reinterpret_cast<std::uintptr_t>(fiber_a_obj.data());
    g_fiber_b_va = reinterpret_cast<std::uintptr_t>(fiber_b_obj.data());
    g_fiber_trace.clear();
    if (runtime.invoke(Id::FiberInitialize, g_fiber_a_va, 0ULL,
                       reinterpret_cast<std::uintptr_t>(&test_fiber_entry_a), 10ULL,
                       reinterpret_cast<std::uintptr_t>(fiber_a_stack.data()),
                       fiber_a_stack.size()).value_or(-1) != ps5::hle_os::kOrbisOk ||
        runtime.invoke(Id::FiberInitialize, g_fiber_b_va, 0ULL,
                       reinterpret_cast<std::uintptr_t>(&test_fiber_entry_b), 20ULL,
                       reinterpret_cast<std::uintptr_t>(fiber_b_stack.data()),
                       fiber_b_stack.size()).value_or(-1) != ps5::hle_os::kOrbisOk) {
      std::fprintf(stderr, "libSceFiber initialization check failed\n");
      return 1;
    }
    std::uint64_t from_fiber = 0ULL;
    if (runtime.invoke(Id::FiberRun, g_fiber_a_va, 100ULL,
                       reinterpret_cast<std::uintptr_t>(&from_fiber)).value_or(-1) !=
            ps5::hle_os::kOrbisOk ||
        from_fiber != 300ULL) {
      std::fprintf(stderr, "libSceFiber FiberRun/ReturnToThread check failed\n");
      return 1;
    }
    if (runtime.invoke(Id::FiberRun, g_fiber_b_va, 400ULL,
                       reinterpret_cast<std::uintptr_t>(&from_fiber)).value_or(-1) !=
            ps5::hle_os::kOrbisOk ||
        from_fiber != 0ULL) {
      std::fprintf(stderr, "libSceFiber resume/auto-return check failed\n");
      return 1;
    }
    if (g_fiber_trace != "A1(10,100)->B1(20,200)->B2(400)->A2(500)" ||
        runtime.invoke(Id::FiberFinalize, g_fiber_a_va).value_or(-1) != ps5::hle_os::kOrbisOk ||
        runtime.invoke(Id::FiberFinalize, g_fiber_b_va).value_or(-1) != ps5::hle_os::kOrbisOk) {
      std::fprintf(stderr, "libSceFiber trace/finalize check failed: %s\n", g_fiber_trace.c_str());
      return 1;
    }
  }

  // Verify KernelCreateSema / Poll / Wait / Signal / Delete + timeout
  {
    std::uint64_t sema = 0ULL;
    if (runtime.invoke(Id::KernelCreateSema, reinterpret_cast<std::uintptr_t>(&sema), 0ULL, 0ULL,
                       0ULL, 2ULL).value_or(-1) != ps5::hle_os::kOrbisOk ||
        sema == 0ULL) {
      std::fprintf(stderr, "KernelCreateSema failed\n");
      return 1;
    }
    if (runtime.invoke(Id::KernelPollSema, sema, 1ULL).value_or(0) !=
        static_cast<std::int64_t>(static_cast<std::int32_t>(0x80020010U))) {
      std::fprintf(stderr, "KernelPollSema empty check failed\n");
      return 1;
    }
    std::uint32_t short_timeout_us = 1000U;
    if (runtime.invoke(Id::KernelWaitSema, sema, 1ULL,
                       reinterpret_cast<std::uintptr_t>(&short_timeout_us)).value_or(0) !=
        static_cast<std::int64_t>(static_cast<std::int32_t>(0x8002003cU))) {
      std::fprintf(stderr, "KernelWaitSema timeout check failed\n");
      return 1;
    }
    std::thread signaler([&]() {
      (void)runtime.invoke(Id::KernelSignalSema, sema, 1ULL);
    });
    if (runtime.invoke(Id::KernelWaitSema, sema, 1ULL, 0ULL).value_or(-1) !=
        ps5::hle_os::kOrbisOk) {
      signaler.join();
      std::fprintf(stderr, "KernelWaitSema cross-thread signal failed\n");
      return 1;
    }
    signaler.join();
    if (runtime.invoke(Id::KernelDeleteSema, sema).value_or(-1) != ps5::hle_os::kOrbisOk) {
      std::fprintf(stderr, "KernelDeleteSema failed\n");
      return 1;
    }
  }

  // Verify mutex (recursive + lazy static), condvar, rwlock, TLS keys, clock_gettime, equeue
  {
    std::uint64_t mattr = 0ULL;
    std::uint64_t rec_mtx = 0ULL;
    if (runtime.invoke(Id::KernelPthreadMutexattrInit, reinterpret_cast<std::uintptr_t>(&mattr)).value_or(-1) !=
            ps5::hle_os::kOrbisOk ||
        runtime.invoke(Id::KernelPthreadMutexattrSettype, reinterpret_cast<std::uintptr_t>(&mattr), 2ULL)
                .value_or(-1) != ps5::hle_os::kOrbisOk ||
        runtime.invoke(Id::KernelPthreadMutexInit, reinterpret_cast<std::uintptr_t>(&rec_mtx),
                       reinterpret_cast<std::uintptr_t>(&mattr)).value_or(-1) !=
            ps5::hle_os::kOrbisOk ||
        runtime.invoke(Id::KernelPthreadMutexattrDestroy, reinterpret_cast<std::uintptr_t>(&mattr)).value_or(-1) !=
            ps5::hle_os::kOrbisOk) {
      std::fprintf(stderr, "Recursive mutex setup failed\n");
      return 1;
    }
    if (runtime.invoke(Id::KernelPthreadMutexLock, reinterpret_cast<std::uintptr_t>(&rec_mtx)).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexLock, reinterpret_cast<std::uintptr_t>(&rec_mtx)).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexUnlock, reinterpret_cast<std::uintptr_t>(&rec_mtx)).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexUnlock, reinterpret_cast<std::uintptr_t>(&rec_mtx)).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexDestroy, reinterpret_cast<std::uintptr_t>(&rec_mtx)).value_or(-1) != 0) {
      std::fprintf(stderr, "Recursive mutex lock/unlock/destroy failed\n");
      return 1;
    }

    std::uint64_t try_mtx = 0;
    const auto try_addr = reinterpret_cast<std::uintptr_t>(&try_mtx);
    constexpr auto busy = static_cast<std::int64_t>(static_cast<std::int32_t>(0x80020010U));
    if (runtime.invoke(Id::KernelPthreadMutexTrylock, try_addr) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexTrylock, try_addr) != busy ||
        runtime.invoke(Id::KernelPthreadMutexUnlock, try_addr) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexDestroy, try_addr) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexTrylock, try_addr) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexUnlock, try_addr) != 0 ||
        runtime.invoke(Id::KernelPthreadMutexDestroy, try_addr) != 0) {
      std::fprintf(stderr, "Mutex trylock contention or reuse failed\n");
      return 1;
    }

    std::uint64_t normal_mtx = 0ULL;
    std::uint64_t cond = 0ULL;
    bool ready = false;
    (void)runtime.invoke(Id::KernelPthreadCondInit, reinterpret_cast<std::uintptr_t>(&cond));
    (void)runtime.invoke(Id::KernelPthreadMutexLock, reinterpret_cast<std::uintptr_t>(&normal_mtx));
    if (runtime.invoke(Id::KernelPthreadCondTimedwait, reinterpret_cast<std::uintptr_t>(&cond),
                       reinterpret_cast<std::uintptr_t>(&normal_mtx), 1000ULL).value_or(0) !=
        static_cast<std::int64_t>(static_cast<std::int32_t>(0x8002003cU))) {
      std::fprintf(stderr, "KernelPthreadCondTimedwait timeout check failed\n");
      return 1;
    }
    std::thread cond_waker([&]() {
      (void)runtime.invoke(Id::KernelPthreadMutexLock, reinterpret_cast<std::uintptr_t>(&normal_mtx));
      ready = true;
      (void)runtime.invoke(Id::KernelPthreadCondSignal, reinterpret_cast<std::uintptr_t>(&cond));
      (void)runtime.invoke(Id::KernelPthreadMutexUnlock, reinterpret_cast<std::uintptr_t>(&normal_mtx));
    });
    while (!ready) {
      (void)runtime.invoke(Id::KernelPthreadCondWait, reinterpret_cast<std::uintptr_t>(&cond),
                           reinterpret_cast<std::uintptr_t>(&normal_mtx));
    }
    (void)runtime.invoke(Id::KernelPthreadMutexUnlock, reinterpret_cast<std::uintptr_t>(&normal_mtx));
    cond_waker.join();
    (void)runtime.invoke(Id::KernelPthreadCondDestroy, reinterpret_cast<std::uintptr_t>(&cond));
    (void)runtime.invoke(Id::KernelPthreadMutexDestroy, reinterpret_cast<std::uintptr_t>(&normal_mtx));

    std::uint64_t key = 0ULL;
    if (runtime.invoke(Id::KernelPthreadKeyCreate, reinterpret_cast<std::uintptr_t>(&key)).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelPthreadSetspecific, key, 0x1234ULL).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelPthreadGetspecific, key).value_or(0) != 0x1234LL) {
      std::fprintf(stderr, "KernelPthreadKey main-thread check failed\n");
      return 1;
    }
    std::int64_t worker_spec = -1;
    std::thread([&]() {
      worker_spec = runtime.invoke(Id::KernelPthreadGetspecific, key).value_or(-1);
    }).join();
    if (worker_spec != 0LL) {
      std::fprintf(stderr, "KernelPthreadKey worker isolation check failed\n");
      return 1;
    }

    struct timespec ts {};
    if (runtime.invoke(Id::PosixClockGettime, 13ULL, reinterpret_cast<std::uintptr_t>(&ts)).value_or(-1) != 0 ||
        (ts.tv_sec == 0 && ts.tv_nsec == 0)) {
      std::fprintf(stderr, "PosixClockGettime check failed\n");
      return 1;
    }

    std::uint64_t eq = 0ULL;
    std::array<std::uint8_t, 32> ev{};
    std::int32_t out_n = -1;
    std::uint32_t eq_timo = 500U;
    if (runtime.invoke(Id::KernelCreateEqueue, reinterpret_cast<std::uintptr_t>(&eq)).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelAddUserEvent, eq, 7ULL).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelWaitEqueue, eq, reinterpret_cast<std::uintptr_t>(ev.data()), 1ULL,
                       reinterpret_cast<std::uintptr_t>(&out_n),
                       reinterpret_cast<std::uintptr_t>(&eq_timo)).value_or(0) !=
            static_cast<std::int64_t>(static_cast<std::int32_t>(0x8002003cU)) ||
        out_n != 0 ||
        runtime.invoke(Id::KernelTriggerUserEvent, eq, 7ULL, 0x99ULL).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelWaitEqueue, eq, reinterpret_cast<std::uintptr_t>(ev.data()), 1ULL,
                       reinterpret_cast<std::uintptr_t>(&out_n), 0ULL).value_or(-1) != 0 ||
        out_n != 1 ||
        runtime.invoke(Id::KernelGetEventId, reinterpret_cast<std::uintptr_t>(ev.data())).value_or(0) != 7LL ||
        runtime.invoke(Id::KernelDeleteEqueue, eq).value_or(-1) != 0) {
      std::fprintf(stderr, "KernelEqueue checks failed\n");
      return 1;
    }
  }

  // Verify KernelVirtualQuery
  {
    struct TestVirtualQueryInfo {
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
    static_assert(sizeof(TestVirtualQueryInfo) == 72U);

    TestVirtualQueryInfo info{};
    const auto self_va = reinterpret_cast<std::uintptr_t>(&runtime);
    if (runtime.invoke(Id::KernelVirtualQuery, self_va, 0ULL,
                       reinterpret_cast<std::uintptr_t>(&info), sizeof(info)).value_or(-1) != 0 ||
        info.start > self_va || info.end <= self_va || info.protection == 0) {
      std::fprintf(stderr, "KernelVirtualQuery direct range check failed\n");
      return 1;
    }
    TestVirtualQueryInfo next_info{};
    if (runtime.invoke(Id::KernelVirtualQuery, 0ULL, 1ULL,
                       reinterpret_cast<std::uintptr_t>(&next_info), sizeof(next_info)).value_or(-1) != 0 ||
        next_info.end <= next_info.start) {
      std::fprintf(stderr, "KernelVirtualQuery findNext check failed\n");
      return 1;
    }
  }

  // Verify sceAgcDcbSetFlip, VideoOutGetFlipStatus, and VideoOutIsFlipPending
  {
    std::array<std::uint32_t, 32> flip_buf{};
    TestAgcCommandBuffer flip_cb{
        .bottom = flip_buf.data(),
        .top = flip_buf.data() + flip_buf.size(),
        .cursor_up = flip_buf.data(),
        .cursor_down = flip_buf.data() + flip_buf.size(),
        .callback = nullptr,
        .user_data = nullptr,
        .reserved_dw = 0U,
    };
    const auto flip_pkt = runtime.invoke(Id::AgcDcbSetFlip, reinterpret_cast<std::uintptr_t>(&flip_cb),
                                         1ULL, 0ULL, 1ULL, 0xCAFE1234ULL).value_or(0);
    const std::uint32_t dw = static_cast<std::uint32_t>(flip_cb.cursor_up - flip_cb.bottom);
    if (flip_pkt == 0 || dw != 6U) {
      std::fprintf(stderr, "AgcDcbSetFlip emission check failed\n");
      return 1;
    }
    ps5::hle_os::AgcPm4SubmitSummary summary{};
    ps5::hle_os::agc_execute_pm4_dcb(reinterpret_cast<std::uintptr_t>(flip_buf.data()), dw, &summary);
    if (!summary.has_flip || summary.flip_handle != 1U || summary.flip_arg != 0xCAFE1234LL) {
      std::fprintf(stderr, "agc_execute_pm4_dcb flip parse check failed\n");
      return 1;
    }
    struct TestDcbPkt {
      std::uint64_t addr;
      std::uint32_t dw_num;
      std::uint32_t flags;
    } pkt{reinterpret_cast<std::uintptr_t>(flip_buf.data()), dw, 0U};
    const auto prev_flips = runtime.video_out.flip_count();
    if (runtime.invoke(Id::AgcSubmitDcbPacket, reinterpret_cast<std::uintptr_t>(&pkt)).value_or(-1) != 0) {
      std::fprintf(stderr, "AgcSubmitDcbPacket flip dispatch failed\n");
      return 1;
    }
    struct TestFlipStatus {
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
      std::array<std::uint64_t, 7> reserved3{};
    } flip_status{};
    static_assert(sizeof(TestFlipStatus) == 128U);
    if (runtime.invoke(Id::VideoOutGetFlipStatus, 1ULL,
                       reinterpret_cast<std::uintptr_t>(&flip_status)).value_or(-1) != 0 ||
        flip_status.count != prev_flips + 1ULL || flip_status.flip_arg != 0xCAFE1234LL ||
        runtime.invoke(Id::VideoOutIsFlipPending, 1ULL).value_or(-1) != 0) {
      std::fprintf(stderr, "VideoOut flip status checks failed\n");
      return 1;
    }
  }

  // Verify AMPR base->cb lookup when submitting by mapped command buffer base
  {
    struct TestAmprCb {
      std::uint64_t base = 0ULL;
      std::uint32_t size = 0U;
      std::uint32_t offset = 0U;
      std::uint32_t num_commands = 0U;
      std::uint32_t reserved = 0U;
    } ampr_cb{};
    std::array<std::uint8_t, 256> cmd_storage{};
    const auto cb_va = reinterpret_cast<std::uintptr_t>(&ampr_cb);
    const auto buf_base = reinterpret_cast<std::uintptr_t>(cmd_storage.data());
    std::array<std::uint64_t, 4> amm_ranges{};
    if (runtime.invoke(Id::AmprAmmGetVirtualAddressRanges,
                       reinterpret_cast<std::uintptr_t>(&amm_ranges[0]),
                       reinterpret_cast<std::uintptr_t>(&amm_ranges[1]),
                       reinterpret_cast<std::uintptr_t>(&amm_ranges[2]),
                       reinterpret_cast<std::uintptr_t>(&amm_ranges[3])).value_or(-1) != 0 ||
        amm_ranges[0] == 0ULL) {
      std::fprintf(stderr, "AmprAmmGetVirtualAddressRanges failed\n");
      return 1;
    }
    const std::uint64_t target_va = amm_ranges[0];
    if (runtime.invoke(Id::AmprCommandBufferSetBuffer, cb_va, buf_base, cmd_storage.size()).value_or(-1) != 0 ||
        runtime.invoke(Id::AmprAmmCommandBufferMap, cb_va, target_va, 0x4000ULL, 0ULL, 3ULL).value_or(-1) != 0 ||
        runtime.vm.is_direct_address(target_va) ||
        runtime.invoke(Id::AmprAmmSubmitCommandBuffer, buf_base).value_or(-1) != 0 ||
        !runtime.vm.is_direct_address(target_va)) {
      std::fprintf(stderr, "AMPR base->cb submit lookup check failed\n");
      return 1;
    }
  }

  // Verify FIFO SemaWaiter permit reservation (PollSema cannot steal a waiter's signalled permit)
  {
    std::uint64_t sema_handle = 0ULL;
    if (runtime.invoke(Id::KernelCreateSema, reinterpret_cast<std::uintptr_t>(&sema_handle),
                       0ULL, 0ULL, 0ULL, 4ULL, 0ULL).value_or(-1) != 0 ||
        sema_handle == 0ULL) {
      std::fprintf(stderr, "KernelCreateSema for permit reservation test failed\n");
      return 1;
    }
    std::atomic<bool> waiter_done{false};
    std::atomic<std::int64_t> waiter_rc{-1};
    std::thread waiter([&] {
      std::uint32_t timeout_us = 2000000U;
      waiter_rc.store(
          runtime.invoke(Id::KernelWaitSema, sema_handle, 1ULL,
                         reinterpret_cast<std::uintptr_t>(&timeout_us)).value_or(-1));
      waiter_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (runtime.invoke(Id::KernelSignalSema, sema_handle, 1ULL).value_or(-1) != 0) {
      waiter.join();
      std::fprintf(stderr, "KernelSignalSema failed\n");
      return 1;
    }
    const auto poll_rc = runtime.invoke(Id::KernelPollSema, sema_handle, 1ULL).value_or(0);
    waiter.join();
    if (!waiter_done.load() || waiter_rc.load() != 0 || poll_rc == 0) {
      std::fprintf(stderr, "SemaWaiter permit reservation failed (waiter_rc=%lld poll_rc=%lld)\n",
                   static_cast<long long>(waiter_rc.load()), static_cast<long long>(poll_rc));
      return 1;
    }
    (void)runtime.invoke(Id::KernelDeleteSema, sema_handle);
  }

  // grokie fix (d): WaitSema(need > max) and SignalSema overflow past max return EINVAL
  // (instead of blocking forever / silently clamping), and leave the count untouched.
  {
    const auto einval = static_cast<std::int64_t>(ps5::hle_os::kSceKernelErrorEinval);
    std::uint64_t sema_handle = 0ULL;
    if (runtime.invoke(Id::KernelCreateSema, reinterpret_cast<std::uintptr_t>(&sema_handle),
                       0ULL, 0ULL, 1ULL, 2ULL, 0ULL).value_or(-1) != 0 ||
        sema_handle == 0ULL) {
      std::fprintf(stderr, "KernelCreateSema for EINVAL test failed\n");
      return 1;
    }
    std::uint32_t timeout_us = 1000U;
    if (runtime.invoke(Id::KernelWaitSema, sema_handle, 3ULL,
                       reinterpret_cast<std::uintptr_t>(&timeout_us)).value_or(0) != einval) {
      std::fprintf(stderr, "KernelWaitSema need>max did not return EINVAL\n");
      return 1;
    }
    if (runtime.invoke(Id::KernelSignalSema, sema_handle, 2ULL).value_or(0) != einval) {
      std::fprintf(stderr, "KernelSignalSema overflow did not return EINVAL\n");
      return 1;
    }
    // Count must still be exactly 1: one poll succeeds, the next is EBUSY.
    if (runtime.invoke(Id::KernelPollSema, sema_handle, 1ULL).value_or(-1) != 0 ||
        runtime.invoke(Id::KernelPollSema, sema_handle, 1ULL).value_or(0) == 0) {
      std::fprintf(stderr, "Sema count changed by rejected signal\n");
      return 1;
    }
    if (runtime.invoke(Id::KernelSignalSema, sema_handle, 2ULL).value_or(-1) != 0) {
      std::fprintf(stderr, "KernelSignalSema up to max failed\n");
      return 1;
    }
    (void)runtime.invoke(Id::KernelDeleteSema, sema_handle);
  }

  // Verify sceVideoOutSubmitChangeBufferAttribute2 (HuViW4HnrOw) dynamic resolution update
  {
    const auto nid = ps5::hle_os::compute_ps5_nid("sceVideoOutSubmitChangeBufferAttribute2");
    const auto resolved = runtime.resolve_nid("libSceVideoOut", nid);
    if (!resolved.has_value() || *resolved != Id::VideoOutSubmitChangeBufferAttribute2) {
      std::fprintf(stderr, "sceVideoOutSubmitChangeBufferAttribute2 NID resolve failed\n");
      return 1;
    }
    struct TestBufAddr {
      std::uint64_t data;
      std::uint64_t metadata;
      std::uint64_t reserved[2];
    };
    struct TestBufAttr2 {
      std::uint32_t reserved0 = 0U;
      std::uint32_t tiling_mode = 0U;
      std::uint32_t aspect_ratio = 0U;
      std::uint32_t width = 3840U;
      std::uint32_t height = 2160U;
      std::uint32_t pitch_in_pixel = 3840U;
      std::uint64_t option = 0ULL;
      std::uint64_t pixel_format = 0x8100000022000000ULL;
    };
    TestBufAddr bufs[2]{{0x7127ee0000ULL, 0ULL, {0ULL, 0ULL}},
                        {0x7129ee0000ULL, 0ULL, {0ULL, 0ULL}}};
    TestBufAttr2 attr_4k{};
    if (runtime.invoke(Id::VideoOutRegisterBuffers2, 1ULL, 0ULL, 0ULL,
                       reinterpret_cast<std::uintptr_t>(bufs), 2ULL,
                       reinterpret_cast<std::uintptr_t>(&attr_4k)).value_or(-1) != 0) {
      std::fprintf(stderr, "VideoOutRegisterBuffers2 setup failed\n");
      return 1;
    }
    TestBufAttr2 attr_1440p{};
    attr_1440p.width = 2560U;
    attr_1440p.height = 1440U;
    attr_1440p.pitch_in_pixel = 3840U;
    if (runtime.invoke(Id::VideoOutSubmitChangeBufferAttribute2, 1ULL, 0ULL,
                       reinterpret_cast<std::uintptr_t>(&attr_1440p), 0ULL).value_or(-1) != 0) {
      std::fprintf(stderr, "VideoOutSubmitChangeBufferAttribute2 invoke failed\n");
      return 1;
    }
    const auto slot0 = runtime.video_out.buffer_slot(0U);
    const auto slot1 = runtime.video_out.buffer_slot(1U);
    if (slot0.width != 2560U || slot0.height != 1440U || slot0.addr != 0x7127ee0000ULL ||
        slot1.width != 2560U || slot1.height != 1440U || slot1.addr != 0x7129ee0000ULL) {
      std::fprintf(stderr, "VideoOutSubmitChangeBufferAttribute2 slot update mismatch\n");
      return 1;
    }
  }

  // Verify libSceAgc indirect-draw and index-buffer DCB builders
  {
    const char* agc_syms[] = {
        "sceAgcDcbSetBaseIndirectArgs", "sceAgcDcbDrawIndirect",
        "sceAgcDcbSetIndexBuffer",      "sceAgcDcbDrawIndirectMulti",
        "sceAgcDcbDrawIndexIndirectMulti", "sceAgcDcbDrawIndexOffset",
        "sceAgcCreatePrimState",
    };
    for (const char* sym : agc_syms) {
      if (!runtime.resolve_nid("libSceAgc", ps5::hle_os::compute_ps5_nid(sym)).has_value()) {
        std::fprintf(stderr, "libSceAgc NID resolve failed for %s\n", sym);
        return 1;
      }
    }
    struct TestAgcCb {
      std::uint32_t* bottom;
      std::uint32_t* top;
      std::uint32_t* cursor_up;
      std::uint32_t* cursor_down;
      void* callback;
      void* user_data;
      std::uint32_t reserved_dw;
    };
    std::array<std::uint32_t, 128> dcb_buf{};
    TestAgcCb cb{dcb_buf.data(), dcb_buf.data() + dcb_buf.size(), dcb_buf.data(), nullptr,
                 nullptr, nullptr, 0U};
    const auto cb_va = reinterpret_cast<std::uintptr_t>(&cb);
    const std::uint64_t stack_mod[1] = {0ULL};
    const auto* prev_stack = ps5::hle_os::HleRuntime::swap_thread_guest_stack_args(stack_mod);
    const auto p_base =
        runtime.invoke(Id::AgcDcbSetBaseIndirectArgs, cb_va, 0ULL, 0x7100100000ULL).value_or(0);
    const auto p_idx =
        runtime.invoke(Id::AgcDcbSetIndexBuffer, cb_va, 0x7100200000ULL).value_or(0);
    const auto p_cnt = runtime.invoke(Id::AgcDcbSetIndexCount, cb_va, 120U).value_or(0);
    const auto p_di = runtime.invoke(Id::AgcDcbDrawIndirect, cb_va, 0x40ULL, 0ULL).value_or(0);
    const auto p_dii =
        runtime.invoke(Id::AgcDcbDrawIndexIndirect, cb_va, 0x80ULL, 0ULL).value_or(0);
    const auto p_dim = runtime.invoke(Id::AgcDcbDrawIndirectMulti, cb_va, 0xC0ULL, 0ULL, 4ULL,
                                      0ULL, 16ULL).value_or(0);
    const auto p_diim = runtime.invoke(Id::AgcDcbDrawIndexIndirectMulti, cb_va, 0x100ULL, 0ULL,
                                       3ULL, 0ULL, 20ULL).value_or(0);
    const auto p_dio =
        runtime.invoke(Id::AgcDcbDrawIndexOffset, cb_va, 12ULL, 36ULL, 0ULL).value_or(0);
    (void)ps5::hle_os::HleRuntime::swap_thread_guest_stack_args(prev_stack);
    const auto dwords = static_cast<std::uint32_t>(cb.cursor_up - dcb_buf.data());
    if (p_base == 0 || p_idx == 0 || p_cnt == 0 || p_di == 0 || p_dii == 0 || p_dim == 0 ||
        p_diim == 0 || p_dio == 0 || dwords != (4U + 3U + 2U + 5U + 5U + 16U + 16U + 5U)) {
      std::fprintf(stderr, "AgcDcb indirect-draw emission failed (dwords=%u)\n", dwords);
      return 1;
    }
    ps5::hle_os::AgcPm4SubmitSummary summary{};
    ps5::hle_os::agc_execute_pm4_dcb(reinterpret_cast<std::uintptr_t>(dcb_buf.data()), dwords,
                                     &summary);
    if (summary.draws != 5U) {
      std::fprintf(stderr, "AgcDcb indirect-draw summary mismatch (draws=%u)\n", summary.draws);
      return 1;
    }
  }

  // Counters must distinguish retained signals, successful consumption, failed
  // polls and object recreation, without requiring PS5_TRACE_THREADS.
  {
    using Id = ps5::hle_os::HleStubId;
    ps5::hle_os::HleRuntime probe;
    probe.host_pointers_valid = true;
    (void)probe.initialize();
    std::uint64_t sema = 0, evf = 0, cond = 0;
    const auto addr = [](auto& value) { return reinterpret_cast<std::uintptr_t>(&value); };
    (void)probe.invoke(Id::KernelCreateSema, addr(sema), 0, 0, 0, 1);
    (void)probe.invoke(Id::KernelSignalSema, sema, 1);
    (void)probe.invoke(Id::KernelPollSema, sema, 1);
    (void)probe.invoke(Id::KernelPollSema, sema, 1);
    (void)probe.invoke(Id::KernelCreateEventFlag, addr(evf), 0, 0, 0);
    (void)probe.invoke(Id::KernelSetEventFlag, evf, 4);
    (void)probe.invoke(Id::KernelPollEventFlag, evf, 4, 0x21);
    (void)probe.invoke(Id::KernelPollEventFlag, evf, 4, 1);
    (void)probe.invoke(Id::KernelPthreadCondInit, addr(cond));
    (void)probe.invoke(Id::KernelPthreadCondDestroy, addr(cond));
    (void)probe.invoke(Id::KernelPthreadCondInit, addr(cond));
    FILE* output = std::tmpfile();
    if (!output) return 1;
    probe.dump_stall_diagnostics(output);
    std::rewind(output);
    std::string dump;
    char line[1024];
    while (std::fgets(line, sizeof(line), output)) dump += line;
    std::fclose(output);
    const auto has_row = [&](const char* op, std::uint64_t obj, const char* totals) {
      char key[128];
      std::snprintf(key, sizeof(key), "op=%s obj=%#llx %s", op,
                    static_cast<unsigned long long>(obj), totals);
      return dump.find(key) != std::string::npos;
    };
    if (dump.find("dropped=0") == std::string::npos ||
        !has_row("sema_signal", sema, "calls=1 ok=1 errors=0 pending=0") ||
        !has_row("sema_poll", sema, "calls=2 ok=1 errors=1 pending=0") ||
        !has_row("evf_poll", evf, "calls=2 ok=1 errors=1 pending=0") ||
        !has_row("cond_init", addr(cond), "calls=2 ok=2 errors=0 pending=0")) {
      std::fprintf(stderr, "Sync counter correlation failed:\n%s", dump.c_str());
      return 1;
    }
  }

  std::fprintf(stdout, "PASS: HLE OS stubs and NID dispatcher checks\n");
  {  // grokie iter20: savedata GetEventResult must report "no event" (0x809F0018) unless an
     // async op queued one, so pollers that only sleep on that code don't hot-spin.
    const auto ger = runtime.resolve_nid("libSceSaveData_native", ps5::hle_os::compute_ps5_nid("sceSaveDataGetEventResult"));
    const auto op = runtime.resolve_nid("libSceSaveData_native", 0xda67d244676c86d9ULL);
    if (!ger.has_value() || !op.has_value()) { std::fprintf(stderr, "savedata NIDs unresolved\n"); return 1; }
    std::uint32_t ev[26] = {};
    const auto evp = reinterpret_cast<std::uint64_t>(ev);
    auto r0 = runtime.invoke(*ger, 0ULL, evp);
    if (!r0.has_value() || static_cast<std::uint32_t>(*r0) != 0x809F0018U) {
      std::fprintf(stderr, "GetEventResult with no event should be 0x809F0018\n"); return 1; }
    std::int32_t param[16] = {0x10000000};
    auto r1 = runtime.invoke(*op, reinterpret_cast<std::uint64_t>(param), 0ULL);
    auto r2 = runtime.invoke(*ger, 0ULL, evp);
    auto r3 = runtime.invoke(*ger, 0ULL, evp);
    if (!r1.has_value() || *r1 != 0 || !r2.has_value() || *r2 != 0 || ev[0] != 5U || ev[1] != 0U ||
        ev[2] != 0x10000000U || !r3.has_value() || static_cast<std::uint32_t>(*r3) != 0x809F0018U) {
      std::fprintf(stderr, "savedata async event type 5 not delivered exactly once\n"); return 1; }
  }
  {  // grokie iter20: sceSaveDataMount3 -> /savedata0 is a writable host dir (open 0x601, write, read back).
    char tmpl[] = "/tmp/ps5sdXXXXXX";
    const char* dir = ::mkdtemp(tmpl);
    if (dir == nullptr) { std::fprintf(stderr, "mkdtemp failed\n"); return 1; }
    ::setenv("PS5_SAVEDATA_DIR", dir, 1);
    const auto mnt = runtime.resolve_nid("libSceSaveData_native", ps5::hle_os::compute_ps5_nid("sceSaveDataMount3"));
    const auto opn = runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelOpen"));
    const auto wr = runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelWrite"));
    const auto rd = runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelRead"));
    const auto cl = runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelClose"));
    if (!mnt || !opn || !wr || !rd || !cl) { std::fprintf(stderr, "savedata/file NIDs unresolved\n"); return 1; }
    char result[64] = {};
    std::uint32_t mparam[16] = {};
    if (runtime.invoke(*mnt, reinterpret_cast<std::uint64_t>(mparam), reinterpret_cast<std::uint64_t>(result)) != 0 ||
        std::string(result) != "/savedata0") { std::fprintf(stderr, "Mount3 mountPoint wrong\n"); return 1; }
    const char path[] = "/savedata0/slot.bin";
    const char data[] = "wolverine";
    auto fd = runtime.invoke(*opn, reinterpret_cast<std::uint64_t>(path), 0x601ULL, 0x1ffULL);
    if (!fd || *fd < 3) { std::fprintf(stderr, "savedata open for write failed\n"); return 1; }
    auto n = runtime.invoke(*wr, static_cast<std::uint64_t>(*fd), reinterpret_cast<std::uint64_t>(data), 9ULL);
    (void)runtime.invoke(*cl, static_cast<std::uint64_t>(*fd));
    auto fd2 = runtime.invoke(*opn, reinterpret_cast<std::uint64_t>(path), 0ULL, 0ULL);
    char back[16] = {};
    auto m = fd2 && *fd2 >= 3 ? runtime.invoke(*rd, static_cast<std::uint64_t>(*fd2), reinterpret_cast<std::uint64_t>(back), 16ULL)
                              : std::expected<std::int64_t, ps5::hle_os::HleError>(-1);
    if (!n || *n != 9 || !m || *m != 9 || std::string(back) != "wolverine") {
      std::fprintf(stderr, "savedata write/read roundtrip failed\n"); return 1; }
    (void)runtime.invoke(*cl, static_cast<std::uint64_t>(*fd2));
    const char evil[] = "/savedata0/../x";
    auto bad = runtime.invoke(*opn, reinterpret_cast<std::uint64_t>(evil), 0x601ULL, 0x1ffULL);
    if (!bad || *bad >= 0) { std::fprintf(stderr, "savedata path escape not rejected\n"); return 1; }
  }
  // iter25 (grokie): sceAgcGetFusedShaderSize / sceAgcFuseShaderHalves (Wolverine 0x10000001b crash).
  {
    struct Reg { std::uint32_t off, val; };
    alignas(16) std::array<std::uint8_t, 0x80> front{}, back{}, fused{};
    Reg front_sh[2] = {{0x08AU, 0x3U}, {0x08BU, 0x0800001EU}};
    Reg back_sh[4] = {{0x088U, 0x111U}, {0x089U, 0x0U}, {0x08AU, 0x1U}, {0x08BU, 0x0U}};
    Reg scratch[8]{};
    const std::uint64_t front_code = 0x7012345600ULL;
    auto put64 = [](std::array<std::uint8_t, 0x80>& b, std::size_t o, std::uint64_t v) { std::memcpy(b.data() + o, &v, 8); };
    put64(front, 0x10, front_code);
    put64(front, 0x20, reinterpret_cast<std::uint64_t>(front_sh));
    front[0x5a] = 4U; front[0x5c] = 2U;
    put64(back, 0x20, reinterpret_cast<std::uint64_t>(back_sh));
    back[0x5a] = 6U; back[0x5c] = 4U;
    std::uint64_t sz[2] = {0, 0};
    if (ps5::hle_os::agc_get_fused_shader_size(reinterpret_cast<std::uint64_t>(sz), reinterpret_cast<std::uint64_t>(front.data()),
                                              reinterpret_cast<std::uint64_t>(back.data())) != 0 || sz[0] < 4U * 8U || sz[1] != 4U) {
      std::fprintf(stderr, "agc_get_fused_shader_size wrong (%llu,%llu)\n", static_cast<unsigned long long>(sz[0]), static_cast<unsigned long long>(sz[1]));
      return 1;
    }
    if (ps5::hle_os::agc_fuse_shader_halves(reinterpret_cast<std::uint64_t>(fused.data()), reinterpret_cast<std::uint64_t>(front.data()),
                                           reinterpret_cast<std::uint64_t>(back.data()), reinterpret_cast<std::uint64_t>(scratch)) != 0) {
      std::fprintf(stderr, "agc_fuse_shader_halves failed\n");
      return 1;
    }
    std::uint64_t sh_ptr = 0;
    std::memcpy(&sh_ptr, fused.data() + 0x20, 8);
    if (sh_ptr != reinterpret_cast<std::uint64_t>(scratch) || fused[0x5c] != 4U || fused[0x5a] != 2U ||
        scratch[2].val != 0x3U || (scratch[3].val & 0x3EU) != 0x1EU) {
      std::fprintf(stderr, "fused shader wrong: sh=%#llx n=%u type=%u rsrc1=%#x rsrc2=%#x\n",
                   static_cast<unsigned long long>(sh_ptr), fused[0x5c], fused[0x5a], scratch[2].val, scratch[3].val);
      return 1;
    }
    back[0x5a] = 7U;  // GsFront + HsBack -> invalid halves
    if (ps5::hle_os::agc_fuse_shader_halves(reinterpret_cast<std::uint64_t>(fused.data()), reinterpret_cast<std::uint64_t>(front.data()),
                                           reinterpret_cast<std::uint64_t>(back.data()), reinterpret_cast<std::uint64_t>(scratch)) !=
        static_cast<std::int64_t>(0x8A6C0008U)) {
      std::fprintf(stderr, "mismatched halves not rejected\n");
      return 1;
    }
    std::printf("PASS: AGC fused shader halves\n");
  }
  // iter25: AMM anonymous map / unmap-to-reservation round trip.
  {
    ps5::hle_os::GuestVm vm;
    std::uint64_t base = 0;
    if (!vm.reserve(base, 0x100000ULL, false, 0x4000ULL) || !vm.map_anonymous_fixed(base + 0x8000ULL, 0x8000ULL)) {
      std::fprintf(stderr, "GuestVm anon map failed\n");
      return 1;
    }
    auto* p = reinterpret_cast<volatile std::uint32_t*>(static_cast<std::uintptr_t>(base + 0x8000ULL));
    p[0] = 0x31544144U;
    if (p[0] != 0x31544144U || !vm.is_direct_address(base + 0x8000ULL) ||
        !vm.unmap_to_reserved(base + 0x8000ULL, 0x8000ULL, UINT64_MAX) || vm.is_direct_address(base + 0x8000ULL) ||
        !vm.map_anonymous_fixed(base + 0x8000ULL, 0x8000ULL) || p[0] != 0U) {
      std::fprintf(stderr, "GuestVm unmap/remap round trip wrong\n");
      return 1;
    }
    std::printf("PASS: GuestVm AMM anon map/unmap\n");
  }
  // gemini: sceAgcCreateInterpolantMapping_10000 / sceAgcCreatePrimState / sceAgcUpdatePrimState.
  {
    struct Reg { std::uint32_t off, val; };
    struct SpecialRegs {
      Reg ge_cntl;
      Reg vgt_shader_stages_en;
      std::uint32_t dispatch_modifier;
      std::uint16_t ud_start, ud_end;
      std::uint64_t draw_modifier;
      Reg vgt_gs_out_prim_type;
      Reg ge_user_vgpr_en;
    };
    auto make_sem = [](std::uint8_t sem, std::uint8_t hw_map, std::uint8_t f16 = 0U,
                       bool flat = false, bool custom = false, std::uint8_t def = 0U,
                       std::uint8_t def_hi = 0U) -> std::uint32_t {
      return static_cast<std::uint32_t>(sem) |
             (static_cast<std::uint32_t>(hw_map) << 8U) |
             (static_cast<std::uint32_t>(f16 & 3U) << 20U) |
             (flat ? (1U << 22U) : 0U) |
             (custom ? (1U << 24U) : 0U) |
             (static_cast<std::uint32_t>(def & 3U) << 28U) |
             (static_cast<std::uint32_t>(def_hi & 3U) << 30U);
    };
    // Verify NID resolution for dbOlWdppb4o (sceAgcCreateInterpolantMapping_10000) and D9sr1xGUriE (sceAgcCreatePrimState).
    auto interp_id = runtime.resolve_nid("libSceAgc", 0x75b3a559da696f8aULL);
    auto prim_id = runtime.resolve_nid("libSceAgc", ps5::hle_os::compute_ps5_nid("sceAgcCreatePrimState"));
    auto upd_prim_id = runtime.resolve_nid("libSceAgc", ps5::hle_os::compute_ps5_nid("sceAgcUpdatePrimState"));
    if (!interp_id || *interp_id != ps5::hle_os::HleStubId::AgcCreateInterpolantMapping10000 ||
        !prim_id || *prim_id != ps5::hle_os::HleStubId::AgcCreatePrimState ||
        !upd_prim_id || *upd_prim_id != ps5::hle_os::HleStubId::AgcUpdatePrimState) {
      std::fprintf(stderr, "AGC interpolant/prim NID resolution failed\n");
      return 1;
    }

    // Build mock GS (outputs sem 10->param1, sem 20->param3, sem 30->param4 with f16 hi)
    // and mock PS (inputs sem 10, sem 20 flat, sem 99 unmatched def=1, sem 30 f16=2 hi-only def_hi=2).
    alignas(16) std::array<std::uint8_t, 0x80> gs{}, ps{};
    std::uint32_t gs_out[3] = {
        make_sem(10U, 1U),
        make_sem(20U, 3U),
        make_sem(30U, 4U, 2U),
    };
    std::uint32_t ps_in[4] = {
        make_sem(10U, 0U),
        make_sem(20U, 1U, 0U, true),
        make_sem(99U, 2U, 0U, false, false, 1U),
        make_sem(30U, 3U, 2U, false, false, 0U, 2U),
    };
    SpecialRegs gs_sp{};
    gs_sp.ge_cntl = {0x25BU, 0x1111U};
    gs_sp.vgt_shader_stages_en = {0x2D5U, 0x0000U};
    gs_sp.vgt_gs_out_prim_type = {0x29BU, 2U};
    gs_sp.ge_user_vgpr_en = {0x262U, 0x0003U};

    auto put64 = [](std::array<std::uint8_t, 0x80>& b, std::size_t o, std::uint64_t v) { std::memcpy(b.data() + o, &v, 8); };
    auto put32 = [](std::array<std::uint8_t, 0x80>& b, std::size_t o, std::uint32_t v) { std::memcpy(b.data() + o, &v, 4); };
    auto put16 = [](std::array<std::uint8_t, 0x80>& b, std::size_t o, std::uint16_t v) { std::memcpy(b.data() + o, &v, 2); };

    put64(gs, 0x28, reinterpret_cast<std::uint64_t>(&gs_sp));
    put64(gs, 0x38, reinterpret_cast<std::uint64_t>(gs_out));
    put16(gs, 0x56, 3U);  // num_output_semantics
    put64(ps, 0x30, reinterpret_cast<std::uint64_t>(ps_in));
    put32(ps, 0x50, 4U);  // num_input_semantics

    Reg interp_regs[32]{};
    auto rc = runtime.invoke(*interp_id, reinterpret_cast<std::uint64_t>(interp_regs),
                             reinterpret_cast<std::uint64_t>(gs.data()),
                             reinterpret_cast<std::uint64_t>(ps.data()));
    if (!rc || *rc != 0 ||
        interp_regs[0].off != 0x191U || interp_regs[0].val != 1U ||
        interp_regs[1].off != 0x192U || interp_regs[1].val != (3U | 0x400U) ||
        interp_regs[2].off != 0x193U || interp_regs[2].val != (0x20U | (1U << 8U)) ||
        interp_regs[3].off != 0x194U ||
        interp_regs[3].val != (4U | 0x00080000U | (2U << 24U) | (2U << 21U) | (2U << 8U)) ||
        interp_regs[4].off != 0x195U || interp_regs[4].val != 4U ||
        interp_regs[31].off != 0x1B0U || interp_regs[31].val != 31U) {
      std::fprintf(stderr, "sceAgcCreateInterpolantMapping_10000 wrong: c0=%#x c1=%#x c2=%#x c3=%#x c4=%#x c31=%#x\n",
                   interp_regs[0].val, interp_regs[1].val, interp_regs[2].val,
                   interp_regs[3].val, interp_regs[4].val, interp_regs[31].val);
      return 1;
    }

    Reg cx_regs[2]{};
    Reg uc_regs[3]{};
    auto prc = runtime.invoke(*prim_id, reinterpret_cast<std::uint64_t>(cx_regs),
                              reinterpret_cast<std::uint64_t>(uc_regs), 0ULL,
                              reinterpret_cast<std::uint64_t>(gs.data()), 4ULL /* TriList */);
    if (!prc || *prc != 0 ||
        cx_regs[0].off != 0x2D5U || cx_regs[0].val != 0U ||
        cx_regs[1].off != 0x29BU || cx_regs[1].val != 2U ||
        uc_regs[0].off != 0x25BU || uc_regs[0].val != 0x1111U ||
        uc_regs[1].off != 0x262U || uc_regs[1].val != 0x0003U ||
        uc_regs[2].off != 0x242U || uc_regs[2].val != 4U) {
      std::fprintf(stderr, "sceAgcCreatePrimState wrong: cx0=(%#x,%#x) cx1=(%#x,%#x) uc2=(%#x,%#x)\n",
                   cx_regs[0].off, cx_regs[0].val, cx_regs[1].off, cx_regs[1].val,
                   uc_regs[2].off, uc_regs[2].val);
      return 1;
    }

    auto urc = runtime.invoke(*upd_prim_id, reinterpret_cast<std::uint64_t>(cx_regs),
                              reinterpret_cast<std::uint64_t>(uc_regs), 7ULL /* RectList */);
    if (!urc || *urc != 0 || cx_regs[1].val != 3U || uc_regs[2].val != 7U) {
      std::fprintf(stderr, "sceAgcUpdatePrimState wrong: cx1=%#x uc2=%#x\n",
                   cx_regs[1].val, uc_regs[2].val);
      return 1;
    }
    std::printf("PASS: AGC interpolant mapping & prim state\n");
  }

  // Gate: PS5_CLOCK_UNIFY (default OFF = 1 MHz; ON = 1.6 GHz matching bbcpu_tsc for TSC + ProcessTimeCounter)
  {
    const auto tsc_id = runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelReadTsc"));
    const auto tsc_freq_id = runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelGetTscFrequency"));
    const auto ptc_id = runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelGetProcessTimeCounter"));
    const auto ptc_freq_id = runtime.resolve_nid("libkernel", ps5::hle_os::compute_ps5_nid("sceKernelGetProcessTimeCounterFrequency"));
    if (!tsc_id.has_value() || !tsc_freq_id.has_value() || !ptc_id.has_value() || !ptc_freq_id.has_value()) {
      std::fprintf(stderr, "Failed to resolve clock NIDs\n");
      return 1;
    }
    if (std::getenv("PS5_CLOCK_UNIFY") == nullptr || std::getenv("PS5_CLOCK_UNIFY")[0] != '1') {
      const pid_t pid = fork();
      if (pid == 0) {
        setenv("PS5_CLOCK_UNIFY", "1", 1);
        ps5::hle_os::HleRuntime child_rt;
        const auto cf = child_rt.invoke(*tsc_freq_id).value_or(-1);
        const auto pf = child_rt.invoke(*ptc_freq_id).value_or(-1);
        const auto ct0 = child_rt.invoke(*tsc_id).value_or(-1);
        const auto pt0 = child_rt.invoke(*ptc_id).value_or(-1);
        usleep(10000);
        const auto ct1 = child_rt.invoke(*tsc_id).value_or(-1);
        const auto pt1 = child_rt.invoke(*ptc_id).value_or(-1);
        const auto dt = ct1 - ct0;
        const auto dpt = pt1 - pt0;
        if (cf != 1600000000LL || pf != 1600000000LL || ct0 <= 0 || pt0 <= 0 ||
            dt < 8000000LL || dt > 32000000LL || dpt < 8000000LL || dpt > 32000000LL) {
          std::fprintf(stderr, "PS5_CLOCK_UNIFY=1 gate failed: cf=%lld pf=%lld dt=%lld dpt=%lld\n",
                       static_cast<long long>(cf), static_cast<long long>(pf),
                       static_cast<long long>(dt), static_cast<long long>(dpt));
          _exit(1);
        }
        _exit(0);
      }
      int status = 0;
      if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::fprintf(stderr, "PS5_CLOCK_UNIFY=1 child gate failed (status=%d)\n", status);
        return 1;
      }
      const auto f_off = runtime.invoke(*tsc_freq_id).value_or(-1);
      const auto pf_off = runtime.invoke(*ptc_freq_id).value_or(-1);
      const auto t0 = runtime.invoke(*tsc_id).value_or(-1);
      const auto t1 = runtime.invoke(*tsc_id).value_or(-1);
      if (f_off != 1000000LL || pf_off != 1000000LL || t0 < 0 || t1 < t0) {
        std::fprintf(stderr, "PS5_CLOCK_UNIFY=0 gate failed: freq=%lld pf=%lld t0=%lld t1=%lld\n",
                     static_cast<long long>(f_off), static_cast<long long>(pf_off),
                     static_cast<long long>(t0), static_cast<long long>(t1));
        return 1;
      }
      std::printf("PASS: [clock-unify-gate] off=1MHz on=1.6GHz (TSC + ProcessTimeCounter)\n");
    }
  }

  return 0;
}
