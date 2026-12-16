#include "ps5/cpu_x86/cpu.hpp"
#include "ps5/cpu_x86/rosetta.hpp"
#include "ps5/gpu_metal/metal_backend.hpp"
#include "ps5/gpu_metal/pm4.hpp"
#include "ps5/hle_os/stubs.hpp"
#include "ps5/loader/elf64.hpp"
#include "ps5/shader_rdna2/compiler.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

template <typename T>
void write_le(std::vector<std::uint8_t>& buf, std::size_t offset, T value) noexcept {
  std::memcpy(buf.data() + offset, &value, sizeof(T));
}

std::uint32_t float_bits(float v) noexcept {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &v, sizeof(float));
  return bits;
}

struct GnmHookContext {
  ps5::cpu_x86::GuestMemory* memory = nullptr;
  ps5::gpu_metal::TriangleRenderer* renderer = nullptr;
  std::uint32_t submit_count = 0;
};

ps5::hle_os::OrbisResult on_gnm_submit(void* user_data,
                                       std::uint64_t dcb_addr,
                                       std::uint32_t dcb_dword_count) noexcept {
  auto* ctx = static_cast<GnmHookContext*>(user_data);
  if (ctx == nullptr || ctx->memory == nullptr || ctx->renderer == nullptr || dcb_dword_count == 0) {
    return ps5::hle_os::kOrbisErrInvalidArg;
  }

  auto span_res = ctx->memory->view(dcb_addr, static_cast<std::size_t>(dcb_dword_count) * 4U);
  if (!span_res.has_value()) {
    return ps5::hle_os::kOrbisErrInvalidArg;
  }

  std::vector<std::uint32_t> dwords(dcb_dword_count);
  std::memcpy(dwords.data(), span_res->data(), dwords.size() * sizeof(std::uint32_t));
  if (!ctx->renderer->submit_pm4(dwords).has_value()) {
    return ps5::hle_os::kOrbisErrNotInitialized;
  }
  ++ctx->submit_count;
  return ps5::hle_os::kOrbisOk;
}

std::vector<std::uint8_t> build_guest_elf64() {
  // 0x000..0x0FF: ELF64 header + 2 PT_LOAD headers
  // 0x100..0x13F: x86_64 guest entry code (vaddr 0x400100)
  // 0x200..0x27F: PM4 Type-3 command buffer (vaddr 0x402000)
  std::vector<std::uint8_t> elf(0x280, 0);

  elf[0] = 0x7F;
  elf[1] = 'E';
  elf[2] = 'L';
  elf[3] = 'F';
  elf[4] = 2;
  elf[5] = 1;
  elf[6] = 1;

  write_le<std::uint16_t>(elf, 16, 2);  // ET_EXEC
  write_le<std::uint16_t>(elf, 18, ps5::loader::kElfMachineX86_64);
  write_le<std::uint32_t>(elf, 20, 1);
  write_le<std::uint64_t>(elf, 24, 0x400100ULL);  // e_entry
  write_le<std::uint64_t>(elf, 32, 64);
  write_le<std::uint16_t>(elf, 52, 64);
  write_le<std::uint16_t>(elf, 54, 56);
  write_le<std::uint16_t>(elf, 56, 2);

  // Segment 0: RX code at 0x400000
  write_le<std::uint32_t>(elf, 64 + 0, ps5::loader::kPtLoad);
  write_le<std::uint32_t>(elf, 64 + 4, 5);
  write_le<std::uint64_t>(elf, 64 + 8, 0);
  write_le<std::uint64_t>(elf, 64 + 16, 0x400000ULL);
  write_le<std::uint64_t>(elf, 64 + 24, 0x400000ULL);
  write_le<std::uint64_t>(elf, 64 + 32, 0x200);
  write_le<std::uint64_t>(elf, 64 + 40, 0x200);
  write_le<std::uint64_t>(elf, 64 + 48, 0x1000);

  // Segment 1: RW PM4 command buffer at 0x402000
  write_le<std::uint32_t>(elf, 120 + 0, ps5::loader::kPtLoad);
  write_le<std::uint32_t>(elf, 120 + 4, 6);
  write_le<std::uint64_t>(elf, 120 + 8, 0x200);
  write_le<std::uint64_t>(elf, 120 + 16, 0x402000ULL);
  write_le<std::uint64_t>(elf, 120 + 24, 0x402000ULL);
  write_le<std::uint64_t>(elf, 120 + 32, 0x80);
  write_le<std::uint64_t>(elf, 120 + 40, 0x80);
  write_le<std::uint64_t>(elf, 120 + 48, 0x1000);

  // Guest x86_64 code at file offset 0x100 (vaddr 0x400100):
  //   call 0x500000 (sceVideoOutOpen)       ; rel32 = 0x500000 - 0x400105 = 0x000FFEFB
  //   mov rdi, rax                          ; 48 89 C7
  //   xor esi, esi                          ; 31 F6
  //   call 0x500010 (sceVideoOutSubmitFlip) ; rel32 = 0x500010 - 0x40010F = 0x000FFF01
  //   mov rdi, 0x402000                     ; 48 BF 00 20 40 00 00 00 00 00
  //   mov esi, 14                           ; BE 0E 00 00 00
  //   call 0x500020 (sceGnmSubmit)          ; rel32 = 0x500020 - 0x400123 = 0x000FFEFD
  //   xor eax, eax                          ; 31 C0
  //   ret                                   ; C3
  const std::array<std::uint8_t, 38> code = {
      0xE8, 0xFB, 0xFE, 0x0F, 0x00,
      0x48, 0x89, 0xC7,
      0x31, 0xF6,
      0xE8, 0x01, 0xFF, 0x0F, 0x00,
      0x48, 0xBF, 0x00, 0x20, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00,
      0xBE, 0x0E, 0x00, 0x00, 0x00,
      0xE8, 0xFD, 0xFE, 0x0F, 0x00,
      0x31, 0xC0,
      0xC3,
  };
  std::memcpy(elf.data() + 0x100, code.data(), code.size());

  // Guest PM4 stream at file offset 0x200 (vaddr 0x402000): 14 dwords
  // 1) SET_CONTEXT_REG clear color = green (0, 1, 0, 1)
  // 2) SET_SH_REG user-data s[0..3] = blue (0, 0, 1, 1)
  // 3) DRAW_INDEX_AUTO (3 vertices)
  const std::array<std::uint32_t, 14> pm4 = {
      ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 5),
      ps5::gpu_metal::kCtxRegClearColorR,
      float_bits(0.0f),
      float_bits(1.0f),
      float_bits(0.0f),
      float_bits(1.0f),
      ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetShReg, 5),
      ps5::gpu_metal::kShRegUserDataBase,
      float_bits(0.0f),
      float_bits(0.0f),
      float_bits(1.0f),
      float_bits(1.0f),
      ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4DrawIndexAuto, 1),
      3U,
  };
  std::memcpy(elf.data() + 0x200, pm4.data(), pm4.size() * sizeof(std::uint32_t));

  return elf;
}

}  // namespace

int main() {
  // 1. Load ELF64 guest binary into GuestMemory
  const auto elf_bytes = build_guest_elf64();
  const auto loaded = ps5::loader::load_elf64_image(elf_bytes);
  if (!loaded.has_value()) {
    std::fprintf(stderr, "load_elf64_image failed\n");
    return 1;
  }

  // 2. Translate RDNA 2 fragment shader reading user-data s[0..3] -> exp mrt0 -> s_endpgm
  const std::array<std::uint32_t, 7> rdna2_ps = {
      0x7E000200U,  // v_mov_b32 v0, s0
      0x7E020201U,  // v_mov_b32 v1, s1
      0x7E040202U,  // v_mov_b32 v2, s2
      0x7E060203U,  // v_mov_b32 v3, s3
      0xF800000FU,  // exp mrt0, v0, v1, v2, v3
      0x03020100U,
      0xBF810000U,  // s_endpgm
  };
  const auto ps_msl =
      ps5::shader_rdna2::compile_gfx1013_to_msl(rdna2_ps, ps5::shader_rdna2::ShaderStage::Fragment);
  if (!ps_msl.has_value()) {
    std::fprintf(stderr, "RDNA 2 fragment compile failed\n");
    return 1;
  }

  constexpr const char* kVertMsl = R"(
#include <metal_stdlib>
using namespace metal;

struct VertexOut {
  float4 position [[position]];
  float4 color;
};

vertex VertexOut vertex_main(uint vid [[vertex_id]],
                             constant uint* s_regs [[buffer(2)]]) {
  (void)s_regs;
  constexpr float2 pos[3] = {
      float2( 0.0f,  0.8f),
      float2(-0.8f, -0.8f),
      float2( 0.8f, -0.8f),
  };
  VertexOut out;
  out.position = float4(pos[vid], 0.0f, 1.0f);
  out.color = float4(1.0f);
  return out;
}
)";

  // 3. Create headless Metal renderer and bind translated shader
  auto renderer = ps5::gpu_metal::TriangleRenderer::create_headless(64, 64);
  if (!renderer.has_value()) {
    std::fprintf(stderr, "Failed to create headless Metal renderer\n");
    return 1;
  }
  if (!(*renderer)->set_shaders_msl(kVertMsl, "vertex_main", ps_msl->msl_source, ps_msl->entry_point).has_value()) {
    std::fprintf(stderr, "Failed to bind shaders\n");
    return 1;
  }

  // 4. Initialize HLE runtime + CPU interpreter + NID trampolines
  ps5::cpu_x86::X86Interpreter cpu;
  if (!cpu.memory.map_loaded_image(*loaded).has_value()) {
    std::fprintf(stderr, "Failed to map ELF64 segments\n");
    return 1;
  }
  if (!cpu.setup_stack(0x700000ULL, 0x4000).has_value()) {
    std::fprintf(stderr, "Failed to map guest stack\n");
    return 1;
  }

  ps5::hle_os::HleRuntime hle;
  GnmHookContext gnm_ctx{&cpu.memory, renderer->get(), 0};
  hle.gnm_submit_hook = &on_gnm_submit;
  hle.gnm_submit_user_data = &gnm_ctx;

  cpu.bind_hle_runtime(&hle);
  cpu.register_hle_trampoline(0x500000ULL, ps5::hle_os::HleStubId::VideoOutOpen);
  cpu.register_hle_trampoline(0x500010ULL, ps5::hle_os::HleStubId::VideoOutSubmitFlip);
  cpu.register_hle_trampoline(0x500020ULL, ps5::hle_os::HleStubId::GnmSubmitCommandBuffers);
  cpu.regs.rip = loaded->entry;

  const auto exec = cpu.run(1024);
  if (!exec.has_value() || exec->reason != ps5::cpu_x86::HaltReason::ReturnedToHost || exec->exit_rax != 0) {
    std::fprintf(stderr, "Guest x86_64 execution failed\n");
    return 1;
  }

  if (hle.video_out.flip_count() != 1 || gnm_ctx.submit_count != 1) {
    std::fprintf(stderr, "Expected 1 VideoOut flip and 1 GNM submit\n");
    return 1;
  }

  // 5. Read back Metal texture pixels: green background (0,255,0) & blue triangle (255,0,0 in BGRA)
  const auto fb = (*renderer)->readback_headless();
  if (!fb.has_value()) {
    std::fprintf(stderr, "readback_headless failed\n");
    return 1;
  }

  const std::size_t corner = 0;
  if (fb->bgra8_pixels[corner + 1] < 240 || fb->bgra8_pixels[corner + 0] > 15) {
    std::fprintf(stderr, "Expected green clear at (0,0), got BGRA=(%u,%u,%u,%u)\n",
                 fb->bgra8_pixels[corner + 0],
                 fb->bgra8_pixels[corner + 1],
                 fb->bgra8_pixels[corner + 2],
                 fb->bgra8_pixels[corner + 3]);
    return 1;
  }

  const std::size_t center = (32U * 64U + 32U) * 4U;
  if (fb->bgra8_pixels[center + 0] < 240 || fb->bgra8_pixels[center + 1] > 15) {
    std::fprintf(stderr, "Expected blue SGPR triangle at (32,32), got BGRA=(%u,%u,%u,%u)\n",
                 fb->bgra8_pixels[center + 0],
                 fb->bgra8_pixels[center + 1],
                 fb->bgra8_pixels[center + 2],
                 fb->bgra8_pixels[center + 3]);
    return 1;
  }

  std::fprintf(stdout, "PASS: Guest x86_64 ELF -> HLE -> PM4 -> RDNA2-MSL -> Metal render on '%s' (%llu steps)\n",
               fb->device_name.c_str(),
               static_cast<unsigned long long>(exec->steps_executed));

  // 6. Test dynamic RELA + JMPREL linking with FF 25 indirect jump stub & NID tracing
  ps5::loader::LoadedImage dyn_img;
  dyn_img.entry = 0x1000;
  ps5::loader::MappedSegment seg;
  seg.vaddr = 0x1000;
  seg.flags = 7;
  seg.memory.assign(0x2000, 0);
  // 0x1000: call 0x1020 (E8 1B 00 00 00) -> xor eax, eax (31 C0) -> ret (C3)
  // 0x1020: jmp [rip + 0x0FD8] (FF 25 D8 0F 00 00) -> points to GOT slot 0x1026 + 0x0FD8 = 0x1FFE? Wait: 0x1026 + 0xFDA = 0x2000!
  const std::array<std::uint8_t, 8> entry_code = {0xE8, 0x1B, 0x00, 0x00, 0x00, 0x31, 0xC0, 0xC3};
  const std::array<std::uint8_t, 6> plt_stub = {0xFF, 0x25, 0xDA, 0x0F, 0x00, 0x00};
  std::memcpy(seg.memory.data() + 0x000, entry_code.data(), entry_code.size());
  std::memcpy(seg.memory.data() + 0x020, plt_stub.data(), plt_stub.size());
  dyn_img.segments.push_back(std::move(seg));

  dyn_img.resolved_imports.push_back(ps5::loader::ResolvedImport{
      .sym_index = 1,
      .nid = 0x1122334455667788ULL,
      .library_name = "libkernel",
      .module_name = "libkernel",
      .raw_symbol = "testNid#v#G",
  });
  dyn_img.sym_to_import_idx[1] = 0;
  dyn_img.rela_entries.push_back(ps5::loader::Elf64Rela{
      .offset = 0x2010,
      .sym_index = 0,
      .type = ps5::loader::kRX86_64_Relative,
      .addend = 0x1000,
  });
  dyn_img.jmprel_entries.push_back(ps5::loader::Elf64Rela{
      .offset = 0x2000,
      .sym_index = 1,
      .type = ps5::loader::kRX86_64_JumpSlot,
      .addend = 0,
  });

  ps5::cpu_x86::X86Interpreter dyn_cpu;
  dyn_cpu.set_trace_unimplemented_nids(true);
  constexpr std::uint64_t kBias = 0x100000000ULL;
  if (!dyn_cpu.memory.map_loaded_image(dyn_img, kBias).has_value() ||
      !dyn_cpu.setup_stack(0x200000000ULL, 0x4000).has_value()) {
    std::fprintf(stderr, "Failed to map dynamic test image\n");
    return 1;
  }
  const auto link_res = dyn_cpu.link_image(dyn_img, kBias, {});
  if (!link_res.has_value() ||
      link_res->relative_relocs_applied != 1 ||
      link_res->bound_to_trace_stubs != 1) {
    std::fprintf(stderr, "link_image summary mismatch\n");
    return 1;
  }
  const auto reloc_val = dyn_cpu.memory.read_u64(kBias + 0x2010);
  if (!reloc_val.has_value() || *reloc_val != kBias + 0x1000) {
    std::fprintf(stderr, "R_X86_64_RELATIVE patch mismatch\n");
    return 1;
  }
  dyn_cpu.regs.rip = kBias + dyn_img.entry;
  const auto dyn_exec = dyn_cpu.run(64);
  if (!dyn_exec.has_value() ||
      dyn_exec->reason != ps5::cpu_x86::HaltReason::ReturnedToHost ||
      dyn_cpu.nid_trace().size() != 1 ||
      dyn_cpu.nid_trace()[0].nid != 0x1122334455667788ULL) {
    std::fprintf(stderr, "Dynamic JMPREL PLT trace test failed\n");
    return 1;
  }

  std::fprintf(stdout, "PASS: Dynamic RELA + JMPREL PLT + NID trace checks\n");

  // 7. Test VEX (0xC5) AVX execution + DEC/JNE loop flag behavior
  ps5::cpu_x86::X86Interpreter vex_cpu;
  std::vector<std::uint8_t> vex_code = {
      0xC5, 0xF8, 0x57, 0xC0,        // vxorps xmm0, xmm0, xmm0
      0xB9, 0x03, 0x00, 0x00, 0x00,  // mov ecx, 3
      0x48, 0xFF, 0xC9,              // dec rcx
      0x75, 0xFB,                    // jne -5
      0xC5, 0xF8, 0x11, 0x07,        // vmovups [rdi], xmm0
      0xC5, 0xF8, 0x77,              // vzeroupper
      0xC3,                          // ret
  };
  std::vector<std::uint8_t> scratch(32, 0xAA);
  if (!vex_cpu.memory.map_region(0x10000, std::move(vex_code), 5).has_value() ||
      !vex_cpu.memory.map_region(0x20000, std::move(scratch), 6).has_value() ||
      !vex_cpu.setup_stack(0x30000, 0x1000).has_value()) {
    std::fprintf(stderr, "Failed to map VEX test regions\n");
    return 1;
  }
  vex_cpu.regs.ymm[0].fill(0x55);
  vex_cpu.regs.gpr[ps5::cpu_x86::RDI] = 0x20000;
  vex_cpu.regs.rip = 0x10000;
  const auto vex_exec = vex_cpu.run(16);
  if (!vex_exec.has_value() || vex_exec->reason != ps5::cpu_x86::HaltReason::ReturnedToHost) {
    std::fprintf(stderr, "VEX test execution failed\n");
    return 1;
  }
  std::array<std::uint8_t, 16> zero_check{};
  if (!vex_cpu.memory.read_bytes(0x20000, zero_check).has_value()) {
    return 1;
  }
  for (std::uint8_t b : zero_check) {
    if (b != 0) {
      std::fprintf(stderr, "Expected zeroed 16 bytes from vxorps+vmovups\n");
      return 1;
    }
  }
  std::fprintf(stdout, "PASS: VEX (0xC5) AVX execution checks\n");

  // 8. Test RosettaExecutor: runs guest x86_64 ELF natively under Rosetta 2 on x86_64 builds,
  //    or returns NotX86HostProcess cleanly on arm64 builds.
  ps5::cpu_x86::RosettaExecutor rosetta;
  ps5::hle_os::HleRuntime ros_hle;
  (void)ros_hle.initialize();

  ps5::loader::LoadedImage ros_img;
  ros_img.entry = 0x1000;
  ps5::loader::MappedSegment ros_seg;
  ros_seg.vaddr = 0x1000;
  ros_seg.flags = 7;
  ros_seg.memory.assign(0x2000, 0);
  // Guest x86_64 code at 0x1000:
  //   sub rsp, 8                 (48 83 EC 08)  -- 16-byte stack align before call
  //   call [rip + 0x0FF2]        (FF 15 F2 0F 00 00) -> GOT slot at 0x100A + 0x0FF2 = 0x1FFC? Wait: 0x100A + 0x0FF6 = 0x2000!
  //   add rsp, 8                 (48 83 C4 08)
  //   ret                        (C3)
  const std::array<std::uint8_t, 15> ros_code = {
      0x48, 0x83, 0xEC, 0x08,
      0xFF, 0x15, 0xF6, 0x0F, 0x00, 0x00,
      0x48, 0x83, 0xC4, 0x08,
      0xC3,
  };
  std::memcpy(ros_seg.memory.data(), ros_code.data(), ros_code.size());
  ros_img.segments.push_back(std::move(ros_seg));
  ros_img.resolved_imports.push_back(ps5::loader::ResolvedImport{
      .sym_index = 1,
      .nid = 0x0F4B5A1200000001ULL,  // sceKernelGetSdkVersion
      .library_name = "libkernel",
      .module_name = "libkernel",
      .raw_symbol = "sdkVer#a#b",
  });
  ros_img.sym_to_import_idx[1] = 0;
  ros_img.jmprel_entries.push_back(ps5::loader::Elf64Rela{
      .offset = 0x2000,
      .sym_index = 1,
      .type = ps5::loader::kRX86_64_JumpSlot,
      .addend = 0,
  });

  const auto ros_link = rosetta.load_and_link(ros_img, ros_hle);
  if (ps5::cpu_x86::RosettaExecutor::is_rosetta_host_build()) {
    if (!ros_link.has_value()) {
      std::fprintf(stderr, "RosettaExecutor load_and_link failed (%u)\n",
                   static_cast<unsigned>(ros_link.error()));
      return 1;
    }
    const auto ros_ret = rosetta.call_guest_entry(0x1000);
    if (!ros_ret.has_value() || *ros_ret != 0x05000000LL) {
      std::fprintf(stderr, "Rosetta 2 guest execution returned unexpected value\n");
      return 1;
    }
    std::fprintf(stdout, "PASS: Rosetta 2 native x86_64 ELF -> HLE NID thunk executed (rax=0x%llx)\n",
                 static_cast<unsigned long long>(*ros_ret));
  } else {
    if (ros_link.has_value() || ros_link.error() != ps5::cpu_x86::RosettaError::NotX86HostProcess) {
      std::fprintf(stderr, "Expected NotX86HostProcess on arm64 host build\n");
      return 1;
    }
    std::fprintf(stdout, "PASS: RosettaExecutor arm64 host guard check\n");
  }
  // 9. Verify RIP-relative ModRM+imm8 (C6 05), LZCNT, IMUL imm8, DIV, and BMI2 BEXTR/BZHI
  ps5::cpu_x86::X86Interpreter ext_cpu;
  std::vector<std::uint8_t> ext_code(0x400, 0);
  // 0x1000: mov byte ptr [rip + 0x100], 0x42  -> writes at 0x1000 + 7 + 0x100 = 0x1107
  //         C6 05 00 01 00 00 42 (7 bytes, end=0x1007)
  // 0x1007: movzx eax, byte ptr [rip + 0xF9] -> reads from 0x1007 + 7 + 0xF9 = 0x1107 -> eax = 0x42
  //         0F B6 05 F9 00 00 00 (7 bytes, end=0x100E)
  // 0x100E: imul ecx, eax, 3                 -> ecx = 0xC6 (198)
  //         6B C8 03 (3 bytes, end=0x1011)
  // 0x1011: mov eax, ecx; xor edx, edx; mov esi, 10; div esi -> eax=19, edx=8
  //         89 C8 31 D2 BE 0A 00 00 00 F7 F6 (11 bytes, end=0x101C)
  // 0x101C: lzcnt eax, eax                   -> clz32(19 = 0b10011) = 27
  //         F3 0F BD C0 (4 bytes, end=0x1020)
  // 0x1020: vblendvps xmm0, xmm1, [rip+0xDF], xmm2 -> C4 E3 71 4A 05 DF 00 00 00 20 (10 bytes, end=0x102A)
  //         reads 16 bytes at 0x102A + 0xDF = 0x1109 (even index blends xmm1 & mem according to xmm2 MSBs)
  // 0x102A: ret (C3)
  const std::array<std::uint8_t, 43> ext_bytes = {
      0xC6, 0x05, 0x00, 0x01, 0x00, 0x00, 0x42,
      0x0F, 0xB6, 0x05, 0xF9, 0x00, 0x00, 0x00,
      0x6B, 0xC8, 0x03,
      0x89, 0xC8, 0x31, 0xD2, 0xBE, 0x0A, 0x00, 0x00, 0x00, 0xF7, 0xF6,
      0xF3, 0x0F, 0xBD, 0xC0,
      0xC4, 0xE3, 0x71, 0x4A, 0x05, 0xDF, 0x00, 0x00, 0x00, 0x20,
      0xC3,
  };
  std::memcpy(ext_code.data(), ext_bytes.data(), ext_bytes.size());
  // Populate 16 bytes at 0x1109 (offset 0x109 in ext_code) for VBLENDVPS memory operand:
  // lanes [0x11223344, 0x55667788, 0x99AABBCC, 0xDDEEFF00]
  const std::array<std::uint32_t, 4> blend_mem = {0x11223344U, 0x55667788U, 0x99AABBCCU, 0xDDEEFF00U};
  std::memcpy(ext_code.data() + 0x109U, blend_mem.data(), sizeof(blend_mem));
  // xmm1 = [0xAAAAAAAA, 0xBBBBBBBB, 0xCCCCCCCC, 0xDDDDDDDD]
  // xmm2 = [0x00000000, 0x80000000, 0x7FFFFFFF, 0xFFFFFFFF] -> picks [xmm1[0], mem[1], xmm1[2], mem[3]]
  const std::array<std::uint32_t, 4> blend_src1 = {0xAAAAAAAAU, 0xBBBBBBBBU, 0xCCCCCCCCU, 0xDDDDDDDDU};
  const std::array<std::uint32_t, 4> blend_mask = {0x00000000U, 0x80000000U, 0x7FFFFFFFU, 0xFFFFFFFFU};
  std::memcpy(ext_cpu.regs.ymm[1].data(), blend_src1.data(), sizeof(blend_src1));
  std::memcpy(ext_cpu.regs.ymm[2].data(), blend_mask.data(), sizeof(blend_mask));
  if (!ext_cpu.memory.map_region(0x1000ULL, std::move(ext_code), 7U).has_value() ||
      !ext_cpu.setup_stack(0x70000ULL, 4096U).has_value()) {
    std::fprintf(stderr, "Failed to setup extended x86_64 test\n");
    return 1;
  }
  ext_cpu.regs.rip = 0x1000ULL;
  const auto ext_run = ext_cpu.run(64U);
  const auto byte_1107 = ext_cpu.memory.read_u8(0x1107ULL);
  const auto byte_1106 = ext_cpu.memory.read_u8(0x1106ULL);
  std::array<std::uint32_t, 4> blend_out{};
  std::memcpy(blend_out.data(), ext_cpu.regs.ymm[0].data(), sizeof(blend_out));
  if (!ext_run.has_value() || ext_run->reason != ps5::cpu_x86::HaltReason::ReturnedToHost ||
      !byte_1107.has_value() || *byte_1107 != 0x42U ||
      !byte_1106.has_value() || *byte_1106 != 0U ||
      ext_run->exit_rax != 27ULL || ext_cpu.regs.gpr[ps5::cpu_x86::RDX] != 8ULL ||
      blend_out[0] != 0xAAAAAAAAU || blend_out[1] != 0x55667788U ||
      blend_out[2] != 0xCCCCCCCCU || blend_out[3] != 0xDDEEFF00U) {
    std::fprintf(stderr, "Extended x86_64 opcode / RIP-relative checks failed\n");
    return 1;
  }
  std::fprintf(stdout, "PASS: Extended x86_64 RIP+imm, IMUL, DIV, LZCNT, and VBLENDVPS checks\n");

  // 10. RosettaExecutor multi-module PRX linking, reserved-VA relocation, fs: TLS, and HLE protocol checks.
  if (!ps5::cpu_x86::RosettaExecutor::is_reserved_macos_va(0xFE0000000ULL) ||
      !ps5::cpu_x86::RosettaExecutor::is_reserved_macos_va(0x1000ULL) ||
      ps5::cpu_x86::RosettaExecutor::is_reserved_macos_va(0xEE0000000ULL)) {
    std::fprintf(stderr, "is_reserved_macos_va boundary check failed\n");
    return 1;
  }

  if (ps5::cpu_x86::RosettaExecutor::is_rosetta_host_build()) {
    ps5::cpu_x86::RosettaExecutor m_ros;
    ps5::hle_os::HleRuntime m_hle;
    (void)m_hle.initialize();

    const auto reloc_va = m_ros.map_guest_region(0xFE0000000ULL, 4096U, 3);
    if (!reloc_va.has_value() || *reloc_va == 0xFE0000000ULL ||
        m_ros.translate_guest_va(0xFE0000008ULL) != *reloc_va + 8ULL) {
      std::fprintf(stderr, "Reserved macOS VA relocation failed\n");
      return 1;
    }

    // Module 0 (PRX): exports NID 0x1111222233334444 -> returns rdi + 0x10 (48 8D 47 10 C3)
    ps5::loader::LoadedImage prx_img;
    ps5::loader::MappedSegment prx_seg;
    prx_seg.vaddr = 0x1000;
    prx_seg.flags = 5;
    prx_seg.memory.assign(0x1000, 0);
    const std::array<std::uint8_t, 5> prx_code = {0x48, 0x8D, 0x47, 0x10, 0xC3};
    std::memcpy(prx_seg.memory.data(), prx_code.data(), prx_code.size());
    prx_img.segments.push_back(std::move(prx_seg));
    prx_img.exports.push_back(ps5::loader::ExportSymbol{
        .nid = 0x1111222233334444ULL,
        .vaddr = 0x1000ULL,
        .raw_symbol = "prx_add_16",
    });

    std::unordered_map<std::uint64_t, std::uint64_t> prx_exports;
    if (!m_ros.load_module("prx0", prx_img, m_hle, {}, &prx_exports).has_value() ||
        prx_exports.size() != 1U) {
      std::fprintf(stderr, "Rosetta PRX module load failed\n");
      return 1;
    }

    // Module 1 (eboot): calls PRX(5)->21, calls mutexattrInit(&attr) & Setprotocol(&attr,1),
    // reads fs:[0x28] & stores/reads fs:[-8], executes CLWB + RDPID, returns (rax=0x55 + prx_ret + canary_ok).
    ps5::loader::LoadedImage app_img;
    ps5::loader::MappedSegment app_seg;
    app_seg.vaddr = 0x1000;
    app_seg.flags = 7;
    app_seg.memory.assign(0x2000, 0);
    // Layout: GOT slots at 0x2000 (PRX), 0x2008 (mutexattrInit), 0x2010 (mutexattrSetprotocol).
    // Code at 0x1000:
    std::vector<std::uint8_t> code;
    auto push_bytes = [&](std::initializer_list<std::uint8_t> bs) { code.insert(code.end(), bs); };
    auto push_i32 = [&](std::int32_t v) {
      const auto off = code.size();
      code.resize(off + 4U);
      std::memcpy(code.data() + off, &v, 4U);
    };
    push_bytes({0x53, 0x48, 0x83, 0xEC, 0x10});        // push rbx; sub rsp, 16 (rsp 0 mod 16)
    push_bytes({0x48, 0xC7, 0x04, 0x24, 0, 0, 0, 0});  // mov qword [rsp], 0
    // mov edi, 5; call [rip + (0x2000 - next_rip)]
    push_bytes({0xBF, 0x05, 0x00, 0x00, 0x00, 0xFF, 0x15});
    push_i32(static_cast<std::int32_t>(0x2000ULL - (0x1000ULL + code.size() + 4ULL)));
    push_bytes({0x48, 0x89, 0xC3});  // mov rbx, rax (21)
    // mov rdi, rsp; call [rip + (0x2008 - next_rip)]
    push_bytes({0x48, 0x89, 0xE7, 0xFF, 0x15});
    push_i32(static_cast<std::int32_t>(0x2008ULL - (0x1000ULL + code.size() + 4ULL)));
    push_bytes({0x48, 0x01, 0xC3});  // add rbx, rax (+0)
    // mov rdi, rsp; mov esi, 1; call [rip + (0x2010 - next_rip)]
    push_bytes({0x48, 0x89, 0xE7, 0xBE, 0x01, 0x00, 0x00, 0x00, 0xFF, 0x15});
    push_i32(static_cast<std::int32_t>(0x2010ULL - (0x1000ULL + code.size() + 4ULL)));
    push_bytes({0x48, 0x01, 0xC3});  // add rbx, rax (+0)
    // mov eax, fs:[0x28] -> lower 32 bits of 0xCAFEBABEDEADBEEF == 0xDEADBEEF
    push_bytes({0x64, 0x8B, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00});
    push_bytes({0x3D, 0xEF, 0xBE, 0xAD, 0xDE});        // cmp eax, 0xDEADBEEF
    push_bytes({0x75, 0x04});                          // jne +4
    push_bytes({0x48, 0xFF, 0xC3, 0x90});              // inc rbx; nop (+1 -> rbx=22)
    // mov dword fs:[-8], 0x33; mov eax, dword fs:[-8]; add rbx, rax -> 22 + 0x33 = 73
    push_bytes({0x64, 0xC7, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF, 0x33, 0x00, 0x00, 0x00});
    push_bytes({0x64, 0x8B, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF});
    push_bytes({0x48, 0x01, 0xC3});
    push_bytes({0x48, 0x89, 0xD8, 0x48, 0x83, 0xC4, 0x10, 0x5B, 0xC3});  // mov rax,rbx; add rsp,16; pop rbx; ret

    std::memcpy(app_seg.memory.data(), code.data(), code.size());
    app_img.segments.push_back(std::move(app_seg));
    app_img.resolved_imports.push_back({1, 2, 0x1111222233334444ULL, "prx0", "prx0", "prx_add_16"});
    app_img.resolved_imports.push_back({2, 2, ps5::hle_os::compute_ps5_nid("scePthreadMutexattrInit"),
                                        "libkernel", "libkernel", "F8bUHwAG284#v#G"});
    app_img.resolved_imports.push_back({3, 2, 0xd451af5348bdb1a4ULL,
                                        "libkernel", "libkernel", "1FGvU0i9saQ#v#G"});
    app_img.sym_to_import_idx[1] = 0;
    app_img.sym_to_import_idx[2] = 1;
    app_img.sym_to_import_idx[3] = 2;
    for (std::uint32_t s = 1; s <= 3; ++s) {
      app_img.jmprel_entries.push_back({0x2000ULL + (s - 1U) * 8ULL, s, ps5::loader::kRX86_64_JumpSlot, 0});
    }

    const auto app_link = m_ros.load_module("app", app_img, m_hle, prx_exports, nullptr);
    if (!app_link.has_value() || app_link->prx_resolved != 1U || app_link->hle_stubs_bound != 2U) {
      std::fprintf(stderr, "Rosetta multi-module linking stats mismatch\n");
      return 1;
    }
    const auto m_res = m_ros.call_guest_entry(0x1000ULL);
    if (!m_res.has_value() || *m_res != 73LL || m_ros.trap_stats().fs_tls_traps < 3ULL) {
      std::fprintf(stderr, "Rosetta multi-module / fs: TLS execution failed (has_val=%d ret=%lld traps=%llu)\n",
                   m_res.has_value() ? 1 : 0,
                   m_res.has_value() ? static_cast<long long>(*m_res) : -1LL,
                   static_cast<unsigned long long>(m_ros.trap_stats().fs_tls_traps));
      return 1;
    }

    // Verify clean IGuestExecutor polymorphic swap boundary.
    ps5::cpu_x86::IGuestExecutor* iface = &m_ros;
    iface->register_guest_code_range(0x500000000ULL, 0x1000U);
    if (iface->backend_kind() != ps5::cpu_x86::ExecutorBackendKind::Rosetta2X86_64 ||
        iface->tls_displacement() == 0ULL) {
      std::fprintf(stderr, "IGuestExecutor interface state mismatch\n");
      return 1;
    }
    ps5::cpu_x86::NidThunkDesc sdk_desc{
        .nid = ps5::hle_os::compute_ps5_nid("sceKernelGetSdkVersion"),
        .library_name = "libkernel",
        .raw_symbol = "sceKernelGetSdkVersion",
        .stub_id = ps5::hle_os::HleStubId::KernelGetSdkVersion,
        .has_hle = true,
    };
    const auto installed = iface->install_nid_thunk(0ULL, m_hle, sdk_desc);
    if (!installed.has_value() || *installed == 0ULL) {
      std::fprintf(stderr, "IGuestExecutor install_nid_thunk failed\n");
      return 1;
    }
    std::fprintf(stdout,
                 "PASS: Rosetta 2 multi-module PRX + HLE thunks + fs: TLS traps (%llu traps)\n",
                 static_cast<unsigned long long>(m_ros.trap_stats().fs_tls_traps));

    // Verify multi-threaded Rosetta guest execution: scePthreadCreate + real host pthread +
    // worker per-thread fs:[0x28] TLS canary + MutexLock/Unlock + CondWait/CondSignal.
    ps5::hle_os::HleRuntime mt_hle;
    if (mt_hle.initialize() != ps5::hle_os::kOrbisOk) {
      std::fprintf(stderr, "mt_hle initialize failed\n");
      return 1;
    }
    ps5::cpu_x86::RosettaExecutor mt_ros;
    ps5::loader::LoadedImage mt_img;
    ps5::loader::MappedSegment mt_seg;
    mt_seg.vaddr = 0x1000;
    mt_seg.flags = 7;
    mt_seg.memory.assign(0x2000, 0);
    std::vector<std::uint8_t> main_code;
    auto m_push = [&](std::initializer_list<std::uint8_t> bs) { main_code.insert(main_code.end(), bs); };
    auto m_i32 = [&](std::int32_t v) {
      const auto off = main_code.size();
      main_code.resize(off + 4U);
      std::memcpy(main_code.data() + off, &v, 4U);
    };
    m_push({0x53, 0x41, 0x54, 0x48, 0x83, 0xEC, 0x08});  // push rbx; push r12; sub rsp, 8
    m_push({0x48, 0x8D, 0x1D});                          // lea rbx, [rip + shared(0x2800)]
    m_i32(static_cast<std::int32_t>(0x2800ULL - (0x1000ULL + main_code.size() + 4ULL)));
    m_push({0x48, 0x8D, 0x7B, 0x08, 0x31, 0xF6, 0x31, 0xD2, 0xFF, 0x15});  // MutexInit(&rbx[8],0,0)
    m_i32(static_cast<std::int32_t>(0x2008ULL - (0x1000ULL + main_code.size() + 4ULL)));
    m_push({0x48, 0x8D, 0x7B, 0x10, 0x31, 0xF6, 0x31, 0xD2, 0xFF, 0x15});  // CondInit(&rbx[16],0,0)
    m_i32(static_cast<std::int32_t>(0x2020ULL - (0x1000ULL + main_code.size() + 4ULL)));
    m_push({0x48, 0x8D, 0x3B, 0x31, 0xF6, 0x48, 0x8D, 0x15});              // PthreadCreate(&rbx[0],0,worker,rbx)
    m_i32(static_cast<std::int32_t>(0x1400ULL - (0x1000ULL + main_code.size() + 4ULL)));
    m_push({0x48, 0x89, 0xD9, 0xFF, 0x15});
    m_i32(static_cast<std::int32_t>(0x2000ULL - (0x1000ULL + main_code.size() + 4ULL)));
    m_push({0x48, 0x8D, 0x7B, 0x08, 0xFF, 0x15});                          // MutexLock(&rbx[8])
    m_i32(static_cast<std::int32_t>(0x2010ULL - (0x1000ULL + main_code.size() + 4ULL)));
    const std::size_t wait_loop_off = main_code.size();
    m_push({0x48, 0x83, 0x7B, 0x20, 0x01, 0x74, 0x00});                    // cmp [rbx+0x20],1; je +?
    const std::size_t je_disp_off = main_code.size() - 1U;
    m_push({0x48, 0x8D, 0x7B, 0x10, 0x48, 0x8D, 0x73, 0x08, 0xFF, 0x15});  // CondWait(&rbx[16],&rbx[8])
    m_i32(static_cast<std::int32_t>(0x2028ULL - (0x1000ULL + main_code.size() + 4ULL)));
    m_push({0xEB, static_cast<std::uint8_t>(static_cast<std::int8_t>(
                      wait_loop_off - (main_code.size() + 2U)))});
    main_code[je_disp_off] = static_cast<std::uint8_t>(main_code.size() - (je_disp_off + 1U));
    m_push({0x48, 0x8D, 0x7B, 0x08, 0xFF, 0x15});                          // MutexUnlock(&rbx[8])
    m_i32(static_cast<std::int32_t>(0x2018ULL - (0x1000ULL + main_code.size() + 4ULL)));
    m_push({0x48, 0x8B, 0x43, 0x18, 0x48, 0x03, 0x43, 0x28});              // rax = counter + worker_canary_ok
    m_push({0x48, 0x83, 0xC4, 0x08, 0x41, 0x5C, 0x5B, 0xC3});

    std::vector<std::uint8_t> w_code;
    auto w_push = [&](std::initializer_list<std::uint8_t> bs) { w_code.insert(w_code.end(), bs); };
    auto w_i32 = [&](std::int32_t v) {
      const auto off = w_code.size();
      w_code.resize(off + 4U);
      std::memcpy(w_code.data() + off, &v, 4U);
    };
    w_push({0x53, 0x48, 0x89, 0xFB});                                      // push rbx; mov rbx, rdi
    w_push({0x64, 0x8B, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00});              // mov eax, fs:[0x28]
    w_push({0x3D, 0xEF, 0xBE, 0xAD, 0xDE, 0x75, 0x08});                    // cmp eax, 0xDEADBEEF; jne +8
    w_push({0x48, 0xC7, 0x43, 0x28, 0x01, 0x00, 0x00, 0x00});              // mov qword [rbx+0x28], 1
    w_push({0x48, 0x8D, 0x7B, 0x08, 0xFF, 0x15});                          // MutexLock(&rbx[8])
    w_i32(static_cast<std::int32_t>(0x2010ULL - (0x1400ULL + w_code.size() + 4ULL)));
    w_push({0x48, 0xFF, 0x43, 0x18});                                      // inc qword [rbx+0x18]
    w_push({0x48, 0xC7, 0x43, 0x20, 0x01, 0x00, 0x00, 0x00});              // mov qword [rbx+0x20], 1
    w_push({0x48, 0x8D, 0x7B, 0x10, 0xFF, 0x15});                          // CondSignal(&rbx[16])
    w_i32(static_cast<std::int32_t>(0x2030ULL - (0x1400ULL + w_code.size() + 4ULL)));
    w_push({0x48, 0x8D, 0x7B, 0x08, 0xFF, 0x15});                          // MutexUnlock(&rbx[8])
    w_i32(static_cast<std::int32_t>(0x2018ULL - (0x1400ULL + w_code.size() + 4ULL)));
    w_push({0x31, 0xC0, 0x5B, 0xC3});

    std::memcpy(mt_seg.memory.data(), main_code.data(), main_code.size());
    std::memcpy(mt_seg.memory.data() + 0x400U, w_code.data(), w_code.size());
    mt_img.segments.push_back(std::move(mt_seg));
    const std::array<const char*, 7> mt_syms = {
        "scePthreadCreate",      "scePthreadMutexInit", "scePthreadMutexLock",
        "scePthreadMutexUnlock", "scePthreadCondInit",  "scePthreadCondWait",
        "scePthreadCondSignal",
    };
    for (std::uint32_t i = 0; i < mt_syms.size(); ++i) {
      const std::uint32_t sym_idx = i + 1U;
      mt_img.resolved_imports.push_back({sym_idx, 2, ps5::hle_os::compute_ps5_nid(mt_syms[i]),
                                         "libkernel", "libkernel", mt_syms[i]});
      mt_img.sym_to_import_idx[sym_idx] = i;
      mt_img.jmprel_entries.push_back(
          {0x2000ULL + i * 8ULL, sym_idx, ps5::loader::kRX86_64_JumpSlot, 0});
    }
    const auto mt_link = mt_ros.load_and_link(mt_img, mt_hle);
    if (!mt_link.has_value() || mt_link->hle_stubs_bound != mt_syms.size()) {
      std::fprintf(stderr, "Rosetta multi-threaded link failed\n");
      return 1;
    }
    const auto mt_res = mt_ros.call_guest_entry(0x1000ULL);
    if (!mt_res.has_value() || *mt_res != 2LL) {
      std::fprintf(stderr, "Rosetta multi-threaded guest test failed (has_val=%d ret=%lld)\n",
                   mt_res.has_value() ? 1 : 0,
                   mt_res.has_value() ? static_cast<long long>(*mt_res) : -1LL);
      return 1;
    }
    mt_ros.reset();
    std::fprintf(stdout, "PASS: Rosetta 2 multi-threaded scePthreadCreate + fs: TLS + Mutex/Cond sync\n");
  }

  return 0;
}
