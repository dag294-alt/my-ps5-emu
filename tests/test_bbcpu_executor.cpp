#include "ps5/cpu_x86/rosetta.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

int main() {
  using namespace ps5;
  hle_os::HleRuntime hle;
  if (hle.initialize() != hle_os::kOrbisOk) {
    return 1;
  }
  cpu_x86::BbcpuExecutor cpu;
  loader::LoadedImage image;
  image.segments.push_back({
      .vaddr = 0,
      .flags = 5,
      .memory = {
          // Call the import passed in rdi, with an aligned SysV call frame.
          0x48, 0x83, 0xEC, 0x08, 0xFF, 0xD7, 0x48, 0x83, 0xC4, 0x08, 0xC3,
          // Read the thread pointer from fs:[0].
          0x64, 0x48, 0x8B, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0xC3,
          // A loop that must stop at the dispatcher budget.
          0xEB, 0xFE,
          // Match a zero byte with explicit EAX/EDX lengths. The only match is
          // at index 1, after a nonzero byte in the second string.
          0xB8, 0xFF, 0xFF, 0xFF, 0xFF,          // mov eax, -1 (length 1)
          0xBA, 0x02, 0x00, 0x00, 0x00,          // mov edx, 2
          0x66, 0x0F, 0xEF, 0xC9,                // pxor xmm1, xmm1
          0x66, 0x0F, 0x6E, 0xD2,                // movd xmm2, edx
          0xC4, 0xE3, 0x79, 0x61, 0xCA, 0x00,    // vpcmpestri xmm1, xmm2, 0
          0x89, 0xC8, 0xC3,                      // mov eax, ecx; ret
      },
  });
  if (!cpu.load_module("fixture", image, hle, {})) {
    std::fprintf(stderr, "Could not map the fixture\n");
    return 1;
  }
  const auto thunk = cpu.install_nid_thunk(0, hle, {
      .nid = 1,
      .library_name = "libkernel",
      .raw_symbol = "sceKernelGetPageSize",
      .stub_id = hle_os::HleStubId::KernelGetPageSize,
      .has_hle = true,
  });
  const auto call = thunk ? cpu.call_module_vaddr(0, 0, *thunk)
                          : std::unexpected(cpu_x86::GuestExecutorError::LinkFailed);
  if (!call || *call != 16384 || cpu.nid_calls().size() != 1) {
    std::fprintf(stderr, "HLE call did not return the guest page size\n");
    return 1;
  }
  const auto tls = cpu.call_module_vaddr(0, 11);
  if (!tls || static_cast<std::uint64_t>(*tls) != cpu.tls_displacement()) {
    std::fprintf(stderr, "Guest FS did not resolve to the thread pointer\n");
    return 1;
  }
  if (cpu.call_module_vaddr(0, 23).value_or(-1) != 1) {
    std::fprintf(stderr, "Explicit-length string comparison failed\n");
    return 1;
  }
  cpu.set_dispatch_budget(4);
  const auto loop = cpu.call_module_vaddr(0, 21);
  if (loop || loop.error() != cpu_x86::GuestExecutorError::DispatchBudgetExhausted ||
      cpu.last_fault().module_rel_rip != 21) {
    std::fprintf(stderr, "Guest loop did not stop at the dispatcher budget\n");
    return 1;
  }
  cpu.reset();
  cpu.set_dispatch_budget(10);
  image.segments[0].memory = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};  // mov eax, 42; ret
  if (!cpu.load_module("another fixture", image, hle, {}) ||
      cpu.call_module_vaddr(0, 0).value_or(-1) != 42) {
    std::fprintf(stderr, "Could not run a second image after reset\n");
    return 1;
  }
  cpu.reset();
  cpu.set_dispatch_budget(100);
  image.segments[0].memory = {
      // vbroadcasti128 ymm0, [rdi]; vextracti128 xmm1, ymm0, 1; vpextrq rax, xmm1, 1; ret
      0xC4, 0xE2, 0x7D, 0x5A, 0x07,
      0xC4, 0xE3, 0x7D, 0x39, 0xC1, 0x01,
      0xC4, 0xE3, 0xF9, 0x16, 0xC8, 0x01,
      0xC3,
  };
  const std::array<std::uint64_t, 2> vec_pair = {0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL};
  if (!cpu.load_module("vbroadcast fixture", image, hle, {}) ||
      static_cast<std::uint64_t>(
          cpu.call_module_vaddr(0, 0, reinterpret_cast<std::uintptr_t>(vec_pair.data())).value_or(0)) !=
          0x99AABBCCDDEEFF00ULL) {
    std::fprintf(stderr, "VBROADCASTI128 execution failed\n");
    return 1;
  }

  // Resolve an export through a guest import thunk and call the returned PRX address.
  cpu.reset();
  cpu.set_dispatch_budget(100);
  image.segments[0].memory = {
      0x53,                                     // push rbx (align the call frame)
      0x48, 0x83, 0xEC, 0x10,                   // sub rsp, 16
      0x48, 0x89, 0xFB,                         // mov rbx, rdi (dlsym thunk)
      0xBF, 1, 0, 0, 0,                         // mov edi, 1 (first PRX handle)
      0x48, 0x89, 0xE2,                         // mov rdx, rsp (out pointer); rsi holds name
      0xFF, 0xD3,                               // call rbx
      0x85, 0xC0, 0x75, 0x03,                   // test eax, eax; skip indirect call on error
      0xFF, 0x14, 0x24,                         // call qword [rsp]
      0x48, 0x83, 0xC4, 0x10, 0x5B, 0xC3,       // restore stack and rbx; ret
  };
  loader::LoadedImage library;
  library.segments.push_back({.vaddr = 0, .flags = 5, .memory = {0x90, 0xB8, 42, 0, 0, 0, 0xC3}});
  const char function_name[] = "answerFromLibrary";
  library.exports.push_back({.nid = hle_os::compute_ps5_nid(function_name), .vaddr = 1});
  hle_os::ModuleExports exports;
  if (!cpu.load_module("caller", image, hle, {}) ||
      !cpu.load_module("fixture.prx", library, hle, {}, &exports)) return 1;
  hle.register_module_exports("/app0/fixture.prx", std::move(exports));
  const auto dlsym = cpu.install_nid_thunk(0, hle, {
      .nid = hle_os::compute_ps5_nid("sceKernelDlsym"),
      .library_name = "libkernel",
      .raw_symbol = "sceKernelDlsym",
      .stub_id = hle_os::HleStubId::KernelDlsym,
      .has_hle = true,
  });
  if (!dlsym || cpu.call_module_vaddr(0, 0, *dlsym,
      reinterpret_cast<std::uintptr_t>(function_name)).value_or(-1) != 42) {
    std::fprintf(stderr, "Guest could not call the resolved PRX function\n");
    return 1;
  }

  // Multi-threaded guest execution via scePthreadCreate
  cpu.reset();
  cpu.set_dispatch_budget(500000);
  {
    std::uint64_t shared_slot = 0ULL;
    std::uint64_t thread_handle = 0ULL;
    // Worker entry (vaddr 0x00, arg in rdi = &shared_slot): lock add qword [rdi], 77; ret
    // Main entry   (vaddr 0x10, arg0 rdi = thunk, arg1 rsi = &shared_slot):
    //   sub rsp, 0x18
    //   mov [rsp+0x10], rsi           ; save &shared_slot
    //   mov rcx, rsi                  ; arg3 = &shared_slot
    //   lea rdx, [rip - worker]       ; arg2 = worker entry (computed via patched imm or GOT)
    // Simpler: pass &ctx in rdi, ctx = { thunk, worker_offset_rel/addr, &thread_handle, &shared_slot }
    // Layout of image:
    //   0x00: f0 48 83 07 4d    lock add qword ptr [rdi], 77
    //   0x05: b8 01 00 00 00    mov eax, 1
    //   0x0a: c3                ret
    //   0x10 (16): main(rdi = ctx_ptr)
    //     ctx[0] = thunk_va, ctx[1] = &thread_handle, ctx[2] = &shared_slot
    //     48 83 ec 08           sub rsp, 8
    //     48 89 fb              mov rbx, rdi
    //     48 8b 7b 08           mov rdi, [rbx + 8]    ; &thread_handle
    //     31 f6                 xor esi, esi          ; attr = NULL
    //     48 8d 15 d9 ff ff ff  lea rdx, [rip - 0x27] ; 0x10 + 4 + 3 + 4 + 2 + 7 = 0x26 -> -0x26 = 0x00!
    //     Let's encode clean absolute/rel: at 0x10: push rbx; mov rbx, rdi;
    //       +0x10: 53                    push rbx (aligns stack to 16!)
    //       +0x11: 48 89 fb              mov rbx, rdi
    //       +0x14: 48 8b 7b 08           mov rdi, [rbx + 8]
    //       +0x18: 31 f6                 xor esi, esi
    //       +0x1a: 48 8d 15 df ff ff ff  lea rdx, [rip - 0x21]  (rip after = 0x21; 0x21 - 0x21 = 0x00!)
    //       +0x21: 48 8b 4b 10           mov rcx, [rbx + 16]
    //       +0x25: ff 13                 call [rbx]
    //       +0x27: 48 8b 43 10           mov rax, [rbx + 16]
    //       +0x2b: 48 8b 00              mov rax, [rax]
    //       +0x2e: 48 85 c0              test rax, rax
    //       +0x31: 74 f4                 je 0x27
    //       +0x33: 5b                    pop rbx
    //       +0x34: c3                    ret
    loader::LoadedImage mt_image;
    mt_image.segments.push_back({
        .vaddr = 0,
        .flags = 5,
        .memory = {
            0xF0, 0x48, 0x83, 0x07, 0x4D,
            0xB8, 0x01, 0x00, 0x00, 0x00,
            0xC3,
            0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
            // 0x10: main
            0x53,
            0x48, 0x89, 0xFB,
            0x48, 0x8B, 0x7B, 0x08,
            0x31, 0xF6,
            0x48, 0x8D, 0x15, 0xDF, 0xFF, 0xFF, 0xFF,
            0x48, 0x8B, 0x4B, 0x10,
            0xFF, 0x13,
            0x48, 0x8B, 0x43, 0x10,
            0x48, 0x8B, 0x00,
            0x48, 0x85, 0xC0,
            0x74, 0xF4,
            0x5B,
            0xC3,
        },
    });
    if (!cpu.load_module("mt fixture", mt_image, hle, {})) {
      std::fprintf(stderr, "Could not load mt fixture\n");
      return 1;
    }
    const auto pth_thunk = cpu.install_nid_thunk(0, hle, {
        .nid = hle_os::compute_ps5_nid("scePthreadCreate"),
        .library_name = "libkernel",
        .raw_symbol = "scePthreadCreate",
        .stub_id = hle_os::HleStubId::KernelPthreadCreate,
        .has_hle = true,
    });
    if (!pth_thunk) {
      std::fprintf(stderr, "Failed to install scePthreadCreate thunk\n");
      return 1;
    }
    std::array<std::uint64_t, 3> ctx = {
        *pth_thunk,
        reinterpret_cast<std::uintptr_t>(&thread_handle),
        reinterpret_cast<std::uintptr_t>(&shared_slot),
    };
    const auto mt_res =
        cpu.call_module_vaddr(0, 0x10, reinterpret_cast<std::uintptr_t>(ctx.data()));
    if (!mt_res || *mt_res != 77 || shared_slot != 77 || thread_handle == 0ULL) {
      std::fprintf(stderr, "Multi-threaded bbcpu worker execution failed\n");
      return 1;
    }
  }
  return 0;
}
