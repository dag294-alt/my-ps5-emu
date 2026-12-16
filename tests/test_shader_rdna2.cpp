#include <functional>
#include <string>
#include <vector>
#include "ps5/gpu_metal/metal_backend.hpp"
#include "ps5/gpu_metal/pm4.hpp"
#include "ps5/shader_rdna2/compiler.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

int main() {
  // RDNA 2 (gfx1013) compute shader:
  //   v_mov_b32 v1, 2.0f            (0x7E0202FF, 0x40000000)
  //   v_add_f32 v0, v0, v1          (0x06000300)
  //   v_mul_f32 v0, 3.0f, v0        (0x100000FF, 0x40400000)
  //   v_fma_f32 v0, v0, 1.0, 0.5    (VOP3: 0xD56B0000, (240<<18)|(242<<9)|256 = 0x03C1E500)
  //   s_endpgm                      (0xBF810000)
  // Result: out[i] = ((in[i] + 2.0f) * 3.0f) * 1.0f + 0.5f
  const std::array<std::uint32_t, 9> rdna2_words = {
      0x7E0202FFU,
      0x40000000U,
      0x06000300U,
      0x100000FFU,
      0x40400000U,
      0xD56B0000U,
      0x03C1E500U,
      0xBF810000U,
      0xBF800000U,  // trailing s_nop after s_endpgm
  };

  const auto disasm = ps5::shader_rdna2::disassemble_gfx1013(rdna2_words);
  if (!disasm.has_value() || disasm->size() != 6) {
    std::fprintf(stderr, "RDNA 2 disassembly failed\n");
    return 1;
  }

  const auto msl =
      ps5::shader_rdna2::compile_gfx1013_to_msl(rdna2_words, ps5::shader_rdna2::ShaderStage::Compute);
  if (!msl.has_value()) {
    std::fprintf(stderr, "RDNA 2 -> MSL compilation failed (%u)\n",
                 static_cast<unsigned>(msl.error()));
    return 1;
  }

  std::vector<float> input(32);
  for (std::size_t i = 0; i < input.size(); ++i) {
    input[i] = static_cast<float>(i);
  }

  const auto gpu_res =
      ps5::gpu_metal::run_headless_compute_msl(msl->msl_source, msl->entry_point, input);
  if (!gpu_res.has_value()) {
    std::fprintf(stderr, "Metal execution of translated RDNA 2 MSL failed (%u)\n",
                 static_cast<unsigned>(gpu_res.error()));
    return 1;
  }

  for (std::size_t i = 0; i < input.size(); ++i) {
    const float expected = (input[i] + 2.0f) * 3.0f + 0.5f;
    if (std::fabs(gpu_res->output[i] - expected) > 1e-5f) {
      std::fprintf(stderr, "Mismatch at %zu: got %f, expected %f\n",
                   i, gpu_res->output[i], expected);
      return 1;
    }
  }

  std::fprintf(stdout, "PASS: RDNA 2 -> MSL translated compute executed on '%s'\n",
               gpu_res->device_name.c_str());

  // Verify v_interp_p1_f32 / v_interp_p2_f32 / v_interp_mov_f32 (VINTRP) decoding + MSL lowering
  const std::array<std::uint32_t, 8> interp_ps = {
      0xC8000000U,  // v_interp_p1_f32 v0, v0, attr0.x
      0xC8010000U,  // v_interp_p2_f32 v0, v0, attr0.x
      0xC8040100U,  // v_interp_p1_f32 v1, v0, attr0.y
      0xC8050100U,  // v_interp_p2_f32 v1, v0, attr0.y
      0xC80E0300U,  // v_interp_mov_f32 v3, attr0.w
      0xF800000FU,  // exp mrt0, v0, v1, v2, v3
      0x03020100U,
      0xBF810000U,  // s_endpgm
  };
  const auto interp_dis = ps5::shader_rdna2::disassemble_gfx1013(interp_ps);
  if (!interp_dis.has_value() || interp_dis->size() != 7 ||
      interp_dis->at(0).mnemonic.find("v_interp_p1_f32") == std::string::npos ||
      interp_dis->at(1).mnemonic.find("v_interp_p2_f32") == std::string::npos) {
    std::fprintf(stderr, "VINTRP disassembly failed\n");
    return 1;
  }
  const auto interp_msl =
      ps5::shader_rdna2::compile_gfx1013_to_msl(interp_ps, ps5::shader_rdna2::ShaderStage::Fragment);
  if (!interp_msl.has_value() ||
      interp_msl->msl_source.find("in.color.r") == std::string::npos) {
    std::fprintf(stderr, "VINTRP -> MSL compilation failed\n");
    return 1;
  }
  std::fprintf(stdout, "PASS: RDNA 2 v_interp_p1/p2 -> MSL lowering checks\n");

  // Verify Chapter 13 RDNA 2 opcodes:
  //   v_mov_b32 v1, 1.0f         (0x7E0202F2)
  //   v_fmamk_f32 v0, v0, 2.0, v1 (0x58000300, 0x40000000) -> in[i] * 2.0f + 1.0f
  //   v_fmac_f32 v0, 0.5f, v0    (0x560000F0)              -> 1.5f * (in[i] * 2.0f + 1.0f)
  //   v_max_f32 v0, 4.0f, v0     (0x200000F6)              -> max(4.0f, v0)
  //   v_sqrt_f32 v0, v0          (0x7E006700)              -> sqrt(v0)
  //   s_endpgm                   (0xBF810000)
  const std::array<std::uint32_t, 7> ch13_words = {
      0x7E0202F2U,
      0x58000300U,
      0x40000000U,
      0x560000F0U,
      0x200000F6U,
      0x7E006700U,
      0xBF810000U,
  };
  const auto ch13_dis = ps5::shader_rdna2::disassemble_gfx1013(ch13_words);
  if (!ch13_dis.has_value() || ch13_dis->size() != 6 ||
      ch13_dis->at(1).mnemonic.find("v_fmamk_f32") == std::string::npos ||
      ch13_dis->at(2).mnemonic.find("v_fmac_f32") == std::string::npos ||
      ch13_dis->at(3).mnemonic.find("v_max_f32") == std::string::npos ||
      ch13_dis->at(4).mnemonic.find("v_sqrt_f32") == std::string::npos) {
    std::fprintf(stderr, "Chapter 13 RDNA 2 disassembly failed\n");
    return 1;
  }

  const auto ch13_msl =
      ps5::shader_rdna2::compile_gfx1013_to_msl(ch13_words, ps5::shader_rdna2::ShaderStage::Compute);
  if (!ch13_msl.has_value()) {
    std::fprintf(stderr, "Chapter 13 RDNA 2 -> MSL compilation failed (%u)\n",
                 static_cast<unsigned>(ch13_msl.error()));
    return 1;
  }

  const auto ch13_gpu =
      ps5::gpu_metal::run_headless_compute_msl(ch13_msl->msl_source, ch13_msl->entry_point, input);
  if (!ch13_gpu.has_value()) {
    std::fprintf(stderr, "Metal execution of Chapter 13 RDNA 2 MSL failed (%u)\n",
                 static_cast<unsigned>(ch13_gpu.error()));
    return 1;
  }

  for (std::size_t i = 0; i < input.size(); ++i) {
    const float fma_val = input[i] * 2.0f + 1.0f;
    const float fmac_val = 0.5f * fma_val + fma_val;
    const float max_val = fmac_val > 4.0f ? fmac_val : 4.0f;
    const float expected = std::sqrt(max_val);
    if (std::fabs(ch13_gpu->output[i] - expected) > 1e-5f) {
      std::fprintf(stderr, "Chapter 13 mismatch at %zu: got %f, expected %f\n",
                   i, ch13_gpu->output[i], expected);
      return 1;
    }
  }

  // Verify MIMG (NSA=1 -> 3 dwords), s_clause, and s_endpgm_ordered_ps_done decoding
  const std::array<std::uint32_t, 5> misc_words = {
      0xBFA10001U,  // s_clause 1
      0xF0000002U,  // mimg (NSA=1 -> 3 dwords)
      0x00000000U,
      0x00000000U,
      0xBF9E0000U,  // s_endpgm_ordered_ps_done
  };
  const auto misc_dis = ps5::shader_rdna2::disassemble_gfx1013(misc_words);
  if (!misc_dis.has_value() || misc_dis->size() != 3 ||
      misc_dis->at(0).mnemonic.find("s_clause") == std::string::npos ||
      misc_dis->at(1).mnemonic.find("mimg_op") == std::string::npos ||
      misc_dis->at(2).byte_offset != 16U ||
      misc_dis->at(2).mnemonic.find("s_endpgm_ordered_ps_done") == std::string::npos) {
    std::fprintf(stderr, "MIMG NSA / s_clause / s_endpgm_ordered_ps_done disassembly failed\n");
    return 1;
  }

  // Verify guest shader translator: SOP2 + SMEM writes to s[106] (vcc_lo), MUBUF store bounds-checked via g_buf_dw
  const std::array<std::uint32_t, 8> guest_cs_words = {
      0x876A0100U,  // SOP2 s_and_b32 vcc_lo (106), s0, s1
      0xF4200100U,  // SMEM s_buffer_load_dword s4, s[0:3], 0
      0x00000000U,
      0xF4201A80U,  // SMEM s_buffer_load_dword vcc_lo (106), s[0:3], 4
      0x00000004U,
      0xE0702000U,  // MUBUF buffer_store_dwordx4 v0, v1, s[0:3], 0 idxen
      0x80000001U,
      0xBF810000U,  // s_endpgm
  };
  const auto guest_cs = ps5::shader_rdna2::compile_gfx1013_guest_shader(
      guest_cs_words, ps5::shader_rdna2::ShaderStage::Compute);
  if (!guest_cs.has_value() ||
      guest_cs->msl_source.find("s[106] = s[0] & s[1];") == std::string::npos ||
      guest_cs->msl_source.find("s[106] = ((sm_dw + 0U) < g_buf_dw[0])") == std::string::npos ||
      guest_cs->msl_source.find("g_buf_dw [[buffer(" + std::to_string(ps5::shader_rdna2::kGuestBufferLengthsIndex) + ")]]") == std::string::npos ||
      guest_cs->msl_source.find("g_buf_dw[" + std::to_string(ps5::shader_rdna2::kGuestBufferSlots) + "]") == std::string::npos ||
      guest_cs->msl_source.find("vcc") != std::string::npos ||
      guest_cs->msl_source.find("0x3FFFFU") != std::string::npos) {
    std::fprintf(stderr, "Guest RDNA 2 -> MSL translation check failed:\n%s\n",
                 guest_cs ? guest_cs->msl_source.c_str() : "<error>");
    return 1;
  }

  // iter27: buffer_load_format_xyzw must convert by the V# FORMAT field (word3[18:12]), not read raw dwords.
  const std::array<std::uint32_t, 3> fmt_load_words = {
      0xE00C2000U,  // MUBUF buffer_load_format_xyzw v0, v1, s[0:3], 0 idxen
      0x80000001U,
      0xBF810000U,  // s_endpgm
  };
  const auto fmt_load = ps5::shader_rdna2::compile_gfx1013_guest_shader(
      fmt_load_words, ps5::shader_rdna2::ShaderStage::Vertex);  // default PS5_BUF_FMT_STAGES = VS only
  if (!fmt_load.has_value() ||
      fmt_load->msl_source.find("mb_fetch_fmt(g_buf") == std::string::npos ||
      fmt_load->msl_source.find("(s[3] >> 12U) & 0x7FU") == std::string::npos ||
      fmt_load->msl_source.find("static inline uint4 mb_fetch_fmt") == std::string::npos) {
    std::fprintf(stderr, "Typed buffer format load check failed:\n%s\n",
                 fmt_load ? fmt_load->msl_source.c_str() : "<error>");
    return 1;
  }

  // iter28: re-loading the same descriptor (same table + offset) must reuse its buffer slot.
  const std::array<std::uint32_t, 9> dedup_words = {
      0xF4080206U, 0xFA000020U,  // s_load_dwordx4 s[8:11], s[12:13], 0x20
      0xF4200104U, 0xFA000000U,  // s_buffer_load_dword s4, s[8:11], 0
      0xF4080206U, 0xFA000020U,  // s_load_dwordx4 s[8:11], s[12:13], 0x20 (reload)
      0xF4200144U, 0xFA000000U,  // s_buffer_load_dword s5, s[8:11], 0
      0xBF810000U,               // s_endpgm
  };
  const auto dedup = ps5::shader_rdna2::compile_gfx1013_guest_shader(
      dedup_words, ps5::shader_rdna2::ShaderStage::Compute);
  if (!dedup.has_value() || dedup->num_buffers != 2U || dedup->slot_overflows != 0U) {
    std::fprintf(stderr, "Descriptor slot dedup check failed: bufs=%u\n%s\n", dedup ? dedup->num_buffers : 0U,
                 dedup ? dedup->msl_source.c_str() : "<error>");
    return 1;
  }

  // iter28: VOP1 ops that were silently dropped (ffbh/cvt_flr) and M0-relative VGPR moves.
  const std::array<std::uint32_t, 6> vop1_words = {
      0x7E027319U,  // v_ffbh_u32_e32 v1, v25
      0x7E181B0CU,  // v_cvt_flr_i32_f32_e32 v12, v12
      0xBEFC0310U,  // s_mov_b32 m0, s16
      0x7EF4876FU,  // v_movrels_b32_e32 v122, v111
      0x7EDE857AU,  // v_movreld_b32_e32 v111, v122
      0xBF810000U,  // s_endpgm
  };
  const auto vop1 = ps5::shader_rdna2::compile_gfx1013_guest_shader(
      vop1_words, ps5::shader_rdna2::ShaderStage::Compute);
  if (!vop1.has_value()) return 1;
  {
    const auto& m = vop1->msl_source;
    const char* needles[] = {"clz(v[25])", "int(floor(as_type<float>(v[12])))", "m0 = s[16];",
                             "v[111U + m0]", "mr_i = 111U + m0"};
    for (const char* nd : needles) {
      if (m.find(nd) == std::string::npos) {
        std::fprintf(stderr, "VOP1/movrel check failed: missing '%s'\n%s\n", nd, m.c_str());
        return 1;
      }
    }
  }

  // iter28: s_andn1_saveexec_b64 vcc, vcc must read vcc before overwriting it with the saved EXEC.
  const std::array<std::uint32_t, 2> saveexec_words = {0xBEEA376AU, 0xBF810000U};
  const auto saveexec = ps5::shader_rdna2::compile_gfx1013_guest_shader(
      saveexec_words, ps5::shader_rdna2::ShaderStage::Compute);
  if (!saveexec.has_value()) return 1;
  {
    const auto& m = saveexec->msl_source;
    const auto p_src = m.find("se_src0 = ((s[106]) != 0U)");
    const auto p_dst = m.find("s[106] = (exec_on ? 0xFFFFFFFFU : 0U)");
    if (p_src == std::string::npos || p_dst == std::string::npos || p_src > p_dst ||
        m.find("exec_on && (!se_src0)") == std::string::npos) {
      std::fprintf(stderr, "saveexec src/dst aliasing check failed:\n%s\n", m.c_str());
      return 1;
    }
  }

  const std::array<std::uint32_t, 6> lds_program = {
      0xd8340000U, 0x00000100U, 0xbf8a0000U, 0xd8d80000U, 0x03000002U, 0xbf810000U};
  auto lds = ps5::shader_rdna2::compile_gfx1013_guest_shader(
      lds_program, ps5::shader_rdna2::ShaderStage::Compute);
  if (!lds) return 1;
  // Supply the guest entry registers and expose its read result through the test runner.
  auto& kernel = lds->msl_source;
  kernel.replace(kernel.find("[[buffer(2)]]"), 13,
                 "[[buffer(0)]], device float* result [[buffer(1)]]");
  kernel.insert(kernel.find("  v[0] = tid.x;") + std::string("  v[0] = tid.x; v[1] = tid.y; v[2] = tid.z;").size(),
                "\n  v[0] = tid.x * 4; v[1] = tid.x + 17; v[2] = (31 - tid.x) * 4;\n");
  kernel.insert(kernel.find("return;"), "result[tid.x] = float(v[3]); ");
  const auto exchanged = ps5::gpu_metal::run_headless_compute_msl(kernel, lds->entry_point, input);
  if (!exchanged) return 1;
  for (unsigned lane = 0; lane < 32; ++lane) {
    if (exchanged->output[lane] != float(48 - lane)) return 1;
  }

  // Verify Wolverine benchmark RDNA2 opcodes: v_readfirstlane_b32, v_permlanex16_b32, s_memrealtime, s_swappc_b64
  {
    const std::array<std::uint32_t, 7> bench_cs_words = {
        0x7E0A0501U,  // VOP1 v_readfirstlane_b32 s5, v1  (enc=0x3F, dst=5, op=2, src0=257=v1)
        0xD7780002U,  // VOP3 v_permlanex16_b32 v2, v1, s0, s1 (enc=0x35, op=0x378, vdst=2)
        0x00040101U,  // s0=257(v1), s1=0(s0), s2=1(s1)
        0xF4940180U,  // SMEM s_memrealtime s[6:7] (enc=0x3D, op=0x25, sdst=6)
        0x00000000U,
        0xBE882102U,  // SOP1 s_swappc_b64 s[8:9], s[2:3] (enc=0x17D, sdst=8, op=0x21, ssrc0=2; 0x20 = s_setpc_b64 per llvm-mc gfx1013)
        0xBF810000U,  // s_endpgm
    };
    const auto bench_cs = ps5::shader_rdna2::compile_gfx1013_guest_shader(
        bench_cs_words, ps5::shader_rdna2::ShaderStage::Compute);
    if (!bench_cs.has_value() ||
        bench_cs->msl_source.find("simd_broadcast_first(v[1])") == std::string::npos ||
        bench_cs->msl_source.find("simd_shuffle(v[1], ushort(pl_src))") == std::string::npos ||
        bench_cs->msl_source.find("shader_clk += 4096U; s[6] = uint(shader_clk);") == std::string::npos ||
        bench_cs->msl_source.find("s[8] = 24U;") == std::string::npos) {
      std::fprintf(stderr, "Wolverine benchmark RDNA2 opcode lowering check failed:\n%s\n",
                   bench_cs ? bench_cs->msl_source.c_str() : "<error>");
      return 1;
    }
  }

  // grokie iter19: loop-exit regressions (translated loops that never exited hit the CFG cap).
  // Runs the generated MSL on 32 threads (one simdgroup = one wave32); a cap hit writes -1.
  {
    auto run_loop_kernel = [&](const std::vector<std::uint32_t>& words, const char* name,
                               const std::string& result_expr,
                               const std::function<float(unsigned)>& expect) -> bool {
      auto cs = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          words, ps5::shader_rdna2::ShaderStage::Compute);
      if (!cs) { std::fprintf(stderr, "%s: compile failed\n", name); return false; }
      std::string k = cs->msl_source;
      auto replace_all = [&](const std::string& from, const std::string& to) {
        for (std::size_t pos = k.find(from); pos != std::string::npos; pos = k.find(from, pos + to.size())) {
          k.replace(pos, from.size(), to);
        }
      };
      replace_all("constant uint* s_regs [[buffer(2)]]", "device float* result [[buffer(1)]]");
      replace_all(",\n  constant uint* g_dispcap [[buffer(0)]]", "");
      replace_all(",\n  device atomic_uint* g_loopcap [[buffer(1)]]", "");
      replace_all("  uint v[128] = {0};\n", "  const uint s_regs[26] = {0}; const uint g_dispcap[4] = {0U, 0U, 0U, 0U};\n  uint v[128] = {0};\n");
      replace_all("return;", "{ result[tid.x] = " + result_expr + "; return; }");
      replace_all("const uint dsl = min(s_regs[20], 4095U); if (atomic_fetch_add_explicit(&g_loopcap[dsl], 1U, memory_order_relaxed) == 0xFFFFFFFFU) atomic_fetch_add_explicit(&g_loopcap[8192U + dsl * 512U + 272U], 1U, memory_order_relaxed); atomic_store_explicit(&g_loopcap[4096U + dsl], pc, memory_order_relaxed); break;",
                  "result[tid.x] = -1.0f; return;");
      replace_all("const uint dsl = min(s_regs[20], 4095U); atomic_fetch_add_explicit(&g_loopcap[dsl], 1U, memory_order_relaxed); atomic_store_explicit(&g_loopcap[4096U + dsl], pc, memory_order_relaxed); break;",
                  "result[tid.x] = -1.0f; return;");
      replace_all("  { const uint dsl3 = min(s_regs[20], 4095U); device atomic_uint* dh = g_loopcap + 8192U + dsl3 * 512U; atomic_fetch_add_explicit(&dh[280U + min(cfg_back / 8U, 199U)], 1U, memory_order_relaxed); atomic_fetch_max_explicit(&dh[271U], cfg_back, memory_order_relaxed); }\n", "");  // R300 backedge hist (env-gated)
      replace_all("  if (!cfg_run && cfg_back > 0U) { const uint dsl = min(s_regs[20], 4095U); device atomic_uint* dd = g_loopcap + 8192U + dsl * 512U; atomic_fetch_max_explicit(&dd[269U], cfg_back, memory_order_relaxed); atomic_fetch_add_explicit(&dd[270U], 1U, memory_order_relaxed); }\n",
                  "");
      if (const std::size_t tail = k.rfind("\n}\n"); tail != std::string::npos) {
        k.insert(tail, "\n  result[tid.x] = " + result_expr + ";");  // fall-off-the-end exit
      }
      std::vector<float> in(32U, 0.0f);
      const auto r = ps5::gpu_metal::run_headless_compute_msl(k, cs->entry_point, in);
      if (!r || r->output.size() < 32U) { std::fprintf(stderr, "%s: run failed\n%s\n", name, k.c_str()); return false; }
      for (unsigned lane = 0; lane < 32U; ++lane) {
        if (r->output[lane] != expect(lane)) {
          std::fprintf(stderr, "%s: lane %u got %f want %f\n%s\n", name, lane, r->output[lane], expect(lane), k.c_str());
          return false;
        }
      }
      return true;
    };
    // Waterfall loop (LLVM non-uniform-value idiom). Old translation never removed the finished
    // lane because exec read as 1 while the saved mask was ~0 (1 ^ ~0 != 0).
    const std::vector<std::uint32_t> waterfall = {
        0x7E080500U,  // 0: v_readfirstlane_b32 s4, v0
        0x7D840004U,  // 1: v_cmp_eq_u32 vcc, s4, v0
        0xBE853C6AU,  // 2: s_and_saveexec_b32 s5, vcc_lo
        0x7E060204U,  // 3: v_mov_b32 v3, s4
        0x897E057EU,  // 4: s_xor_b32 exec_lo, exec_lo, s5
        0xBF89FFFAU,  // 5: s_cbranch_execnz 0
        0xBF810000U,  // 6: s_endpgm
    };
    if (!run_loop_kernel(waterfall, "waterfall loop", "float(v[3])",
                         [](unsigned lane) { return float(lane); })) {
      return 1;
    }
    // Truncated program (no s_endpgm in the read window): the final CFG block used to end in a
    // bare "break;" that re-ran it forever. This was the loop-cap storm in 0x71d02d3b00 etc.
    const std::vector<std::uint32_t> truncated = {
        0xBF850001U,  // 0: s_cbranch_scc1 2
        0x7E060285U,  // 1: v_mov_b32 v3, 5
        0x7E060287U,  // 2: v_mov_b32 v3, 7   (window ends here)
    };
    if (!run_loop_kernel(truncated, "truncated tail block", "float(v[3])",
                         [](unsigned) { return 7.0f; })) {
      return 1;
    }
    // "for each set bit" loop (s_ff1_i32_b32 + s_bitset0_b32), the 0x71d02d3b00 light loop idiom.
    const std::vector<std::uint32_t> bitloop = {
        0xBEA703FFU, 0x00008421U,  // 0: s_mov_b32 s39, 0x8421
        0xBEA80380U,               // 2: s_mov_b32 s40, 0
        0xBF078027U,               // 3: s_cmp_lg_u32 s39, 0
        0xBF840004U,               // 4: s_cbranch_scc0 9
        0xBEB81327U,               // 5: s_ff1_i32_b32 s56, s39
        0x80288128U,               // 6: s_add_u32 s40, s40, 1
        0xBEA71B38U,               // 7: s_bitset0_b32 s39, s56
        0xBF82FFFAU,               // 8: s_branch 3
        0x7E060228U,               // 9: v_mov_b32 v3, s40
        0xBF810000U,               // 10: s_endpgm
    };
    if (!run_loop_kernel(bitloop, "ff1/bitset0 loop", "float(v[3])", [](unsigned) { return 4.0f; })) {
      return 1;
    }
    // DPP row_shr inclusive prefix sum (v_add_nc_u32_dpp row_shr:1,2,4,8): lane l -> (l & 15) + 1.
    const std::vector<std::uint32_t> dpp_scan = {
        0x7E020281U,               // v_mov_b32 v1, 1
        0x4A0202FAU, 0xFF011101U,  // v_add_nc_u32_dpp v1, v1, v1 row_shr:1
        0x4A0202FAU, 0xFF011201U,  // row_shr:2
        0x4A0202FAU, 0xFF011401U,  // row_shr:4
        0x4A0202FAU, 0xFF011801U,  // row_shr:8
        0xBF810000U,               // s_endpgm
    };
    if (!run_loop_kernel(dpp_scan, "dpp row_shr scan", "float(v[1])",
                         [](unsigned lane) { return float((lane & 15U) + 1U); })) {
      return 1;
    }
    // Scalar counted loop on s_cmpk + 64-bit add carry (s_add_u32 / s_addc_u32).
    const std::vector<std::uint32_t> sloop = {
        0xB0060000U,  // 0: s_movk_i32 s6, 0
        0xB7860001U,  // 1: s_addk_i32 s6, 1
        0xB686000AU,  // 2: s_cmpk_lt_u32 s6, 10
        0xBF85FFFDU,  // 3: s_cbranch_scc1 1
        0xBE8803C1U,  // 4: s_mov_b32 s8, -1
        0x80078108U,  // 5: s_add_u32 s7, s8, 1    (SCC = carry = 1)
        0x82098080U,  // 6: s_addc_u32 s9, 0, 0    (= 1)
        0x7E060206U,  // 7: v_mov_b32 v3, s6
        0x7E080209U,  // 8: v_mov_b32 v4, s9
        0xBF810000U,  // 9: s_endpgm
    };
    if (!run_loop_kernel(sloop, "s_cmpk loop + carry", "float(v[3]) + 1000.0f * float(v[4])",
                         [](unsigned) { return 1010.0f; })) {
      return 1;
    }
    // grokie iter20: s_getpc_b64 (byte address of next insn; base s_regs[24..25] = 0 here) and
    // 64-bit integer VOPC. Old code compared only the low dwords (0 > 5, 7 < 5 -> both false).
    const std::vector<std::uint32_t> cmp64 = {
        0xBE881F00U,               // 0: s_getpc_b64 s[8:9]       -> s8 = 4
        0x7E0A0208U,               // 1: v_mov_b32 v5, s8
        0xBE840380U,               // 2: s_mov_b32 s4, 0
        0xBE850381U,               // 3: s_mov_b32 s5, 1          s[4:5] = 1<<32
        0x7E020285U,               // 4: v_mov_b32 v1, 5
        0x7E040280U,               // 5: v_mov_b32 v2, 0          v[1:2] = 5
        0x7DC80204U,               // 6: v_cmp_gt_u64 vcc, s[4:5], v[1:2]   (true)
        0xD5010003U, 0x01A90280U,  // 7: v_cndmask_b32_e64 v3, 0, 1, vcc
        0xBE840387U,               // 9: s_mov_b32 s4, 7
        0xBE8503C1U,               // 10: s_mov_b32 s5, -1        s[4:5] = -(2^32) + 7 < 0
        0x7D420204U,               // 11: v_cmp_lt_i64 vcc, s[4:5], v[1:2]  (true)
        0xD5010004U, 0x01A90280U,  // 12: v_cndmask_b32_e64 v4, 0, 1, vcc
        0xBF810000U,               // 14: s_endpgm
    };
    // grokie iter20: vcc read as VALU data = real ballot (simd_ballot), v_mbcnt lane counting and
    // v_lshrrev_b64 on a lane mask (the wave64 BVH-refit idiom in cs 0x13400a500 / 0x135f9a500).
    const std::vector<std::uint32_t> ballot32 = {
        0x7D880088U,               // v_cmp_gt_u32 vcc, 8, v0      (lanes 0..7)
        0x7E06026AU,               // v_mov_b32 v3, vcc_lo          -> 0xFF
        0xD7650004U, 0x020100C1U,  // v_mbcnt_lo_u32_b32 v4, -1, 0  -> lane
        0xD7000005U, 0x0200D504U,  // v_lshrrev_b64 v[5:6], v4, vcc -> 0xFF >> lane
        0xBF810000U,
    };
    const auto ballot_expect = [](unsigned lane) {
      return 255.0f + 1000.0f * float(lane) + 10000.0f * float(0xFFU >> lane);
    };
    if (!run_loop_kernel(ballot32, "wave32 vcc ballot + mbcnt + lshrrev_b64",
                         "float(v[3]) + 1000.0f * float(v[4]) + 10000.0f * float(v[5])", ballot_expect)) {
      return 1;
    }
    const std::vector<std::uint32_t> ballot64 = {
        0xBEFE04C1U,               // s_mov_b64 exec, -1   (marks the program wave64)
        0x7D880088U, 0x7E06026AU, 0xD7650004U, 0x020100C1U, 0xD7000005U, 0x0200D504U,
        0xD7660004U, 0x020208C1U,  // v_mbcnt_hi_u32_b32 v4, -1, v4 (lower half adds 0)
        0x7E0E026BU,               // v_mov_b32 v7, vcc_hi  (lower half of a wave64 -> 0)
        0xBF810000U,
    };
    if (!run_loop_kernel(ballot64, "wave64 lower-half ballot",
                         "float(v[3]) + 1000.0f * float(v[4]) + 10000.0f * float(v[5]) + 3000000.0f * float(v[7])",
                         ballot_expect)) {
      return 1;
    }
    // grokie iter21: LDS ds_write/read_addtid_b32 (cs 0x71d03a4600 stages its loop bound this way),
    // ds_add_rtn_u32 (was dropped -> stale vdst) and ds_bpermute_b32 (was dropped).
    const std::vector<std::uint32_t> lds_ops = {
        0x16020083U,                            // v_mul_u32_u24 v1, 3, v0
        0xDAC00100U, 0x00000100U,               // ds_write_addtid_b32 v1 offset:256
        0xD7460004U, 0x03FD0500U, 0x00000100U,  // v_lshl_add_u32 v4, v0, 2, 0x100
        0xDAC40100U, 0x0C000000U,               // ds_read_addtid_b32 v12 offset:256
        0xD8D80000U, 0x03000004U,               // ds_read_b32 v3, v4
        0x7E0C0280U,                            // v_mov_b32 v6, 0
        0x7E0E0281U,                            // v_mov_b32 v7, 1
        0xD8800000U, 0x05000706U,               // ds_add_rtn_u32 v5, v6, v7
        0xBF8CC07FU,                            // s_waitcnt lgkmcnt(0)
        0xBF8A0000U,                            // s_barrier
        0xD8D80000U, 0x08000006U,               // ds_read_b32 v8, v6      -> 32
        0x3A14009FU,                            // v_xor_b32 v10, 31, v0
        0x34141482U,                            // v_lshlrev_b32 v10, 2, v10
        0xDACC0000U, 0x0B00000AU,               // ds_bpermute_b32 v11, v10, v0 -> 31 - lane
        0xBF8CC07FU,                            // s_waitcnt lgkmcnt(0)
        0xBF810000U,                            // s_endpgm
    };
    if (!run_loop_kernel(lds_ops, "LDS addtid + add_rtn + bpermute",
                         "float(v[3]) + 100.0f * float(v[12]) + 10000.0f * float(v[11]) + "
                         "(v[8] == 32U ? 400000.0f : 0.0f) + (v[5] < 32U ? 0.0f : 0.5f)",
                         [](unsigned lane) {
                           return float(3U * lane) + 100.0f * float(3U * lane) + 10000.0f * float(31U - lane) +
                                  400000.0f;
                         })) {
      return 1;
    }
    if (!run_loop_kernel(cmp64, "s_getpc_b64 + v_cmp_*64", "float(v[3]) + 10.0f * float(v[4]) + 100.0f * float(v[5])",
                         [](unsigned) { return 411.0f; })) {
      return 1;
    }
  }

  // iter25 (grokie): MRT export translation. exp mrt0 (32_ABGR), exp mrt1 compr (FP16),
  // exp mrt2 compr done (UNORM16), exp mrt3 compr (UINT16 -> float target) + s_endpgm.
  {
    const std::array<std::uint32_t, 9> mrt_ps = {
        0xF800000FU, 0x03020100U,  // exp mrt0 v0, v1, v2, v3
        0xF800041FU, 0x00000504U,  // exp mrt1 v4, v5 compr
        0xF800042FU, 0x00000706U,  // exp mrt2 v6, v7 compr
        0xF8000C3FU, 0x00000908U,  // exp mrt3 v8, v9 compr done
        0xBF810000U,               // s_endpgm
    };
    ps5::shader_rdna2::FragmentOutputDesc fd{};
    fd.col_format = 0x9U | (0x4U << 4U) | (0x5U << 8U) | (0x7U << 12U);
    const auto mrt = ps5::shader_rdna2::compile_gfx1013_guest_shader(
        mrt_ps, ps5::shader_rdna2::ShaderStage::Fragment, &fd);
    if (!mrt.has_value()) {
      std::fprintf(stderr, "MRT PS translation failed\n");
      return 1;
    }
    const std::string& m = mrt->msl_source;
    const char* need[] = {"[[color(0)]]", "[[color(1)]]", "[[color(2)]]", "[[color(3)]]",
                          "fout.c1 = float4(float(as_type<half2>(v[4]).x)",
                          "unpack_unorm2x16_to_float(v[6]).x", "* (1.0f / 65535.0f)",
                          "return fout;"};
    for (const char* n : need) {
      if (m.find(n) == std::string::npos) {
        std::fprintf(stderr, "MRT PS MSL missing '%s'\n%s\n", n, m.c_str());
        return 1;
      }
    }
    if (mrt->mrt_export_mask != 0x0FU) {
      std::fprintf(stderr, "MRT export mask %#x != 0xf\n", mrt->mrt_export_mask);
      return 1;
    }
    std::string err;
    if (!ps5::gpu_metal::metal_compile_msl_ok(m, err)) {
      std::fprintf(stderr, "MRT PS MSL does not compile: %s\n%s\n", err.c_str(), m.c_str());
      return 1;
    }
    // Integer outputs + 32-bit formats.
    ps5::shader_rdna2::FragmentOutputDesc fi{};
    fi.col_format = 0x1U | (0x2U << 4U) | (0x8U << 8U) | (0x3U << 12U);
    fi.kind = {1U, 0U, 2U, 0U, 0U, 0U, 0U, 0U};
    const auto mi = ps5::shader_rdna2::compile_gfx1013_guest_shader(
        mrt_ps, ps5::shader_rdna2::ShaderStage::Fragment, &fi);
    if (!mi.has_value() || mi->msl_source.find("uint4 c0 [[color(0)]]") == std::string::npos ||
        mi->msl_source.find("int4 c2 [[color(2)]]") == std::string::npos ||
        !ps5::gpu_metal::metal_compile_msl_ok(mi->msl_source, err)) {
      std::fprintf(stderr, "MRT int PS failed: %s\n%s\n", err.c_str(), mi ? mi->msl_source.c_str() : "");
      return 1;
    }
    // Legacy path unchanged without a descriptor.
    const auto legacy = ps5::shader_rdna2::compile_gfx1013_guest_shader(
        mrt_ps, ps5::shader_rdna2::ShaderStage::Fragment);
    if (!legacy.has_value() || legacy->msl_source.find("return mrt0;") == std::string::npos ||
        legacy->msl_source.find("[[color(1)]]") != std::string::npos) {
      std::fprintf(stderr, "legacy PS path changed\n");
      return 1;
    }
    // PM4 capture of MRT1 base/info/dims, SPI_SHADER_COL_FORMAT, CB_SHADER_MASK, DB_Z_READ_BASE.
    const std::array<std::uint32_t, 23> pm4 = {
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2), 0x0327U, 0x12345678U,  // CB_COLOR1_BASE
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2), 0x0391U, 0x71U,        // CB_COLOR1_BASE_EXT
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2), 0x032BU, 0x00000028U,  // CB_COLOR1_INFO
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2), 0x01C5U, 0x00000049U,  // SPI_SHADER_COL_FORMAT
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2), 0x0012U, 0x00ABCD00U,  // DB_Z_READ_BASE
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2), 0x003B1U - 0x3B1U + 0x3B1U, 0x0167C59FU,  // CB_COLOR1_ATTRIB2 dims
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4DrawIndexAuto, 1), 3U,
        0U, 0U,
    };
    const auto parsed = ps5::gpu_metal::process_pm4_stream(std::span<const std::uint32_t>(pm4.data(), 20));
    if (!parsed.has_value() || parsed->draws.empty()) {
      std::fprintf(stderr, "PM4 MRT parse failed\n");
      return 1;
    }
    const auto& dm = parsed->draws.back().mrt;
    if (dm.base(1) != ((0x12345678ULL << 8U) | (0x71ULL << 40U)) || dm.info[1] != 0x28U ||
        dm.spi_col_format != 0x49U || dm.z_read_base() != (0x00ABCD00ULL << 8U) || dm.dims[1] != 0x0167C59FU) {
      std::fprintf(stderr, "PM4 MRT capture wrong: base1=%#llx info1=%#x col=%#x zr=%#llx dims1=%#x\n",
                   static_cast<unsigned long long>(dm.base(1)), dm.info[1], dm.spi_col_format,
                   static_cast<unsigned long long>(dm.z_read_base()), dm.dims[1]);
      return 1;
    }
    std::fprintf(stdout, "PASS: MRT export translation + PM4 MRT/depth register capture\n");
    // iter26: a VS using v_mbcnt (wave-lane op) must declare wlane and compile.
    {
      const std::vector<std::uint32_t> vs = {0xD7650001U, 0x000101C1U,  // v_mbcnt_lo_u32_b32 v1, -1, 0
                                             0xF80008CFU, 0x03020100U,  // exp pos0 v0..v3 done
                                             0xBF810000U};              // s_endpgm
      auto vm = ps5::shader_rdna2::compile_gfx1013_guest_shader(vs, ps5::shader_rdna2::ShaderStage::Vertex);
      std::string verr;
      if (!vm.has_value() || vm->msl_source.find("wlane") == std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(vm->msl_source, verr)) {
        std::fprintf(stderr, "FAIL: VS with v_mbcnt does not compile: %s\n", verr.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: VS wave-lane op (wlane) compiles\n");
    }
    // iter26: a CS storing to two different image T#s gets g_img0 and g_img1.
    {
      const std::vector<std::uint32_t> cs = {0xF0200F08U, 0x00000400U,   // image_store v[4:7], v[0:1], s[0:7] 2D
                                             0xF0200F08U, 0x00020400U,   // image_store v[4:7], v[0:1], s[8:15] 2D
                                             0xBF810000U};
      auto cm = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs, ps5::shader_rdna2::ShaderStage::Compute);
      std::string cerr2;
      if (!cm.has_value() || cm->num_img_extra != 1U || cm->msl_source.find("g_img1.write") == std::string::npos ||
          cm->msl_source.find("g_img0.write") == std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(cm->msl_source, cerr2)) {
        std::fprintf(stderr, "FAIL: multi-image CS (extra=%u): %s\n", cm ? cm->num_img_extra : 99U, cerr2.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: CS multi-image stores -> g_img0 + g_img1\n");
    }
    // iter26: v_interp_mov_f32 reads the flat raw-bit varying; the VS writes the flat copy.
    {
      const std::vector<std::uint32_t> ps = {0xC80E0502U,                // v_interp_mov_f32 v3, p0, attr1.y
                                             0xF800180FU, 0x03030303U,   // exp mrt0 v3,v3,v3,v3 done vm
                                             0xBF810000U};
      const std::vector<std::uint32_t> vs = {0xF800020FU, 0x03020100U,   // exp param0 v0..v3
                                             0xF80008CFU, 0x03020100U,   // exp pos0 done
                                             0xBF810000U};
      auto pm = ps5::shader_rdna2::compile_gfx1013_guest_shader(ps, ps5::shader_rdna2::ShaderStage::Fragment);
      auto vm2 = ps5::shader_rdna2::compile_gfx1013_guest_shader(vs, ps5::shader_rdna2::ShaderStage::Vertex);
      std::string e1, e2;
      if (!pm.has_value() || !vm2.has_value() || pm->msl_source.find("in.f1.y") == std::string::npos ||
          vm2->msl_source.find("out.f0 = uint4(") == std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(pm->msl_source, e1) ||
          !ps5::gpu_metal::metal_compile_msl_ok(vm2->msl_source, e2)) {
        std::fprintf(stderr, "FAIL: flat interp (v_interp_mov): %s | %s\n", e1.c_str(), e2.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: v_interp_mov_f32 -> flat raw-bit varying\n");
    }
    // gemini 30b: VOP3 v_cubeid/sc/tc/ma_f32, v_mad_u32_u24, v_med3_i32/u32, v_bfm_b32, v_bcnt_u32_b32, v_max3_f16.
    {
      const std::vector<std::uint32_t> cs = {
          0xD5440004U, 0x04080500U,  // v_cubeid_f32 v4, v0, v2, v1
          0xD5450005U, 0x04080500U,  // v_cubesc_f32 v5, v0, v2, v1
          0xD5460006U, 0x04080500U,  // v_cubetc_f32 v6, v0, v2, v1
          0xD5470007U, 0x04080500U,  // v_cubema_f32 v7, v0, v2, v1
          0xD5430008U, 0x04080500U,  // v_mad_u32_u24 v8, v0, v2, v1
          0xD5580009U, 0x04080500U,  // v_med3_i32 v9, v0, v2, v1
          0xD559000AU, 0x04080500U,  // v_med3_u32 v10, v0, v2, v1
          0xD763000BU, 0x00020500U,  // v_bfm_b32 v11, v0, v2
          0xD764000CU, 0x00020500U,  // v_bcnt_u32_b32 v12, v0, v2
          0xD754780DU, 0x04080500U,  // v_max3_f16 v13, v0, v2, v1 op_sel:[1,1,1,1]
          0xBF810000U};              // s_endpgm
      auto cm = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs, ps5::shader_rdna2::ShaderStage::Compute);
      std::string err30b;
      if (!cm.has_value() ||
          cm->msl_source.find("ax = fabs(cx)") == std::string::npos ||
          cm->msl_source.find("2.0f * max(max(ax, ay), az)") == std::string::npos ||
          cm->msl_source.find("0xFFFFFFU") == std::string::npos ||
          cm->msl_source.find("popcount(") == std::string::npos ||
          cm->msl_source.find("as_type<half>(ushort(") == std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(cm->msl_source, err30b)) {
        std::fprintf(stderr, "FAIL: gemini 30b VOP3 cube/med3/bfm/bcnt/f16: %s\n", err30b.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: VOP3 cube/mad24/med3/bfm/bcnt/f16 compile\n");
    }
    // gemini 30c: VOP3 v_cndmask_b32 neg/abs modifiers, EXP_MRTZ depth export, and EXP vm+done discard_fragment().
    {
      const std::vector<std::uint32_t> ps = {
          0xD5010001U, 0x20120301U,  // v_cndmask_b32 v1, -v1, v1, s[4:5] (neg=0x1)
          0xD5010007U, 0x40121108U,  // v_cndmask_b32 v7, v8, -v8, s[4:5] (neg=0x2)
          0xF8000081U, 0x00000006U,  // exp mrtz v6, off, off, off
          0xF8001C0FU, 0x00000000U,  // exp mrt0 v0, off, v0, off done compr vm
          0xBF810000U};              // s_endpgm
      ps5::shader_rdna2::FragmentOutputDesc fdesc{};
      fdesc.col_format = 0x4U;
      fdesc.has_depth_attachment = true;
      auto pm = ps5::shader_rdna2::compile_gfx1013_guest_shader(ps, ps5::shader_rdna2::ShaderStage::Fragment, &fdesc);
      fdesc.has_depth_attachment = false;
      auto pm_noz = ps5::shader_rdna2::compile_gfx1013_guest_shader(ps, ps5::shader_rdna2::ShaderStage::Fragment, &fdesc);
      std::string err30c;
      if (!pm.has_value() || !pm_noz.has_value() ||
          pm->msl_source.find("(v[1] ^ 0x80000000U)") == std::string::npos ||
          pm->msl_source.find("(v[8] ^ 0x80000000U)") == std::string::npos ||
          pm->msl_source.find("float depth [[depth(any)]];") == std::string::npos ||
          pm->msl_source.find("fout.depth = as_type<float>(v[6]);") == std::string::npos ||
          pm->msl_source.find("if (!exec_on) { discard_fragment(); }") == std::string::npos ||
          pm_noz->msl_source.find("[[depth(any)]]") != std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(pm->msl_source, err30c) ||
          !ps5::gpu_metal::metal_compile_msl_ok(pm_noz->msl_source, err30c)) {
        std::fprintf(stderr, "FAIL: gemini 30c cndmask_neg/mrtz/discard: %s\n", err30c.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: VOP3 cndmask neg/abs + EXP_MRTZ + EXP vm discard compile\n");
    }
    // gemini 31e (Claude Phase 0 §4): NGG subgroup tiling, gs_tg_info/merged_wave_info round-trip, and Mesh+Object MSL compile.
    {
      auto tile_subgroups = [](std::uint32_t vcnt, std::uint32_t per) -> std::vector<std::pair<std::uint32_t, std::uint32_t>> {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
        const std::uint32_t groups = (vcnt + per - 1U) / per;
        for (std::uint32_t g = 0U; g < groups; ++g) {
          const std::uint32_t first = g * per;
          const std::uint32_t n = std::min(per, vcnt - first);
          out.push_back({first, n});
        }
        return out;
      };
      constexpr std::uint32_t kPer = 64U;
      const std::uint32_t cases[5] = {0U, 1U, kPer, kPer + 1U, 3U * kPer};
      const std::size_t expect_g[5] = {0U, 1U, 1U, 2U, 3U};
      for (int ci = 0; ci < 5; ++ci) {
        const auto subs = tile_subgroups(cases[ci], kPer);
        std::uint32_t covered = 0U;
        for (const auto& [first, n] : subs) {
          if (first != covered || n == 0U || n > kPer) {
            std::fprintf(stderr, "FAIL: gemini 31e subgroup tiling gap/overlap for vcnt=%u\n", cases[ci]);
            return 1;
          }
          const std::uint32_t gs_tg_info = (n << 22U) | (n << 12U);
          const std::uint32_t dec_v = (gs_tg_info >> 12U) & 0x1FFU;  // S_BFE_U32 0x9000C
          const std::uint32_t dec_p = (gs_tg_info >> 22U) & 0x1FFU;  // S_BFE_U32 0x90016
          if (dec_v != n || dec_p != n) {
            std::fprintf(stderr, "FAIL: gemini 31e gs_tg_info round-trip mismatch for n=%u\n", n);
            return 1;
          }
          covered += n;
        }
        if (subs.size() != expect_g[ci] || covered != cases[ci]) {
          std::fprintf(stderr, "FAIL: gemini 31e subgroup count mismatch for vcnt=%u\n", cases[ci]);
          return 1;
        }
      }
      // Minimal NGG primitive shader with EXP_PRIM (target 20) + EXP_POS0 (target 12) + S_ENDPGM.
      const std::vector<std::uint32_t> ngg = {
          0xF8000141U, 0x00000000U,  // exp prim v0, off, off, off (tgt=20)
          0xF80008CFU, 0x03020100U,  // exp pos0 v0, v1, v2, v3 done (tgt=12)
          0xBF810000U};              // s_endpgm
      auto mm = ps5::shader_rdna2::compile_gfx1013_guest_shader(ngg, ps5::shader_rdna2::ShaderStage::Mesh);
      std::string err31e;
      if (!mm.has_value() || !mm->has_exp_prim ||
          mm->msl_source.find("[[object]] void guest_object_main(") == std::string::npos ||
          mm->msl_source.find("[[mesh]] void guest_mesh_main(") == std::string::npos ||
          mm->msl_source.find("NggPayload") == std::string::npos ||
          mm->msl_source.find("g_ngg_probe") == std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(mm->msl_source, err31e)) {
        std::fprintf(stderr, "FAIL: gemini 31e NGG Object+Mesh MSL compile: %s\n", err31e.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: NGG Phase 0 subgroup tiling + gs_tg_info + Object+Mesh MSL compile\n");
    }
    // gemini 31g/31h: RDNA2 MUBUF 32-bit buffer atomics + multi-UAV gated behind PS5_MUBUF_ATOMICS=1 (default OFF).
    {
      const std::vector<std::uint32_t> cs_at = {
          (0x38U << 26U) | (50U << 18U) | (1U << 14U) | (1U << 13U),
          (128U << 24U) | (2U << 16U) | (3U << 8U) | 7U,
          (0x38U << 26U) | (4U << 18U) | (1U << 13U),
          (128U << 24U) | (2U << 16U) | (5U << 8U) | 0U,
          (0x38U << 26U) | (50U << 18U) | (1U << 13U),
          (128U << 24U) | (1U << 16U) | (0U << 8U) | 7U,
          0xBF810000U};
      // Default OFF: atomics must be gated off.
      unsetenv("PS5_MUBUF_ATOMICS");
      auto cm_off = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs_at, ps5::shader_rdna2::ShaderStage::Compute);
      if (!cm_off.has_value() || cm_off->msl_source.find("atomic_fetch_add_explicit(ap") != std::string::npos) {
        std::fprintf(stderr, "FAIL: gemini 31h MUBUF atomics not gated OFF by default\n");
        return 1;
      }
      // Opt-in ON: atomics + multi-UAV compile cleanly.
      setenv("PS5_MUBUF_ATOMICS", "1", 1);
      auto cm = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs_at, ps5::shader_rdna2::ShaderStage::Compute);
      unsetenv("PS5_MUBUF_ATOMICS");
      std::string err31g;
      if (!cm.has_value() || !cm->writes_memory || !cm->uav0.active ||
          cm->uav0.sgpr_base != 8U || cm->num_buffers != 1U ||
          !cm->buffers[0].active || !cm->buffers[0].is_write || cm->buffers[0].sgpr_base != 4U ||
          cm->msl_source.find("device uint* g_buf0 [[buffer(3)]]") == std::string::npos ||
          cm->msl_source.find("atomic_fetch_add_explicit(ap, v[3], memory_order_relaxed)") == std::string::npos ||
          cm->msl_source.find("v[3] = at_old;") == std::string::npos ||
          cm->msl_source.find("g_uav0[mb_dw + 0U] = v[5];") == std::string::npos ||
          cm->msl_source.find("(device atomic_uint*)&g_buf0[mb_dw]") == std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(cm->msl_source, err31g)) {
        std::fprintf(stderr, "FAIL: gemini 31h MUBUF atomic + multi-UAV MSL compile: %s\n", err31g.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: MUBUF 32-bit buffer atomics gated OFF by default, ON via PS5_MUBUF_ATOMICS=1\n");
    }
    // gemini 31k (Claude Round 30 Step 4): Atomics census CTests checking BOTH memory update and
    // returned pre-op value (GLC=1): MUBUF live GPU execution + MIMG image_atomic_add compile/GLC check.
    // (DS ds_add_rtn_u32 live GPU execution is verified above in lds_ops.)
    {
      // 1) MUBUF BUFFER_ATOMIC_ADD (mop=50, glc=1) live GPU execution: 32 lanes each add 1 to uav0[0]
      //    and write their returned pre-op value into out[lane]. Sum of returned values must be 0+1+...+31 = 496,
      //    and final uav0[0] must be 32 (plus base 10 -> returned sum = 32*10 + 496 = 816, final = 42).
      const std::vector<std::uint32_t> cs_mb_rtn = {
          0x7E060281U,                                              // v_mov_b32 v3, 1
          0x7E0E0280U,                                              // v_mov_b32 v7, 0 (idx=0)
          (0x38U << 26U) | (50U << 18U) | (1U << 14U) | (1U << 13U),  // buffer_atomic_add v3, v7, s[8:11], 0 idxen glc
          (128U << 24U) | (2U << 16U) | (3U << 8U) | 7U,
          0xBF810000U};
      setenv("PS5_MUBUF_ATOMICS", "1", 1);
      auto cm_mb = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs_mb_rtn, ps5::shader_rdna2::ShaderStage::Compute);
      unsetenv("PS5_MUBUF_ATOMICS");
      if (!cm_mb.has_value()) {
        std::fprintf(stderr, "FAIL: gemini 31k MUBUF atomic return-value compile\n");
        return 1;
      }
      std::string km = cm_mb->msl_source;
      auto rep_all = [&](const std::string& from, const std::string& to) {
        for (std::size_t p = km.find(from); p != std::string::npos; p = km.find(from, p + to.size())) {
          km.replace(p, from.size(), to);
        }
      };
      rep_all("constant uint* s_regs [[buffer(2)]]", "device float* out_rtn [[buffer(1)]]");
      rep_all(",\n  constant uint* g_dispcap [[buffer(0)]]", "");
      rep_all(",\n  device atomic_uint* g_loopcap [[buffer(1)]]", "");
      rep_all(",\n  device uint* g_uav0 [[buffer(29)]]", "");
      rep_all(",\n  constant uint* g_buf_dw [[buffer(30)]]", "");
      rep_all("  uint v[128] = {0};\n",
              "  const uint s_regs[26] = {0}; const uint g_buf_dw[32] = {64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U,64U};\n"
              "  threadgroup uint tg_mem[4];\n"
              "  if (tid.x == 0U) { tg_mem[0] = 10U; }\n"
              "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
              "  uint v[128] = {0};\n");
      rep_all("(device atomic_uint*)&g_uav0[mb_dw]", "(threadgroup atomic_uint*)&tg_mem[mb_dw]");
      rep_all("device atomic_uint* ap", "threadgroup atomic_uint* ap");
      rep_all("return;", "{ threadgroup_barrier(mem_flags::mem_threadgroup); out_rtn[tid.x] = float(v[3]) + (tid.x == 0U ? 1000.0f * float(tg_mem[0]) : 0.0f); return; }");
      std::vector<float> z_in(32U, 0.0f);
      const auto mb_gpu = ps5::gpu_metal::run_headless_compute_msl(km, cm_mb->entry_point, z_in);
      if (!mb_gpu.has_value() || mb_gpu->output.size() < 32U) {
        std::fprintf(stderr, "FAIL: gemini 31k MUBUF atomic return-value GPU run\n%s\n", km.c_str());
        return 1;
      }
      int final_mem = static_cast<int>(mb_gpu->output[0]) / 1000;
      int sum_rtn = 0;
      for (unsigned l = 0; l < 32U; ++l) {
        int val = static_cast<int>(mb_gpu->output[l]) % 1000;
        sum_rtn += val;
      }
      if (final_mem != 42 || sum_rtn != 816) {
        std::fprintf(stderr, "FAIL: gemini 31k MUBUF atomic return-value mismatch: final_mem=%d (want 42) sum_rtn=%d (want 816)\n",
                     final_mem, sum_rtn);
        return 1;
      }
      // 2) MIMG IMAGE_ATOMIC_ADD (RDNA2 ISA Table 100 mop=17, glc=1): gated OFF by default (even when
      //    PS5_MUBUF_ATOMICS=1), ON via separate PS5_MIMG_ATOMICS=1 (Round 323 Metal 3.1 hardware texture
      //    atomics on R32Uint read_write view), returning pre-op at_old into v[vdata].
      const std::vector<std::uint32_t> cs_mimg_at = {
          (0x3CU << 26U) | (17U << 18U) | (1U << 13U) | (1U << 8U),  // image_atomic_add v4, v[0:1], s[0:7] dmask:0x1 glc
          (0U << 16U) | (4U << 8U) | 0U,
          0xBF810000U};
      auto save_env = [](const char* k) -> std::pair<bool, std::string> {
        const char* v = std::getenv(k);
        return v ? std::pair<bool, std::string>{true, v} : std::pair<bool, std::string>{false, {}};
      };
      auto restore_env = [](const char* k, const std::pair<bool, std::string>& s) {
        if (s.first) setenv(k, s.second.c_str(), 1);
        else unsetenv(k);
      };
      const auto sv_mubuf = save_env("PS5_MUBUF_ATOMICS");
      const auto sv_mimg = save_env("PS5_MIMG_ATOMICS");
      const auto sv_mimg_only = save_env("PS5_MIMG_ATOMICS_ONLY");
      setenv("PS5_MUBUF_ATOMICS", "1", 1);
      unsetenv("PS5_MIMG_ATOMICS");
      unsetenv("PS5_MIMG_ATOMICS_ONLY");
      auto cm_moff = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs_mimg_at, ps5::shader_rdna2::ShaderStage::Compute);
      unsetenv("PS5_MUBUF_ATOMICS");
      if (!cm_moff.has_value() ||
          cm_moff->msl_source.find("atomic_fetch_add") != std::string::npos ||
          cm_moff->msl_source.find("g_img0.write") != std::string::npos) {
        restore_env("PS5_MUBUF_ATOMICS", sv_mubuf);
        restore_env("PS5_MIMG_ATOMICS", sv_mimg);
        restore_env("PS5_MIMG_ATOMICS_ONLY", sv_mimg_only);
        std::fprintf(stderr, "FAIL: gemini 31k MIMG atomics not gated OFF by default\n");
        return 1;
      }
      setenv("PS5_MIMG_ATOMICS", "1", 1);
      unsetenv("PS5_MIMG_ATOMICS_ONLY");
      auto cm_mon = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs_mimg_at, ps5::shader_rdna2::ShaderStage::Compute);
      restore_env("PS5_MUBUF_ATOMICS", sv_mubuf);
      restore_env("PS5_MIMG_ATOMICS", sv_mimg);
      restore_env("PS5_MIMG_ATOMICS_ONLY", sv_mimg_only);
      std::string err31k;
      if (!cm_mon.has_value() || !cm_mon->writes_memory || !cm_mon->img0.active || !cm_mon->img0.is_atomic ||
          cm_mon->msl_source.find("texture2d<uint, access::read_write> g_img0") == std::string::npos ||
          cm_mon->msl_source.find("g_img0.atomic_fetch_add(") == std::string::npos ||
          cm_mon->msl_source.find("v[4] = at_old;") == std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(cm_mon->msl_source, err31k)) {
        std::fprintf(stderr, "FAIL: gemini 31k MIMG atomic MSL compile: %s\n", err31k.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: Atomics census (DS + MUBUF live pre-op return-value + MIMG image_atomic_add GLC=1)\n");
    }

    // gemini 33k (Claude Round 137): RDNA2 SOP2 opcodes S_BFM_B32 (36), S_ABSDIFF_I32 (44)
    // including manual edge cases ABSDIFF(0x80000000, 0)=0x80000000 & ABSDIFF(0x80000000, 1)=0x7fffffff,
    // S_MUL_HI_U32 (53), and S_MUL_HI_I32 (54).
    {
      auto enc_sop2 = [](std::uint32_t sop, std::uint32_t sdst, std::uint32_t ssrc1, std::uint32_t ssrc0) -> std::uint32_t {
        return (2U << 30U) | ((sop & 0x7FU) << 23U) | ((sdst & 0x7FU) << 16U) | ((ssrc1 & 0xFFU) << 8U) | (ssrc0 & 0xFFU);
      };
      auto enc_sop1_mov = [](std::uint32_t sdst, std::uint32_t ssrc0) -> std::uint32_t {
        return (0x17DU << 23U) | ((sdst & 0x7FU) << 16U) | (3U << 8U) | (ssrc0 & 0xFFU);
      };
      const std::vector<std::uint32_t> cs_sop2 = {
          // s0 = S_BFM_B32(width=5, offset=3) => ((1<<5)-1)<<3 = 0xF8 (248)
          enc_sop2(36U, 0U, 128U + 3U, 128U + 5U),
          // s1 = 0x80000000
          enc_sop1_mov(1U, 0xFFU), 0x80000000U,
          // s2 = S_ABSDIFF_I32(0x80000000, 0) => 0x80000000, SCC=1; s3 = SCC
          enc_sop2(44U, 2U, 128U + 0U, 1U),
          enc_sop1_mov(3U, 253U),
          // s4 = S_ABSDIFF_I32(0x80000000, 1) => 0x7fffffff, SCC=1
          enc_sop2(44U, 4U, 128U + 1U, 1U),
          // s5 = S_ABSDIFF_I32(7, 7) => 0, SCC=0; s6 = SCC
          enc_sop2(44U, 5U, 128U + 7U, 128U + 7U),
          enc_sop1_mov(6U, 253U),
          // s7 = S_MUL_HI_U32(10, 0xaaaaaaab) => 6 (so >> 1 == 3)
          enc_sop2(53U, 7U, 0xFFU, 128U + 10U), 0xAAAAAAABU,
          // s8 = -100000; s9 = S_MUL_HI_I32(-100000, 100000) => -3 (0xFFFFFFFD)
          enc_sop1_mov(8U, 0xFFU), 0xFFFE7960U,
          enc_sop2(54U, 9U, 0xFFU, 8U), 100000U,
          0xBF810000U,  // s_endpgm
      };
      auto cm_sop2 = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs_sop2, ps5::shader_rdna2::ShaderStage::Compute);
      if (!cm_sop2.has_value() || !cm_sop2->unhandled_ops_summary.empty()) {
        std::fprintf(stderr, "FAIL: gemini 33k RDNA2 SOP2 compile (unhandled=%s)\n",
                     cm_sop2.has_value() ? cm_sop2->unhandled_ops_summary.c_str() : "compile_err");
        return 1;
      }
      std::string km = cm_sop2->msl_source;
      auto rep_all = [&](const std::string& from, const std::string& to) {
        for (std::size_t p = km.find(from); p != std::string::npos; p = km.find(from, p + to.size())) {
          km.replace(p, from.size(), to);
        }
      };
      rep_all("constant uint* s_regs [[buffer(2)]]", "device uint* out_u32 [[buffer(1)]]");
      rep_all("  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n", "");
      rep_all("  uint tgid_base = (s_regs[16] > 0U && s_regs[16] <= 16U) ? s_regs[16] : 16U;\n", "");
      rep_all("  uint tgid_mask = (s_regs[16] > 0U) ? s_regs[17] : 7U;\n", "");
      rep_all("  uint cur_s = tgid_base;\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x; }\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x + s_regs[23]; }\n", "");  // R295 flag-on variant
      rep_all("  if ((tgid_mask & 2U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.y; }\n", "");
      rep_all("  if ((tgid_mask & 4U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.z; }\n", "");
      rep_all("  ulong shader_clk = (ulong(s_regs[22]) << 32UL) | ulong(s_regs[21]);\n", "  ulong shader_clk = 0UL;\n");
      rep_all("return;",
              "{ if (gtid.x == 0U) { out_u32[0]=s[0]; out_u32[1]=s[2]; out_u32[2]=s[3]; out_u32[3]=s[4]; out_u32[4]=s[5]; out_u32[5]=s[6]; out_u32[6]=s[7]; out_u32[7]=s[9]; } return; }");
      std::vector<float> z_in(8U, 0.0f);
      const auto sop2_gpu = ps5::gpu_metal::run_headless_compute_msl(km, cm_sop2->entry_point, z_in);
      if (!sop2_gpu.has_value() || sop2_gpu->output.size() < 8U) {
        std::fprintf(stderr, "FAIL: gemini 33k RDNA2 SOP2 GPU run\n%s\n", km.c_str());
        return 1;
      }
      std::uint32_t r[8] = {};
      std::memcpy(r, sop2_gpu->output.data(), sizeof(r));
      if (r[0] != 0xF8U || r[1] != 0x80000000U || r[2] != 1U || r[3] != 0x7FFFFFFFU ||
          r[4] != 0U || r[5] != 0U || r[6] != 6U || r[7] != 0xFFFFFFFDU) {
        std::fprintf(stderr,
                     "FAIL: gemini 33k RDNA2 SOP2 mismatch: bfm=%#x abs0=%#x scc0=%u abs1=%#x abs7=%#x scc7=%u mulhi_u=%u mulhi_i=%#x\n",
                     r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        return 1;
      }
      std::fprintf(stdout, "PASS: RDNA2 SOP2 36/44/53/54 (S_BFM_B32, S_ABSDIFF_I32 edge cases, S_MUL_HI_U32/I32)\n");
    }

    // gemini 33m (Rounds 139/141): S_PACK_LL/LH/HH_B32_B16 (50/51/52) + V_SAD_U32 (VOP3:349)
    // + non-SIMD V_MBCNT_LO_U32_B32 (VOP3:869) in Vertex stage.
    {
      auto enc_sop2 = [](std::uint32_t sop, std::uint32_t sdst, std::uint32_t ssrc1, std::uint32_t ssrc0) -> std::uint32_t {
        return (2U << 30U) | ((sop & 0x7FU) << 23U) | ((sdst & 0x7FU) << 16U) | ((ssrc1 & 0xFFU) << 8U) | (ssrc0 & 0xFFU);
      };
      auto enc_sop1_mov = [](std::uint32_t sdst, std::uint32_t ssrc0) -> std::uint32_t {
        return (0x17DU << 23U) | ((sdst & 0x7FU) << 16U) | (3U << 8U) | (ssrc0 & 0xFFU);
      };
      auto enc_vop3_w0 = [](std::uint32_t op, std::uint32_t vdst) -> std::uint32_t {
        return (0x35U << 26U) | ((op & 0x3FFU) << 16U) | (vdst & 0xFFU);
      };
      auto enc_vop3_w1 = [](std::uint32_t s0, std::uint32_t s1, std::uint32_t s2) -> std::uint32_t {
        return (s0 & 0x1FFU) | ((s1 & 0x1FFU) << 9U) | ((s2 & 0x1FFU) << 18U);
      };
      const std::vector<std::uint32_t> cs_33m = {
          enc_sop1_mov(0U, 0xFFU), 0x11112222U,
          enc_sop1_mov(1U, 0xFFU), 0x33334444U,
          // s2 = S_PACK_LL(s0, s1) => 0x44442222
          enc_sop2(50U, 2U, 1U, 0U),
          // s3 = S_PACK_LH(s0, s1) => 0x33332222
          enc_sop2(51U, 3U, 1U, 0U),
          // s4 = S_PACK_HH(s0, s1) => 0x33331111
          enc_sop2(52U, 4U, 1U, 0U),
          // v1 = V_SAD_U32(10, 25, 7) => 22
          enc_vop3_w0(0x15DU, 1U), enc_vop3_w1(128U + 10U, 128U + 25U, 128U + 7U),
          // v2 = V_SAD_U32(60, 12, 5) => 53
          enc_vop3_w0(0x15DU, 2U), enc_vop3_w1(128U + 60U, 128U + 12U, 128U + 5U),
          0xBF810000U,
      };
      auto cm_33m = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs_33m, ps5::shader_rdna2::ShaderStage::Compute);
      if (!cm_33m.has_value() || !cm_33m->unhandled_ops_summary.empty()) {
        std::fprintf(stderr, "FAIL: gemini 33m S_PACK/V_SAD_U32 compile (unhandled=%s)\n",
                     cm_33m.has_value() ? cm_33m->unhandled_ops_summary.c_str() : "compile_err");
        return 1;
      }
      std::string km = cm_33m->msl_source;
      auto rep_all = [&](const std::string& from, const std::string& to) {
        for (std::size_t p = km.find(from); p != std::string::npos; p = km.find(from, p + to.size())) {
          km.replace(p, from.size(), to);
        }
      };
      rep_all("constant uint* s_regs [[buffer(2)]]", "device uint* out_u32 [[buffer(1)]]");
      rep_all("  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n", "");
      rep_all("  uint tgid_base = (s_regs[16] > 0U && s_regs[16] <= 16U) ? s_regs[16] : 16U;\n", "");
      rep_all("  uint tgid_mask = (s_regs[16] > 0U) ? s_regs[17] : 7U;\n", "");
      rep_all("  uint cur_s = tgid_base;\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x; }\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x + s_regs[23]; }\n", "");  // R295 flag-on variant
      rep_all("  if ((tgid_mask & 2U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.y; }\n", "");
      rep_all("  if ((tgid_mask & 4U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.z; }\n", "");
      rep_all("  ulong shader_clk = (ulong(s_regs[22]) << 32UL) | ulong(s_regs[21]);\n", "  ulong shader_clk = 0UL;\n");
      rep_all("return;",
              "{ if (gtid.x == 0U) { out_u32[0]=s[2]; out_u32[1]=s[3]; out_u32[2]=s[4]; out_u32[3]=v[1]; out_u32[4]=v[2]; } return; }");
      std::vector<float> z_in(5U, 0.0f);
      const auto g33m = ps5::gpu_metal::run_headless_compute_msl(km, cm_33m->entry_point, z_in);
      if (!g33m.has_value() || g33m->output.size() < 5U) {
        std::fprintf(stderr, "FAIL: gemini 33m S_PACK/V_SAD_U32 GPU run\n%s\n", km.c_str());
        return 1;
      }
      std::uint32_t r[5] = {};
      std::memcpy(r, g33m->output.data(), sizeof(r));
      if (r[0] != 0x44442222U || r[1] != 0x33332222U || r[2] != 0x33331111U || r[3] != 22U || r[4] != 53U) {
        std::fprintf(stderr, "FAIL: gemini 33m mismatch: ll=%#x lh=%#x hh=%#x sad0=%u sad1=%u\n",
                     r[0], r[1], r[2], r[3], r[4]);
        return 1;
      }
      // Verify non-SIMD Vertex stage handles V_MBCNT_LO_U32_B32 (0x365) with zero unhandled ops.
      const std::vector<std::uint32_t> vs_mbcnt = {
          enc_vop3_w0(0x365U, 1U), enc_vop3_w1(128U + 1U, 128U + 7U, 0U),
          0xBF810000U,
      };
      auto vm_33m = ps5::shader_rdna2::compile_gfx1013_guest_shader(vs_mbcnt, ps5::shader_rdna2::ShaderStage::Vertex);
      std::string verr33m;
      if (!vm_33m.has_value() || !vm_33m->unhandled_ops_summary.empty() ||
          !ps5::gpu_metal::metal_compile_msl_ok(vm_33m->msl_source, verr33m)) {
        std::fprintf(stderr, "FAIL: gemini 33m non-SIMD V_MBCNT_LO VS compile: unhandled=%s err=%s\n",
                     vm_33m.has_value() ? vm_33m->unhandled_ops_summary.c_str() : "err", verr33m.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: RDNA2 S_PACK_LL/LH/HH (50..52) + V_SAD_U32 (349) + non-SIMD V_MBCNT_LO (869)\n");
    }

    // gemini 33o (Claude Round 159): RDNA2 legacy multiply (0 * inf = 0, 0 * NaN = 0)
    // V_MUL_LEGACY_F32 (VOP2:7), V_FMAC_LEGACY_F32 (VOP2:6), V_FMA_LEGACY_F32 (VOP3:320/0x140).
    {
      auto enc_vop1_mov = [](std::uint32_t vd, std::uint32_t s0) -> std::uint32_t {
        return (0x3FU << 25U) | ((vd & 0xFFU) << 17U) | (1U << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vop2 = [](std::uint32_t op, std::uint32_t vd, std::uint32_t vs1, std::uint32_t s0) -> std::uint32_t {
        return ((op & 0x3FU) << 25U) | ((vd & 0xFFU) << 17U) | ((vs1 & 0xFFU) << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vop3_w0 = [](std::uint32_t op, std::uint32_t vd, bool clamp = false) -> std::uint32_t {
        return (0x35U << 26U) | ((op & 0x3FFU) << 16U) | (clamp ? (1U << 15U) : 0U) | (vd & 0xFFU);
      };
      auto enc_vop3_w1 = [](std::uint32_t s0, std::uint32_t s1, std::uint32_t s2) -> std::uint32_t {
        return (s0 & 0x1FFU) | ((s1 & 0x1FFU) << 9U) | ((s2 & 0x1FFU) << 18U);
      };
      const std::vector<std::uint32_t> cs_leg = {
          enc_vop1_mov(0U, 0xFFU), 0x7F800000U,  // v0 = +inf
          enc_vop1_mov(1U, 0xFFU), 0x7FC00000U,  // v1 = qNaN
          enc_vop1_mov(2U, 128U + 0U),           // v2 = 0.0f
          enc_vop2(7U, 3U, 0U, 256U + 2U),       // v3 = V_MUL_LEGACY_F32(0.0f, +inf) => 0.0f
          enc_vop2(7U, 4U, 1U, 256U + 2U),       // v4 = V_MUL_LEGACY_F32(0.0f, qNaN) => 0.0f
          enc_vop1_mov(5U, 0xFFU), 0x40400000U,  // v5 = 3.0f
          enc_vop2(6U, 5U, 0U, 256U + 2U),       // v5 = V_FMAC_LEGACY_F32(0.0f, +inf, 3.0f) => 3.0f
          enc_vop3_w0(0x140U, 6U), enc_vop3_w1(256U + 2U, 256U + 0U, 256U + 5U),  // v6 = V_FMA_LEGACY_F32 => 3.0f
          enc_vop3_w0(0x181U, 7U, true), enc_vop3_w1(256U + 1U, 0U, 0U),          // v7 = clamp(qNaN) => 0.0f
          0xBF810000U,
      };
      auto cm_leg = ps5::shader_rdna2::compile_gfx1013_guest_shader(cs_leg, ps5::shader_rdna2::ShaderStage::Compute);
      if (!cm_leg.has_value() || !cm_leg->unhandled_ops_summary.empty()) {
        std::fprintf(stderr, "FAIL: gemini 33o legacy-mul compile\n");
        return 1;
      }
      std::string km = cm_leg->msl_source;
      auto rep_all = [&](const std::string& from, const std::string& to) {
        for (std::size_t p = km.find(from); p != std::string::npos; p = km.find(from, p + to.size())) {
          km.replace(p, from.size(), to);
        }
      };
      rep_all("constant uint* s_regs [[buffer(2)]]", "device uint* out_u32 [[buffer(1)]]");
      rep_all("  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n", "");
      rep_all("  uint tgid_base = (s_regs[16] > 0U && s_regs[16] <= 16U) ? s_regs[16] : 16U;\n", "");
      rep_all("  uint tgid_mask = (s_regs[16] > 0U) ? s_regs[17] : 7U;\n", "");
      rep_all("  uint cur_s = tgid_base;\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x; }\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x + s_regs[23]; }\n", "");  // R295 flag-on variant
      rep_all("  if ((tgid_mask & 2U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.y; }\n", "");
      rep_all("  if ((tgid_mask & 4U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.z; }\n", "");
      rep_all("  ulong shader_clk = (ulong(s_regs[22]) << 32UL) | ulong(s_regs[21]);\n", "  ulong shader_clk = 0UL;\n");
      rep_all("return;",
              "{ if (gtid.x == 0U) { out_u32[0]=v[3]; out_u32[1]=v[4]; out_u32[2]=v[5]; out_u32[3]=v[6]; out_u32[4]=v[7]; } return; }");
      std::vector<float> z_in(5U, 0.0f);
      const auto gleg = ps5::gpu_metal::run_headless_compute_msl(km, cm_leg->entry_point, z_in);
      if (!gleg.has_value() || gleg->output.size() < 5U) {
        std::fprintf(stderr, "FAIL: gemini 33o legacy-mul GPU run\n%s\n", km.c_str());
        return 1;
      }
      std::uint32_t r[5] = {};
      std::memcpy(r, gleg->output.data(), sizeof(r));
      if (r[0] != 0U || r[1] != 0U || r[2] != 0x40400000U || r[3] != 0x40400000U || r[4] != 0U) {
        std::fprintf(stderr, "FAIL: gemini 33o legacy-mul mismatch: m0=%#x m1=%#x fmac=%#x fma=%#x clmp=%#x\n",
                     r[0], r[1], r[2], r[3], r[4]);
        return 1;
      }
      std::fprintf(stdout, "PASS: RDNA2 legacy multiply (0*inf=0, 0*NaN=0) + clamp(NaN)=0\n");
    }
    {
      // gemini 33r (Claude Rounds 179 & 188): VGPR/SGPR scalarization known-answer test.
      // Compile a shader with both PS5_SCALARIZE_REGS=0 (array) and PS5_SCALARIZE_REGS=1 (scalar),
      // verify zero v[128] array in scalarized MSL, run both on Metal, and verify bit-exact match.
      auto enc_vop1_mov = [](std::uint32_t vd, std::uint32_t s0) -> std::uint32_t {
        return (0x3FU << 25U) | ((vd & 0xFFU) << 17U) | (1U << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vop2 = [](std::uint32_t op, std::uint32_t vd, std::uint32_t vs1, std::uint32_t s0) -> std::uint32_t {
        return ((op & 0x3FU) << 25U) | ((vd & 0xFFU) << 17U) | ((vs1 & 0xFFU) << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vop3_w0 = [](std::uint32_t op, std::uint32_t vd) -> std::uint32_t {
        return (0x35U << 26U) | ((op & 0x3FFU) << 16U) | (vd & 0xFFU);
      };
      auto enc_vop3_w1 = [](std::uint32_t s0, std::uint32_t s1, std::uint32_t s2) -> std::uint32_t {
        return (s0 & 0x1FFU) | ((s1 & 0x1FFU) << 9U) | ((s2 & 0x1FFU) << 18U);
      };
      const std::vector<std::uint32_t> sc_cs = {
          enc_vop1_mov(0U, 0xFFU), 0x40400000U,  // v0 = 3.0f
          enc_vop1_mov(1U, 0xFFU), 0x40800000U,  // v1 = 4.0f
          enc_vop1_mov(2U, 0xFFU), 0x40A00000U,  // v2 = 5.0f
          enc_vop3_w0(0x14BU, 3U), enc_vop3_w1(256U + 0U, 256U + 1U, 256U + 2U),  // v3 = fma(3,4,5) = 17.0f
          enc_vop2(8U, 4U, 1U, 256U + 3U),       // v4 = v_mul_f32(v3, v1) = 68.0f
          0xBF810000U                            // s_endpgm
      };
      setenv("PS5_SCALARIZE_REGS", "0", 1);
      const auto cm_arr = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          sc_cs, ps5::shader_rdna2::ShaderStage::Compute);
      setenv("PS5_SCALARIZE_REGS", "1", 1);
      const auto cm_sca = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          sc_cs, ps5::shader_rdna2::ShaderStage::Compute);
      unsetenv("PS5_SCALARIZE_REGS");
      if (!cm_arr.has_value() || !cm_sca.has_value()) {
        std::fprintf(stderr, "FAIL: gemini 33r scalarization compile failed\n");
        return 1;
      }
      if (!cm_sca->vgpr_scalarized || cm_sca->scalarized_vgprs == 0U ||
          cm_sca->msl_source.find("uint v[128]") != std::string::npos ||
          cm_sca->msl_source.find("vr3 = 0U") == std::string::npos) {
        std::fprintf(stderr, "FAIL: gemini 33r scalarization did not replace v[128] (vgpr_scal=%d cnt=%u)\n",
                     cm_sca->vgpr_scalarized ? 1 : 0, cm_sca->scalarized_vgprs);
        return 1;
      }
      auto run_sc = [&](std::string km, const char* v3_expr, const char* v4_expr, std::uint32_t out_r[2]) -> bool {
        auto rep_all = [&](const std::string& from, const std::string& to) {
          std::size_t p = 0;
          while ((p = km.find(from, p)) != std::string::npos) { km.replace(p, from.size(), to); p += to.size(); }
        };
        rep_all("constant uint* s_regs [[buffer(2)]]", "device uint* out_u32 [[buffer(1)]]");
        rep_all("  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n", "");
        rep_all("  uint tgid_base = (s_regs[16] > 0U && s_regs[16] <= 16U) ? s_regs[16] : 16U;\n", "");
        rep_all("  uint tgid_mask = (s_regs[16] > 0U) ? s_regs[17] : 7U;\n", "");
        rep_all("  uint cur_s = tgid_base;\n", "");
        rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x; }\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x + s_regs[23]; }\n", "");  // R295 flag-on variant
        rep_all("  if ((tgid_mask & 2U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.y; }\n", "");
        rep_all("  if ((tgid_mask & 4U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.z; }\n", "");
        rep_all("  ulong shader_clk = (ulong(s_regs[22]) << 32UL) | ulong(s_regs[21]);\n", "  ulong shader_clk = 0UL;\n");
        rep_all("return;",
                std::string("{ if (gtid.x == 0U) { out_u32[0]=") + v3_expr + "; out_u32[1]=" + v4_expr + "; } return; }");
        std::vector<float> z_in(2U, 0.0f);
        const auto gr = ps5::gpu_metal::run_headless_compute_msl(km, cm_arr->entry_point, z_in);
        if (!gr.has_value() || gr->output.size() < 2U) return false;
        std::memcpy(out_r, gr->output.data(), 8U);
        return true;
      };
      std::uint32_t r_arr[2] = {}, r_sca[2] = {};
      if (!run_sc(cm_arr->msl_source, "v[3]", "v[4]", r_arr) ||
          !run_sc(cm_sca->msl_source, "vr3", "vr4", r_sca)) {
        std::fprintf(stderr, "FAIL: gemini 33r scalarization GPU run failed\n");
        return 1;
      }
      if (r_arr[0] != 0x41880000U || r_arr[1] != 0x42880000U ||
          r_sca[0] != r_arr[0] || r_sca[1] != r_arr[1]) {
        std::fprintf(stderr, "FAIL: gemini 33r scalarization mismatch arr=(%#x,%#x) sca=(%#x,%#x)\n",
                     r_arr[0], r_arr[1], r_sca[0], r_sca[1]);
        return 1;
      }
      // Also verify Fragment shader scalarizes BOTH v[128] and s[108] cleanly.
      const std::vector<std::uint32_t> sc_ps = {
          0x7E0002FFU, 0x3F800000U,  // v_mov_b32 v0, 1.0f
          0xBE840000U,               // s_mov_b32 s4, s0
          0xF800000FU, 0x00000000U,  // exp mrt0 v0, v0, v0, v0 done
          0xBF810000U                // s_endpgm
      };
      setenv("PS5_SCALARIZE_REGS", "1", 1);
      const auto pm_sca = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          sc_ps, ps5::shader_rdna2::ShaderStage::Fragment);
      unsetenv("PS5_SCALARIZE_REGS");
      if (!pm_sca.has_value() || !pm_sca->vgpr_scalarized || !pm_sca->sgpr_scalarized ||
          pm_sca->msl_source.find("uint v[128]") != std::string::npos ||
          pm_sca->msl_source.find("uint s[108]") != std::string::npos ||
          pm_sca->msl_source.find("for (uint k = 0; k < 32") != std::string::npos) {
        std::fprintf(stderr, "FAIL: gemini 33r PS scalarization failed (v=%d/%u s=%d/%u)\n",
                     pm_sca ? (pm_sca->vgpr_scalarized ? 1 : 0) : -1, pm_sca ? pm_sca->scalarized_vgprs : 0U,
                     pm_sca ? (pm_sca->sgpr_scalarized ? 1 : 0) : -1, pm_sca ? pm_sca->scalarized_sgprs : 0U);
        return 1;
      }
      std::fprintf(stdout, "PASS: gemini 33r VGPR/SGPR scalarization known-answer (CS GPU bit-exact + PS v=%u s=%u)\n",
                   pm_sca->scalarized_vgprs, pm_sca->scalarized_sgprs);
    }
    {
      // gemini 33t (Claude Round 198): Forward-DAG unrolling known-answer test.
      // Diamond CFG: lane0 (tid.x==0) takes branch -> v3=10+100=110; lane1 (tid.x==1) falls through -> v3=20+100=120.
      // Compile with PS5_DAG_UNROLL=0 and =1, verify zero switch(pc)/for(cfg_step) in =1, and bit-exact GPU match.
      auto enc_vop1_mov = [](std::uint32_t vd, std::uint32_t s0) -> std::uint32_t {
        return (0x3FU << 25U) | ((vd & 0xFFU) << 17U) | (1U << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vop2 = [](std::uint32_t op, std::uint32_t vd, std::uint32_t vs1, std::uint32_t s0) -> std::uint32_t {
        return ((op & 0x3FU) << 25U) | ((vd & 0xFFU) << 17U) | ((vs1 & 0xFFU) << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vopc = [](std::uint32_t op, std::uint32_t vs1, std::uint32_t s0) -> std::uint32_t {
        return (0x3EU << 25U) | ((op & 0xFFU) << 17U) | ((vs1 & 0xFFU) << 9U) | (s0 & 0x1FFU);
      };
      auto enc_sopp = [](std::uint32_t sop, std::int16_t simm) -> std::uint32_t {
        return (0x17FU << 23U) | ((sop & 0x7FU) << 16U) | static_cast<std::uint16_t>(simm);
      };
      // Word offsets:
      // 0: v_cmp_eq_u32 vcc, 0, v0      (1 word; vcc = (tid.x == 0))
      // 1: s_cbranch_vccnz +3           (1 word; if vcc!=0 jump to 1+1+3 = 5)
      // 2: v_mov_b32 v3, 20             (1 word, inline const 128+20=148)
      // 3: s_branch +2                  (1 word; jump to 3+1+2 = 6)
      // 4: s_nop 0                      (1 word, unreachable padding)
      // 5: v_mov_b32 v3, 10             (1 word, inline const 128+10=138)
      // 6: v_add_nc_u32 v3, 100, v3     (2 words: literal 100 at word 7)
      // 8: s_endpgm
      const std::vector<std::uint32_t> dag_cs = {
          enc_vopc(0xC2U, 0U, 128U + 0U),  // 0: v_cmp_eq_u32 vcc, 0, v0
          enc_sopp(7U, 3),                 // 1: s_cbranch_vccnz -> 5
          enc_vop1_mov(3U, 128U + 20U),    // 2: v3 = 20
          enc_sopp(2U, 2),                 // 3: s_branch -> 6
          enc_sopp(0U, 0),                 // 4: s_nop
          enc_vop1_mov(3U, 128U + 10U),    // 5: v3 = 10
          enc_vop2(0x25U, 3U, 3U, 0xFFU), 100U,  // 6..7: v3 = v3 + 100
          0xBF810000U                      // 8: s_endpgm
      };
      setenv("PS5_DAG_UNROLL", "0", 1);
      const auto cm_sm = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          dag_cs, ps5::shader_rdna2::ShaderStage::Compute);
      setenv("PS5_DAG_UNROLL", "1", 1);
      const auto cm_dag = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          dag_cs, ps5::shader_rdna2::ShaderStage::Compute);
      unsetenv("PS5_DAG_UNROLL");
      if (!cm_sm.has_value() || !cm_dag.has_value() || !cm_dag->dag_unrolled || cm_dag->has_back_edge ||
          cm_dag->msl_source.find("switch (pc)") != std::string::npos ||
          cm_dag->msl_source.find("cfg_step") != std::string::npos) {
        std::fprintf(stderr, "FAIL: gemini 33t DAG unroll did not remove switch(pc)/loop\n");
        return 1;
      }
      auto run_dag = [&](std::string km, std::uint32_t out_r[2]) -> bool {
        auto rep_all = [&](const std::string& from, const std::string& to) {
          std::size_t p = 0;
          while ((p = km.find(from, p)) != std::string::npos) { km.replace(p, from.size(), to); p += to.size(); }
        };
        rep_all("constant uint* s_regs [[buffer(2)]]", "device uint* out_u32 [[buffer(1)]]");
        rep_all(",\n  constant uint* g_dispcap [[buffer(0)]]", "");
        rep_all(",\n  device atomic_uint* g_loopcap [[buffer(1)]]", "");
        rep_all("  uint v[128] = {0};\n",
                "  const uint s_regs[26] = {0}; const uint g_dispcap[4] = {0U, 0U, 0U, 0U};\n  uint v[128] = {0};\n");
        rep_all("const uint dsl = min(s_regs[20], 4095U); if (atomic_fetch_add_explicit(&g_loopcap[dsl], 1U, memory_order_relaxed) == 0xFFFFFFFFU) atomic_fetch_add_explicit(&g_loopcap[8192U + dsl * 512U + 272U], 1U, memory_order_relaxed); atomic_store_explicit(&g_loopcap[4096U + dsl], pc, memory_order_relaxed); break;",
                "break;");
        rep_all("const uint dsl = min(s_regs[20], 4095U); atomic_fetch_add_explicit(&g_loopcap[dsl], 1U, memory_order_relaxed); atomic_store_explicit(&g_loopcap[4096U + dsl], pc, memory_order_relaxed); break;",
                "break;");
        rep_all("  { const uint dsl3 = min(s_regs[20], 4095U); device atomic_uint* dh = g_loopcap + 8192U + dsl3 * 512U; atomic_fetch_add_explicit(&dh[280U + min(cfg_back / 8U, 199U)], 1U, memory_order_relaxed); atomic_fetch_max_explicit(&dh[271U], cfg_back, memory_order_relaxed); }\n", "");  // R300 backedge hist (env-gated)
      rep_all("  if (!cfg_run && cfg_back > 0U) { const uint dsl = min(s_regs[20], 4095U); device atomic_uint* dd = g_loopcap + 8192U + dsl * 512U; atomic_fetch_max_explicit(&dd[269U], cfg_back, memory_order_relaxed); atomic_fetch_add_explicit(&dd[270U], 1U, memory_order_relaxed); }\n", "");
        rep_all("return;", "{ if (gtid.x < 2U) { out_u32[gtid.x] = v[3]; } return; }");
        std::vector<float> z_in(2U, 0.0f);
        const auto gr = ps5::gpu_metal::run_headless_compute_msl(km, cm_sm->entry_point, z_in);
        if (!gr.has_value() || gr->output.size() < 2U) {
          std::fprintf(stderr, "FAIL: gemini 33t DAG GPU run failed\n%s\n", km.c_str());
          return false;
        }
        std::memcpy(out_r, gr->output.data(), 8U);
        return true;
      };
      std::uint32_t r_sm[2] = {}, r_dag[2] = {};
      if (!run_dag(cm_sm->msl_source, r_sm) || !run_dag(cm_dag->msl_source, r_dag)) {
        std::fprintf(stderr, "FAIL: gemini 33t DAG GPU run failed\n");
        return 1;
      }
      if (r_sm[0] != 110U || r_sm[1] != 120U || r_dag[0] != 110U || r_dag[1] != 120U) {
        std::fprintf(stderr, "FAIL: gemini 33t DAG mismatch sm=(%u,%u) dag=(%u,%u)\n",
                     r_sm[0], r_sm[1], r_dag[0], r_dag[1]);
        return 1;
      }
      std::fprintf(stdout, "PASS: gemini 33t forward-DAG unrolling known-answer (lane0=110, lane1=120, zero switch/loop)\n");
    }
    {
      // gemini 34a (Round 213): Multi-mask known-answer test for SPI_PS_INPUT_ENA / ADDR VGPR packing.
      const std::vector<std::uint32_t> ps_in_prog = {
          0xF800080FU, 0x03020100U,  // exp mrt0 v0, v1, v2, v3 done
          0xBF810000U,               // s_endpgm
      };
      struct PsInCase {
        const char* name;
        std::uint32_t ena;
        std::uint32_t addr;
        std::vector<const char*> must_have;
        std::vector<const char*> must_not_have;
      };
      const PsInCase cases[] = {
          {"0x1f02 (PERSP_CENTER+POS_X/Y/Z/W+FRONT_FACE)", 0x1F02U, 0x1F02U,
           {"v[0] = as_type<uint>(in.p0.x);", "v[1] = as_type<uint>(in.p0.y);",
            "v[2] = as_type<uint>(in.position.x);", "v[3] = as_type<uint>(in.position.y);",
            "v[4] = as_type<uint>(in.position.z);",
            "v[5] = as_type<uint>((in.position.w != 0.0f) ? (1.0f / in.position.w) : 1.0f);",
            "v[6] = front_facing ? 1U : 0U;"},
           {}},
          {"0xb02 (PERSP_CENTER+POS_X/Y/W, no POS_Z)", 0x0B02U, 0x0B02U,
           {"v[0] = as_type<uint>(in.p0.x);", "v[1] = as_type<uint>(in.p0.y);",
            "v[2] = as_type<uint>(in.position.x);", "v[3] = as_type<uint>(in.position.y);",
            "v[4] = as_type<uint>((in.position.w != 0.0f) ? (1.0f / in.position.w) : 1.0f);"},
           {"in.position.z", "v[5] ="}},
          {"0x300 (POS_X/Y only)", 0x0300U, 0x0300U,
           {"v[0] = as_type<uint>(in.position.x);", "v[1] = as_type<uint>(in.position.y);"},
           {"in.p0.x", "v[2] ="}},
          {"0x1c00 (POS_Z/W+FRONT_FACE only)", 0x1C00U, 0x1C00U,
           {"v[0] = as_type<uint>(in.position.z);",
            "v[1] = as_type<uint>((in.position.w != 0.0f) ? (1.0f / in.position.w) : 1.0f);",
            "v[2] = front_facing ? 1U : 0U;"},
           {"in.p0.x", "in.position.x"}},
      };
      for (const auto& tc : cases) {
        ps5::shader_rdna2::FragmentOutputDesc fd{};
        fd.col_format = 0x9U;
        fd.ps_input_ena = tc.ena;
        fd.ps_input_addr = tc.addr;
        const auto pm = ps5::shader_rdna2::compile_gfx1013_guest_shader(
            ps_in_prog, ps5::shader_rdna2::ShaderStage::Fragment, &fd);
        std::string perr;
        if (!pm.has_value() || !ps5::gpu_metal::metal_compile_msl_ok(pm->msl_source, perr)) {
          std::fprintf(stderr, "FAIL: gemini 34a PS input layout %s compile: %s\n", tc.name, perr.c_str());
          return 1;
        }
        for (const char* nd : tc.must_have) {
          if (pm->msl_source.find(nd) == std::string::npos) {
            std::fprintf(stderr, "FAIL: gemini 34a PS input layout %s missing '%s'\n%s\n",
                         tc.name, nd, pm->msl_source.c_str());
            return 1;
          }
        }
        for (const char* bd : tc.must_not_have) {
          if (pm->msl_source.find(bd) != std::string::npos) {
            std::fprintf(stderr, "FAIL: gemini 34a PS input layout %s unexpectedly has '%s'\n%s\n",
                         tc.name, bd, pm->msl_source.c_str());
            return 1;
          }
        }
      }
      std::fprintf(stdout, "PASS: gemini 34a SPI_PS_INPUT_ENA/ADDR VGPR packing known-answer (4 masks)\n");
    }
    // gemini r238: RDNA2 SDWA sub-dword source/dest selectors & VOPC_SDWA non-VCC sdst vcc_mask test.
    {
      const std::uint32_t sdwa_prog[] = {
          // 1) V_ADD_NC_U32_SDWA v1, v0, v1 src0_sel:DWORD src1_sel:WORD_0 dst_sel:DWORD
          0x4A0202F9U, 0x04060600U,
          // 2) V_CVT_F32_I32_SDWA v2, v18 src0_sel:BYTE_1 src0_sext:1 dst_sel:DWORD
          0x7E040AF9U, 0x00090612U,
          // 3) V_MOV_B32_SDWA v3, v4 src0_sel:DWORD dst_sel:WORD_1 dst_unused:UNUSED_PRESERVE
          0x7E0602F9U, 0x00061504U,
          // 4) S_MOVK_I32 vcc_lo, -192; V_CMP_NE_U32_SDWA s[4:5], 0, v0; V_CNDMASK_B32 v0, 1, vcc_lo, s[4:5]
          0xB06AFF40U,
          0x7D8A00F9U, 0x06868480U,
          0xD5010000U, 0x0010D481U,
          // S_ENDPGM
          0xBF810000U,
      };
      const auto sm = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          sdwa_prog, ps5::shader_rdna2::ShaderStage::Compute);
      std::string serr;
      if (!sm.has_value() || !ps5::gpu_metal::metal_compile_msl_ok(sm->msl_source, serr)) {
        std::fprintf(stderr, "FAIL: gemini r238 SDWA/vcc_mask compile: %s\n", serr.c_str());
        return 1;
      }
      const char* must_have[] = {
          "((v[1]) & 0xFFFFU)",
          "as_type<uint>(int(char(((v[18]) >> 8U) & 0xFFU)))",
          "0x0000FFFFU",
          "s[106]",
      };
      for (const char* nd : must_have) {
        if (sm->msl_source.find(nd) == std::string::npos) {
          std::fprintf(stderr, "FAIL: gemini r238 SDWA/vcc_mask missing '%s'\n%s\n",
                       nd, sm->msl_source.c_str());
          return 1;
        }
      }
      if (sm->msl_source.find("simd_ballot") != std::string::npos) {
        std::fprintf(stderr, "FAIL: gemini r238 VOPC_SDWA non-VCC sdst falsely triggered simd_ballot\n%s\n",
                     sm->msl_source.c_str());
        return 1;
      }
      std::fprintf(stdout, "PASS: gemini r238 SDWA src_sel/sext/dst_sel + VOPC_SDWA vcc_mask\n");
    }
    // gemini r249: NGG NaN-vertex primitive culling (bit-test + mem_threadgroup barrier + GPU filter).
    {
      const std::uint32_t ngg_cull_prog[] = {
          0xF800014FU, 0x00000000U,  // EXP prim, v0, off, off, off (tgt=20)
          0xF80000CFU, 0x03020100U,  // EXP pos0, v0, v1, v2, v3 (tgt=12)
          0xBF810000U,               // S_ENDPGM
      };
      const auto mm = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          ngg_cull_prog, ps5::shader_rdna2::ShaderStage::Mesh);
      std::string merr;
      if (!mm.has_value() || !ps5::gpu_metal::metal_compile_msl_ok(mm->msl_source, merr)) {
        std::fprintf(stderr, "FAIL: gemini r249 NGG NaN prim cull mesh MSL compile: %s\n", merr.c_str());
        return 1;
      }
      const char* req[] = {"tg_vtx_nan_mask", "0x7F800000U", "mem_flags::mem_threadgroup", "prim_nan_culled"};
      for (const char* r : req) {
        if (mm->msl_source.find(r) == std::string::npos) {
          std::fprintf(stderr, "FAIL: gemini r249 NGG NaN prim cull missing '%s'\n", r);
          return 1;
        }
      }
      constexpr const char* kCullTestMsl = R"(
#include <metal_stdlib>
using namespace metal;
kernel void test_nan_cull(device const float* in_data [[buffer(0)]],
                          device float* out_data [[buffer(1)]],
                          uint tid [[thread_index_in_threadgroup]]) {
  threadgroup atomic_uint tg_nan_mask[2];
  if (tid == 0U) {
    atomic_store_explicit(&tg_nan_mask[0], 0U, memory_order_relaxed);
    atomic_store_explicit(&tg_nan_mask[1], 0U, memory_order_relaxed);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (tid < 4U) {
    const uint b = as_type<uint>(in_data[tid]);
    if ((b & 0x7FFFFFFFU) > 0x7F800000U) {
      atomic_fetch_or_explicit(&tg_nan_mask[tid >> 5U], 1U << (tid & 31U), memory_order_relaxed);
    }
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (tid == 0U) {
    const uint nm0 = atomic_load_explicit(&tg_nan_mask[0], memory_order_relaxed);
    const uint tris[2] = { (0U) | (1U << 10U) | (2U << 20U), (1U) | (2U << 10U) | (3U << 20U) };
    uint kept = 0U, culled = 0U, kept_pv = 0U;
    for (uint p = 0U; p < 2U; ++p) {
      const uint pv = tris[p];
      const uint i0 = pv & 0x3FFU, i1 = (pv >> 10U) & 0x3FFU, i2 = (pv >> 20U) & 0x3FFU;
      if (((nm0 & (1U << i0)) != 0U) || ((nm0 & (1U << i1)) != 0U) || ((nm0 & (1U << i2)) != 0U)) {
        ++culled;
      } else {
        kept_pv = pv;
        ++kept;
      }
    }
    out_data[0] = float(kept);
    out_data[1] = float(culled);
    out_data[2] = float(kept_pv & 0x3FFU);
    out_data[3] = float((kept_pv >> 20U) & 0x3FFU);
  }
}
)";
      float sentinel = 0.0f;
      const std::uint32_t sent_bits = 0xFF820000U;
      std::memcpy(&sentinel, &sent_bits, 4U);
      const std::array<float, 4> in_v = {sentinel, 0.5f, -0.5f, 1.0f};
      auto gr = ps5::gpu_metal::run_headless_compute_msl(kCullTestMsl, "test_nan_cull", in_v);
      if (!gr.has_value() || gr->output.size() < 4U ||
          gr->output[0] != 1.0f || gr->output[1] != 1.0f ||
          gr->output[2] != 1.0f || gr->output[3] != 3.0f) {
        std::fprintf(stderr, "FAIL: gemini r249 GPU NaN prim cull expected (kept=1,culled=1,i0=1,i2=3)\n");
        return 1;
      }
      std::fprintf(stdout, "PASS: gemini r249 NGG NaN-vertex primitive culling (mesh compile + GPU filter)\n");
    }
    // gemini r246/r251 (Fix 1): Fast-math-safe RDNA2 NaN/signed-zero/precise-transcendental rules.
    // Compiled with options:nil (Metal fast math ON) via run_headless_compute_msl, with all inputs
    // loaded dynamically from buffer(0) to prevent compile-time constant folding.
    {
      auto enc_vop1 = [](std::uint32_t vop, std::uint32_t vd, std::uint32_t s0) -> std::uint32_t {
        return (0x3FU << 25U) | ((vd & 0xFFU) << 17U) | ((vop & 0xFFU) << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vop2 = [](std::uint32_t vop, std::uint32_t vd, std::uint32_t vs1, std::uint32_t s0) -> std::uint32_t {
        return ((vop & 0x3FU) << 25U) | ((vd & 0xFFU) << 17U) | ((vs1 & 0xFFU) << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vopc = [](std::uint32_t cop, std::uint32_t vs1, std::uint32_t s0) -> std::uint32_t {
        return (0x3EU << 25U) | ((cop & 0xFFU) << 17U) | ((vs1 & 0xFFU) << 9U) | (s0 & 0x1FFU);
      };
      auto enc_vop3_w0 = [](std::uint32_t vop, std::uint32_t vd, bool clamp = false) -> std::uint32_t {
        return (0x35U << 26U) | ((vop & 0x3FFU) << 16U) | (clamp ? (1U << 15U) : 0U) | (vd & 0xFFU);
      };
      auto enc_vop3_w1 = [](std::uint32_t s0, std::uint32_t s1, std::uint32_t s2) -> std::uint32_t {
        return (s0 & 0x1FFU) | ((s1 & 0x1FFU) << 9U) | ((s2 & 0x1FFU) << 18U);
      };
      // Dynamic inputs loaded into v[0..7] from buffer(0):
      // v0=qNaN, v1=1.0, v2=+0.0, v3=-0.0, v4=+Inf, v5=-1.0, v6=1.25, v7=0.5
      const std::vector<std::uint32_t> nan_cs = {
          enc_vop2(15U, 10U, 1U, 256U + 0U),  // v10 = V_MIN_F32(NaN, 1.0) = 1.0
          enc_vop2(15U, 11U, 0U, 256U + 1U),  // v11 = V_MIN_F32(1.0, NaN) = 1.0
          enc_vop2(16U, 12U, 2U, 256U + 0U),  // v12 = V_MAX_F32(NaN, +0.0) = +0.0
          enc_vop2(16U, 13U, 0U, 256U + 2U),  // v13 = V_MAX_F32(+0.0, NaN) = +0.0
          enc_vop2(16U, 14U, 2U, 256U + 3U),  // v14 = V_MAX_F32(-0.0, +0.0) = +0.0
          enc_vop2(15U, 15U, 3U, 256U + 2U),  // v15 = V_MIN_F32(+0.0, -0.0) = -0.0
          enc_vop3_w0(0x157U, 16U), enc_vop3_w1(256U + 0U, 256U + 2U, 256U + 1U),  // v16 = V_MED3_F32(NaN, 0, 1) = 0.0
          enc_vop3_w0(0x157U, 17U), enc_vop3_w1(256U + 7U, 256U + 2U, 256U + 1U),  // v17 = V_MED3_F32(0.5, 0, 1) = 0.5
          enc_vop3_w0(0x181U, 18U, true), enc_vop3_w1(256U + 0U, 0U, 0U),          // v18 = clamp(NaN) = 0.0
          enc_vopc(0x08U, 1U, 256U + 0U), enc_vop3_w0(0x101U, 19U), enc_vop3_w1(128U, 129U, 106U),  // v19 = V_CMP_U(NaN,1)=1
          enc_vopc(0x07U, 1U, 256U + 0U), enc_vop3_w0(0x101U, 20U), enc_vop3_w1(128U, 129U, 106U),  // v20 = V_CMP_O(NaN,1)=0
          enc_vopc(0x09U, 1U, 256U + 0U), enc_vop3_w0(0x101U, 21U), enc_vop3_w1(128U, 129U, 106U),  // v21 = V_CMP_NGE(NaN,1)=1
          enc_vopc(0x05U, 1U, 256U + 0U), enc_vop3_w0(0x101U, 22U), enc_vop3_w1(128U, 129U, 106U),  // v22 = V_CMP_LG(NaN,1)=0
          enc_vopc(0x0DU, 1U, 256U + 0U), enc_vop3_w0(0x101U, 23U), enc_vop3_w1(128U, 129U, 106U),  // v23 = V_CMP_NEQ(NaN,1)=1
          enc_vop1(32U, 24U, 256U + 6U),      // v24 = V_FRACT_F32(1.25) = 0.25
          enc_vop1(32U, 25U, 256U + 4U),      // v25 = V_FRACT_F32(+Inf) = NaN
          enc_vop1(32U, 26U, 256U + 0U),      // v26 = V_FRACT_F32(NaN) = NaN
          enc_vop1(51U, 27U, 256U + 5U),      // v27 = V_SQRT_F32(-1.0) = NaN
          enc_vop1(51U, 28U, 256U + 3U),      // v28 = V_SQRT_F32(-0.0) = -0.0
          enc_vop1(46U, 29U, 256U + 2U),      // v29 = V_RSQ_F32(+0.0) = +Inf
          enc_vop1(46U, 30U, 256U + 5U),      // v30 = V_RSQ_F32(-1.0) = NaN
          enc_vop1(39U, 31U, 256U + 2U),      // v31 = V_LOG_F32(+0.0) = -Inf
          enc_vop1(39U, 32U, 256U + 5U),      // v32 = V_LOG_F32(-1.0) = NaN
          0xBF810000U,                        // s_endpgm
      };
      // First verify PS5_FAST_MATH_NAN_RULES=0 omits kFastMathNanHelpers and compiles cleanly.
      setenv("PS5_FAST_MATH_NAN_RULES", "0", 1);
      const auto cm_off = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          nan_cs, ps5::shader_rdna2::ShaderStage::Compute);
      std::string off_err;
      if (!cm_off.has_value() || cm_off->msl_source.find("g_isnan") != std::string::npos ||
          !ps5::gpu_metal::metal_compile_msl_ok(cm_off->msl_source, off_err)) {
        unsetenv("PS5_FAST_MATH_NAN_RULES");
        std::fprintf(stderr, "FAIL: gemini r246/r251 PS5_FAST_MATH_NAN_RULES=0 check failed: %s\n", off_err.c_str());
        return 1;
      }
      // Now verify default ON (PS5_FAST_MATH_NAN_RULES=1) on live Metal GPU with options:nil (fast math ON).
      unsetenv("PS5_FAST_MATH_NAN_RULES");
      const auto cm_on = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          nan_cs, ps5::shader_rdna2::ShaderStage::Compute);
      if (!cm_on.has_value() || cm_on->msl_source.find("g_isnan") == std::string::npos) {
        std::fprintf(stderr, "FAIL: gemini r246/r251 default ON compile missing g_isnan\n");
        return 1;
      }
      std::string km = cm_on->msl_source;
      auto rep_all = [&](const std::string& from, const std::string& to) {
        for (std::size_t p = km.find(from); p != std::string::npos; p = km.find(from, p + to.size())) {
          km.replace(p, from.size(), to);
        }
      };
      rep_all("constant uint* s_regs [[buffer(2)]]",
              "device const uint* in_u32 [[buffer(0)]], device uint* out_u32 [[buffer(1)]]");
      rep_all("  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n", "");
      rep_all("  uint tgid_base = (s_regs[16] > 0U && s_regs[16] <= 16U) ? s_regs[16] : 16U;\n", "");
      rep_all("  uint tgid_mask = (s_regs[16] > 0U) ? s_regs[17] : 7U;\n", "");
      rep_all("  uint cur_s = tgid_base;\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x; }\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x + s_regs[23]; }\n", "");  // R295 flag-on variant
      rep_all("  if ((tgid_mask & 2U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.y; }\n", "");
      rep_all("  if ((tgid_mask & 4U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.z; }\n", "");
      rep_all("  ulong shader_clk = (ulong(s_regs[22]) << 32UL) | ulong(s_regs[21]);\n", "  ulong shader_clk = 0UL;\n");
      rep_all("  v[0] = tid.x; v[1] = tid.y; v[2] = tid.z;\n",
              "  for (uint ii = 0U; ii < 8U; ++ii) { v[ii] = in_u32[ii]; }\n");
      rep_all("return;",
              "{ if (gtid.x == 0U) { for (uint oi = 0U; oi < 23U; ++oi) { out_u32[oi] = v[10U + oi]; } } return; }");
      const std::uint32_t in_bits[8] = {
          0x7FC00000U,  // qNaN
          0x3F800000U,  // 1.0f
          0x00000000U,  // +0.0f
          0x80000000U,  // -0.0f
          0x7F800000U,  // +Inf
          0xBF800000U,  // -1.0f
          0x3FA00000U,  // 1.25f
          0x3F000000U,  // 0.5f
      };
      std::vector<float> dyn_in(23U, 0.0f);
      std::memcpy(dyn_in.data(), in_bits, sizeof(in_bits));
      const auto gnan = ps5::gpu_metal::run_headless_compute_msl(km, cm_on->entry_point, dyn_in);
      if (!gnan.has_value() || gnan->output.size() < 23U) {
        std::fprintf(stderr, "FAIL: gemini r246/r251 GPU fast-math NaN test run failed\n%s\n", km.c_str());
        return 1;
      }
      std::uint32_t r[23] = {};
      std::memcpy(r, gnan->output.data(), sizeof(r));
      auto is_nan_bits = [](std::uint32_t u) { return (u & 0x7FFFFFFFU) > 0x7F800000U; };
      if (r[0] != 0x3F800000U || r[1] != 0x3F800000U || r[2] != 0x00000000U || r[3] != 0x00000000U ||
          r[4] != 0x00000000U || r[5] != 0x80000000U ||
          r[6] != 0x00000000U || r[7] != 0x3F000000U || r[8] != 0x00000000U ||
          r[9] != 1U || r[10] != 0U || r[11] != 1U || r[12] != 0U || r[13] != 1U ||
          r[14] != 0x3E800000U || !is_nan_bits(r[15]) || !is_nan_bits(r[16]) ||
          !is_nan_bits(r[17]) || r[18] != 0x80000000U ||
          r[19] != 0x7F800000U || !is_nan_bits(r[20]) ||
          r[21] != 0xFF800000U || !is_nan_bits(r[22])) {
        std::fprintf(stderr,
                     "FAIL: gemini r246/r251 GPU fast-math NaN/sz/precise mismatch:\n"
                     "  min=(%#x,%#x) max=(%#x,%#x) sz=(%#x,%#x) med3=(%#x,%#x) clamp=%#x\n"
                     "  cmp(U,O,NGE,LG,NEQ)=(%u,%u,%u,%u,%u)\n"
                     "  fract(1.25,+Inf,NaN)=(%#x,%#x,%#x)\n"
                     "  sqrt(-1,-0)=(%#x,%#x) rsq(+0,-1)=(%#x,%#x) log(+0,-1)=(%#x,%#x)\n",
                     r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8],
                     r[9], r[10], r[11], r[12], r[13],
                     r[14], r[15], r[16], r[17], r[18], r[19], r[20], r[21], r[22]);
        return 1;
      }
      std::fprintf(stdout,
                   "PASS: gemini r246/r251 fast-math-safe RDNA2 NaN/signed-zero/cmp/fract/precise-sqrt-rsq-log (23/23 GPU checks, options:nil)\n");
    }

    // gemini r271: VOP3P V_FMA_MIX_F32 (0x20), V_FMA_MIXLO_F16 (0x21), V_FMA_MIXHI_F16 (0x22)
    // + VOP3P unhandled census check (registered in CTest gate).
    {
      auto enc_mix = [](std::uint32_t op, std::uint32_t vdst, std::uint32_t s0, std::uint32_t s1, std::uint32_t s2,
                        bool hi0, bool hi1, bool hi2, std::uint32_t opsel, std::uint32_t abs_m, std::uint32_t neg_m,
                        bool clmp, std::vector<std::uint32_t>& out) {
        const std::uint32_t w0 = (0x198U << 23U) | ((op & 0x7FU) << 16U) | (clmp ? (1U << 15U) : 0U) |
                                 (hi2 ? (1U << 14U) : 0U) | ((opsel & 7U) << 11U) | ((abs_m & 7U) << 8U) | (vdst & 0xFFU);
        const std::uint32_t w1 = ((neg_m & 7U) << 29U) | (hi1 ? (1U << 28U) : 0U) | (hi0 ? (1U << 27U) : 0U) |
                                 ((s2 & 0x1FFU) << 18U) | ((s1 & 0x1FFU) << 9U) | (s0 & 0x1FFU);
        out.push_back(w0);
        out.push_back(w1);
      };
      // Inputs in v[0..7]:
      // v[0]=half2(2.0, 5.0)=0x45004000, v[1]=half2(3.0, 7.0)=0x47004200, v[2]=half2(1.0, 11.0)=0x49803C00
      // v[3]=4.0f (0x40800000), v[4]=-3.0f, v[5]=2.0f, v[6]=-1.5f, v[7]=qNaN (0x7FC00000)
      // Outputs in v[10..25] (16 checks).
      std::vector<std::uint32_t> mw;
      // s0 = 3.5f (0x40600000) via s_mov_b32 s0, lit
      mw.push_back((0x17DU << 23U) | (0U << 16U) | (3U << 8U) | 0xFFU);
      mw.push_back(0x40600000U);
      // Pre-seed v[22]=0xBEEF1234, v[23]=0x1234CAFE, v[28]=0xBEEF1234, v[29]=0x1234CAFE for MIXLO/MIXHI half-preservation checks
      mw.push_back((0x3FU << 25U) | (22U << 17U) | (1U << 9U) | 0xFFU);
      mw.push_back(0xBEEF1234U);
      mw.push_back((0x3FU << 25U) | (23U << 17U) | (1U << 9U) | 0xFFU);
      mw.push_back(0x1234CAFEU);
      mw.push_back((0x3FU << 25U) | (28U << 17U) | (1U << 9U) | 0xFFU);
      mw.push_back(0xBEEF1234U);
      mw.push_back((0x3FU << 25U) | (29U << 17U) | (1U << 9U) | 0xFFU);
      mw.push_back(0x1234CAFEU);
      // 0: all-f32: fma(v3=4.0, v5=2.0, v6=-1.5) = 6.5
      enc_mix(0x20U, 10U, 256U + 3U, 256U + 5U, 256U + 6U, false, false, false, 0U, 0U, 0U, false, mw);
      // 1: src0=lo(2.0), src1=4.0, src2=0.5(0xF0) -> 8.5
      enc_mix(0x20U, 11U, 256U + 0U, 256U + 3U, 240U, true, false, false, 0b000U, 0U, 0U, false, mw);
      // 2: src0=hi(5.0), src1=4.0, src2=0.5(0xF0) -> 20.5
      enc_mix(0x20U, 12U, 256U + 0U, 256U + 3U, 240U, true, false, false, 0b001U, 0U, 0U, false, mw);
      // 3: src0=4.0, src1=lo(3.0), src2=0.5 -> 12.5
      enc_mix(0x20U, 13U, 256U + 3U, 256U + 1U, 240U, false, true, false, 0b000U, 0U, 0U, false, mw);
      // 4: src0=4.0, src1=hi(7.0), src2=0.5 -> 28.5
      enc_mix(0x20U, 14U, 256U + 3U, 256U + 1U, 240U, false, true, false, 0b010U, 0U, 0U, false, mw);
      // 5: src0=4.0, src1=2.0, src2=lo(1.0) -> 9.0
      enc_mix(0x20U, 15U, 256U + 3U, 256U + 5U, 256U + 2U, false, false, true, 0b000U, 0U, 0U, false, mw);
      // 6: src0=4.0, src1=2.0, src2=hi(11.0) -> 19.0
      enc_mix(0x20U, 16U, 256U + 3U, 256U + 5U, 256U + 2U, false, false, true, 0b100U, 0U, 0U, false, mw);
      // 7: abs(v4=-3.0)*v5(2.0) + v6(-1.5) = 4.5
      enc_mix(0x20U, 17U, 256U + 4U, 256U + 5U, 256U + 6U, false, false, false, 0U, 0b001U, 0U, false, mw);
      // 8: neg(abs(v4=-3.0))*v5(2.0) + abs(v6=-1.5) = -4.5 (verifies abs before neg)
      enc_mix(0x20U, 18U, 256U + 4U, 256U + 5U, 256U + 6U, false, false, false, 0U, 0b101U, 0b001U, false, mw);
      // 9: clamp > 1: fma(4.0, 2.0, 1.0) -> 1.0
      enc_mix(0x20U, 19U, 256U + 3U, 256U + 5U, 242U, false, false, false, 0U, 0U, 0U, true, mw);
      // 10: clamp < 0: fma(-3.0, 2.0, 1.0) -> 0.0
      enc_mix(0x20U, 20U, 256U + 4U, 256U + 5U, 242U, false, false, false, 0U, 0U, 0U, true, mw);
      // 11: clamp NaN: fma(qNaN, 2.0, 0.5) -> 0.0
      enc_mix(0x20U, 21U, 256U + 7U, 256U + 5U, 240U, false, false, false, 0U, 0U, 0U, true, mw);
      // 12: MIXLO (0x21): fma(4.0, 2.0, -1.5) = 6.5 (0x4680) -> v[22] = 0xBEEF4680
      enc_mix(0x21U, 22U, 256U + 3U, 256U + 5U, 256U + 6U, false, false, false, 0U, 0U, 0U, false, mw);
      // 13: MIXHI (0x22): fma(4.0, 2.0, -1.5) = 6.5 (0x4680) -> v[23] = 0x4680CAFE
      enc_mix(0x22U, 23U, 256U + 3U, 256U + 5U, 256U + 6U, false, false, false, 0U, 0U, 0U, false, mw);
      // 14: bit-mapping discriminator: src0=v3(f32 4.0, lo16=0.0), src1=1.0(0xF2), src2=v0(f16 lo=2.0, f32=2052.0)
      // hi0=0(bit59), hi1=0(bit60), hi2=1(bit14) -> 4.0*1.0+2.0 = 6.0 (swapped would be 2052.0!)
      enc_mix(0x20U, 24U, 256U + 3U, 242U, 256U + 0U, false, false, true, 0b000U, 0U, 0U, false, mw);
      // 15: SGPR + inline constants: fma(s0=3.5, 2.0(0xF4), 0.5(0xF0)) = 7.5
      enc_mix(0x20U, 25U, 0U, 244U, 240U, false, false, false, 0U, 0U, 0U, false, mw);
      // 16 (r272): inline float constants (low16==0) in f16 slots of MIX_F32: fma(v3=4.0, half(0.5), half(1.0)) = 3.0
      enc_mix(0x20U, 26U, 256U + 3U, 240U, 242U, false, true, true, 0U, 0U, 0U, false, mw);
      // 17 (r272): inline 1/(2*pi) (src=248, non-zero low16!) in f16 slot: fma(v3=4.0, half(0.15915494), half(1.0)) = 1.63671875
      enc_mix(0x20U, 27U, 256U + 3U, 248U, 242U, false, true, true, 0U, 0U, 0U, false, mw);
      // 18 (r272): inline 1.0/0.5 in f16 slots of MIXLO (0x21): fma(4.0, half(1.0), half(0.5)) = 4.5 (0x4480) -> v[28] = 0xBEEF4480
      enc_mix(0x21U, 28U, 256U + 3U, 242U, 240U, false, true, true, 0U, 0U, 0U, false, mw);
      // 19 (r272): inline 1.0/0.5 in f16 slots of MIXHI (0x22): fma(4.0, half(1.0), half(0.5)) = 4.5 (0x4480) -> v[29] = 0x4480CAFE
      enc_mix(0x22U, 29U, 256U + 3U, 242U, 240U, false, true, true, 0U, 0U, 0U, false, mw);
      // Also include one untranslated VOP3P op (0x11 v_pk_min_f16) to verify VOP3P unhandled census
      enc_mix(0x11U, 30U, 256U + 0U, 256U + 1U, 0U, false, false, false, 0U, 0U, 0U, false, mw);
      mw.push_back(0xBF810000U);  // s_endpgm

      // Ensure outer shell overrides (e.g. PS5_FMA_MIX=0 or PS5_FMA_MIX_ONLY=... during A/B runs)
      // do not disable the V_FMA_MIX unit test itself.
      setenv("PS5_FMA_MIX", "1", 1);
      unsetenv("PS5_FMA_MIX_ONLY");
      unsetenv("PS5_FMA_MIX_SKIP");
      const auto cm_mix = ps5::shader_rdna2::compile_gfx1013_guest_shader(mw, ps5::shader_rdna2::ShaderStage::Compute);
      bool r271_ok = true;
      const bool census_ok = cm_mix.has_value() && cm_mix->fma_mix_count == 20U &&
                             cm_mix->fma_mix_inline_f16_count == 8U &&
                             cm_mix->unhandled_ops_summary.find("VOP3P:17(0x11)") != std::string::npos;
      std::fprintf(stdout, "%s: r271[census] count=%u (expected 20) inline_f16=%u (expected 8) unh='%s' (expected contains 'VOP3P:17(0x11)')\n",
                   census_ok ? "PASS" : "FAIL",
                   cm_mix.has_value() ? cm_mix->fma_mix_count : 0U,
                   cm_mix.has_value() ? cm_mix->fma_mix_inline_f16_count : 0U,
                   cm_mix.has_value() ? cm_mix->unhandled_ops_summary.c_str() : "");
      if (!census_ok) r271_ok = false;
      if (!cm_mix.has_value()) return 1;
      std::string km = cm_mix->msl_source;
      auto rep_all = [&](const std::string& from, const std::string& to) {
        std::size_t pos = 0;
        while ((pos = km.find(from, pos)) != std::string::npos) { km.replace(pos, from.size(), to); pos += to.size(); }
      };
      rep_all("constant uint* s_regs [[buffer(2)]],", "device const uint* in_u32 [[buffer(0)]],\n  device uint* out_u32 [[buffer(1)]],");
      rep_all("  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n", "");
      rep_all("  uint tgid_base = (s_regs[16] > 0U && s_regs[16] <= 16U) ? s_regs[16] : 16U;\n", "");
      rep_all("  uint tgid_mask = (s_regs[16] > 0U) ? s_regs[17] : 7U;\n", "");
      rep_all("  uint cur_s = tgid_base;\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x; }\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x + s_regs[23]; }\n", "");  // R295 flag-on variant
      rep_all("  if ((tgid_mask & 2U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.y; }\n", "");
      rep_all("  if ((tgid_mask & 4U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.z; }\n", "");
      rep_all("  ulong shader_clk = (ulong(s_regs[22]) << 32UL) | ulong(s_regs[21]);\n", "  ulong shader_clk = 0UL;\n");
      rep_all("  v[0] = tid.x; v[1] = tid.y; v[2] = tid.z;\n",
              "  for (uint ii = 0U; ii < 8U; ++ii) { v[ii] = in_u32[ii]; }\n");
      rep_all("return;",
              "{ if (gtid.x == 0U) { for (uint oi = 0U; oi < 20U; ++oi) { out_u32[oi] = v[10U + oi]; } } return; }");
      const std::uint32_t mix_in[8] = {
          0x45004000U,  // half2(2.0, 5.0)
          0x47004200U,  // half2(3.0, 7.0)
          0x49803C00U,  // half2(1.0, 11.0)
          0x40800000U,  // 4.0f
          0xC0400000U,  // -3.0f
          0x40000000U,  // 2.0f
          0xBFC00000U,  // -1.5f
          0x7FC00000U,  // qNaN
      };
      std::vector<float> dyn_mix(20U, 0.0f);
      std::memcpy(dyn_mix.data(), mix_in, sizeof(mix_in));
      const auto gmix = ps5::gpu_metal::run_headless_compute_msl(km, cm_mix->entry_point, dyn_mix);
      if (!gmix.has_value() || gmix->output.size() < 20U) {
        std::fprintf(stderr, "FAIL: r271 V_FMA_MIX GPU test run failed\n%s\n", km.c_str());
        return 1;
      }
      std::uint32_t mr[20] = {};
      std::memcpy(mr, gmix->output.data(), sizeof(mr));
      auto fbits = [](float x) { std::uint32_t u = 0; std::memcpy(&u, &x, 4); return u; };
      auto bits_f = [](std::uint32_t u) { float x = 0; std::memcpy(&x, &u, 4); return x; };
      const char* names[20] = {
          "all_f32", "src0_lo", "src0_hi", "src1_lo", "src1_hi",
          "src2_lo", "src2_hi", "abs", "abs_then_neg",
          "clamp_hi", "clamp_lo", "clamp_nan",
          "mixlo_keep_hi", "mixhi_keep_lo", "bit_mapping", "sgpr_inline",
          "inline_f16_f32", "inline_f16_inv2pi", "inline_f16_mixlo", "inline_f16_mixhi",
      };
      const std::uint32_t expected[20] = {
          fbits(6.5f), fbits(8.5f), fbits(20.5f), fbits(12.5f), fbits(28.5f),
          fbits(9.0f), fbits(19.0f), fbits(4.5f), fbits(-4.5f),
          fbits(1.0f), fbits(0.0f), fbits(0.0f),
          0xBEEF4680U, 0x4680CAFEU, fbits(6.0f), fbits(7.5f),
          fbits(3.0f), fbits(1.63671875f), 0xBEEF4480U, 0x4480CAFEU,
      };
      int pass_cnt = 0;
      for (int i = 0; i < 20; ++i) {
        const bool ok = (mr[i] == expected[i]);
        if (ok) ++pass_cnt;
        else r271_ok = false;
        if (i == 12 || i == 13 || i == 18 || i == 19) {
          std::fprintf(stdout, "%s: r271[%02d %s] got=%#010x expected=%#010x\n",
                       ok ? "PASS" : "FAIL", i, names[i], mr[i], expected[i]);
        } else {
          std::fprintf(stdout, "%s: r271[%02d %s] got=%.6g(%#010x) expected=%.6g(%#010x)\n",
                       ok ? "PASS" : "FAIL", i, names[i],
                       bits_f(mr[i]), mr[i], bits_f(expected[i]), expected[i]);
        }
      }
      // r272: verify PS5_FMA_MIX_ONLY / PS5_FMA_MIX_SKIP per-shader scoping.
      setenv("PS5_FMA_MIX_ONLY", "0x71d03f6c00", 1);
      unsetenv("PS5_FMA_MIX_SKIP");
      const auto sc_only_hit = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          mw, ps5::shader_rdna2::ShaderStage::Compute, 0x71d03f6c00ULL);
      const auto sc_only_miss = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          mw, ps5::shader_rdna2::ShaderStage::Compute, 0x71d0299a00ULL);
      unsetenv("PS5_FMA_MIX_ONLY");
      setenv("PS5_FMA_MIX_SKIP", "0x71d03f6c00", 1);
      const auto sc_skip_hit = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          mw, ps5::shader_rdna2::ShaderStage::Compute, 0x71d03f6c00ULL);
      const auto sc_skip_miss = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          mw, ps5::shader_rdna2::ShaderStage::Compute, 0x71d0299a00ULL);
      unsetenv("PS5_FMA_MIX_SKIP");
      const bool scope_ok = sc_only_hit.has_value() && sc_only_hit->fma_mix_count == 20U &&
                            sc_only_miss.has_value() && sc_only_miss->fma_mix_count == 0U &&
                            sc_skip_hit.has_value() && sc_skip_hit->fma_mix_count == 0U &&
                            sc_skip_miss.has_value() && sc_skip_miss->fma_mix_count == 20U;
      std::fprintf(stdout, "%s: r272[scope] only_hit=%u only_miss=%u skip_hit=%u skip_miss=%u\n",
                   scope_ok ? "PASS" : "FAIL",
                   sc_only_hit ? sc_only_hit->fma_mix_count : 999U,
                   sc_only_miss ? sc_only_miss->fma_mix_count : 999U,
                   sc_skip_hit ? sc_skip_hit->fma_mix_count : 999U,
                   sc_skip_miss ? sc_skip_miss->fma_mix_count : 999U);
      if (!scope_ok) r271_ok = false;
      if (!r271_ok) {
        std::fprintf(stderr, "FAIL: gemini r271/r272 V_FMA_MIX (%d/20 GPU checks passed)\n", pass_cnt);
        return 1;
      }
      std::fprintf(stdout,
                   "PASS: gemini r271/r272 V_FMA_MIX_F32/MIXLO/MIXHI + inline_f16 (incl. 1/2pi) + ONLY/SKIP scoping (20/20 GPU checks)\n");
    }
    // gemini r275: gated known-answer GPU test for PS5_FIX_PKRTZ, PS5_FIX_CVT_SAT, PS5_FIX_VOPC_16BIT_CLASS,
    // plus census (VOPC_MIS when OFF) and truncation metadata (reached_endpgm, translated_dwords).
    {
      auto enc_vop1 = [](std::uint32_t vop, std::uint32_t vdst, std::uint32_t src0) -> std::uint32_t {
        return (0x3FU << 25U) | ((vdst & 0xFFU) << 17U) | ((vop & 0xFFU) << 9U) | (src0 & 0x1FFU);
      };
      auto enc_vop2 = [](std::uint32_t vop, std::uint32_t vdst, std::uint32_t vsrc1, std::uint32_t src0) -> std::uint32_t {
        return ((vop & 0x3FU) << 25U) | ((vdst & 0xFFU) << 17U) | ((vsrc1 & 0xFFU) << 9U) | (src0 & 0x1FFU);
      };
      auto enc_vop3_cmp = [](std::uint32_t cop, std::uint32_t sdst, std::uint32_t src0, std::uint32_t src1) -> std::pair<std::uint32_t, std::uint32_t> {
        const std::uint32_t w0 = (0x35U << 26U) | ((cop & 0x3FFU) << 16U) | (sdst & 0xFFU);
        const std::uint32_t w1 = (src0 & 0x1FFU) | ((src1 & 0x1FFU) << 9U);
        return {w0, w1};
      };
      std::vector<std::uint32_t> rw;
      auto emit_cmp_to_v = [&](std::uint32_t cop, std::uint32_t src0, std::uint32_t src1, std::uint32_t vdst, bool has_lit = false, std::uint32_t lit = 0U) {
        const auto [w0, w1] = enc_vop3_cmp(cop, 106U, src0, src1);
        rw.push_back(w0);
        rw.push_back(w1);
        if (has_lit) rw.push_back(lit);
        // v_mov_b32 vdst, vcc_lo (106)
        rw.push_back(enc_vop1(1U, vdst, 106U));
      };
      // PKRTZ (VOP2 op 47): v20 = pkrtz(v0, v1), v21 = pkrtz(v2, v3)
      rw.push_back(enc_vop2(47U, 20U, 1U, 256U + 0U));
      rw.push_back(enc_vop2(47U, 21U, 3U, 256U + 2U));
      // V_CVT_I32_F32 (VOP1 op 8): v22..v26 from v4..v8
      rw.push_back(enc_vop1(8U, 22U, 256U + 4U));
      rw.push_back(enc_vop1(8U, 23U, 256U + 5U));
      rw.push_back(enc_vop1(8U, 24U, 256U + 6U));
      rw.push_back(enc_vop1(8U, 25U, 256U + 7U));
      rw.push_back(enc_vop1(8U, 26U, 256U + 8U));
      // V_CVT_U32_F32 (VOP1 op 7): v27..v30 from v9, v6, v10, v7
      rw.push_back(enc_vop1(7U, 27U, 256U + 9U));
      rw.push_back(enc_vop1(7U, 28U, 256U + 6U));
      rw.push_back(enc_vop1(7U, 29U, 256U + 10U));
      rw.push_back(enc_vop1(7U, 30U, 256U + 7U));
      // VOPC F16/I16/U16 (garbage hi halves in v11..v14)
      emit_cmp_to_v(0xC9U, 256U + 11U, 256U + 12U, 31U);  // V_CMP_LT_F16(+1.0, -1.0) -> false
      emit_cmp_to_v(0xC9U, 256U + 12U, 256U + 11U, 32U);  // V_CMP_LT_F16(-1.0, +1.0) -> true
      emit_cmp_to_v(0x89U, 256U + 13U, 256U + 14U, 33U);  // V_CMP_LT_I16(-1, +1) -> true
      emit_cmp_to_v(0xACU, 256U + 13U, 256U + 14U, 34U);  // V_CMP_GT_U16(65535, 1) -> true
      // V_CMP_CLASS_F32 (0x88): all 10 IEEE class bits
      emit_cmp_to_v(0x88U, 256U + 15U, 255U, 35U, true, 1U << 0U);  // sNaN
      emit_cmp_to_v(0x88U, 256U + 6U,  255U, 36U, true, 1U << 1U);  // qNaN
      emit_cmp_to_v(0x88U, 256U + 8U,  255U, 37U, true, 1U << 2U);  // -Inf
      emit_cmp_to_v(0x88U, 256U + 9U,  255U, 38U, true, 1U << 3U);  // -normal
      emit_cmp_to_v(0x88U, 256U + 16U, 255U, 39U, true, 1U << 4U);  // -subnormal
      emit_cmp_to_v(0x88U, 256U + 17U, 255U, 40U, true, 1U << 5U);  // -0.0
      emit_cmp_to_v(0x88U, 128U,       255U, 41U, true, 1U << 6U);  // +0.0
      emit_cmp_to_v(0x88U, 256U + 18U, 255U, 42U, true, 1U << 7U);  // +subnormal
      emit_cmp_to_v(0x88U, 256U + 0U,  255U, 43U, true, 1U << 8U);  // +normal
      emit_cmp_to_v(0x88U, 256U + 7U,  255U, 44U, true, 1U << 9U);  // +Inf
      emit_cmp_to_v(0x88U, 256U + 0U,  255U, 45U, true, (~(1U << 8U)) & 0x3FFU);  // +normal neg check -> false
      // V_CMP_CLASS_F16 (0x8F) with garbage hi halves
      emit_cmp_to_v(0x8FU, 256U + 19U, 255U, 46U, true, 1U << 2U);  // f16 -Inf -> true
      emit_cmp_to_v(0x8FU, 256U + 11U, 255U, 47U, true, 1U << 8U);  // f16 +normal -> true
      rw.push_back(0xBF810000U);  // s_endpgm

      // First compile with fixes OFF to verify VOPC_MIS census + truncation metadata.
      setenv("PS5_FIX_VOPC_16BIT_CLASS", "0", 1);
      setenv("PS5_FIX_CVT_SAT", "0", 1);
      setenv("PS5_FIX_PKRTZ", "0", 1);
      const auto cm_off = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          rw, ps5::shader_rdna2::ShaderStage::Compute, 0x71d0000275ULL);
      bool r275_census_ok = cm_off.has_value() && cm_off->reached_endpgm &&
                            cm_off->translated_dwords == static_cast<std::uint32_t>(rw.size()) &&
                            cm_off->branch_oob_count == 0U &&
                            cm_off->unhandled_ops_summary.find("VOPC_MIS:") != std::string::npos;

      // Now compile with all 3 fixes ON and execute on Metal GPU.
      setenv("PS5_FIX_VOPC_16BIT_CLASS", "1", 1);
      setenv("PS5_FIX_CVT_SAT", "1", 1);
      setenv("PS5_FIX_PKRTZ", "1", 1);
      const auto cm_on = ps5::shader_rdna2::compile_gfx1013_guest_shader(
          rw, ps5::shader_rdna2::ShaderStage::Compute, 0x71d0000275ULL);
      unsetenv("PS5_FIX_VOPC_16BIT_CLASS");
      unsetenv("PS5_FIX_CVT_SAT");
      unsetenv("PS5_FIX_PKRTZ");
      if (!cm_on.has_value() || !r275_census_ok || !cm_on->unhandled_entries.empty()) {
        std::fprintf(stderr, "FAIL: r275 compile/census check (off_ok=%d on_unh=%zu)\n",
                     r275_census_ok ? 1 : 0, cm_on ? cm_on->unhandled_entries.size() : 999U);
        return 1;
      }
      std::string km = cm_on->msl_source;
      auto rep_all = [&](const std::string& from, const std::string& to) {
        std::size_t pos = 0;
        while ((pos = km.find(from, pos)) != std::string::npos) { km.replace(pos, from.size(), to); pos += to.size(); }
      };
      rep_all("constant uint* s_regs [[buffer(2)]],", "device const uint* in_u32 [[buffer(0)]],\n  device uint* out_u32 [[buffer(1)]],");
      rep_all("  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n", "");
      rep_all("  uint tgid_base = (s_regs[16] > 0U && s_regs[16] <= 16U) ? s_regs[16] : 16U;\n", "");
      rep_all("  uint tgid_mask = (s_regs[16] > 0U) ? s_regs[17] : 7U;\n", "");
      rep_all("  uint cur_s = tgid_base;\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x; }\n", "");
      rep_all("  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x + s_regs[23]; }\n", "");  // R295 flag-on variant
      rep_all("  if ((tgid_mask & 2U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.y; }\n", "");
      rep_all("  if ((tgid_mask & 4U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.z; }\n", "");
      rep_all("  ulong shader_clk = (ulong(s_regs[22]) << 32UL) | ulong(s_regs[21]);\n", "  ulong shader_clk = 0UL;\n");
      rep_all("  v[0] = tid.x; v[1] = tid.y; v[2] = tid.z;\n",
              "  for (uint ii = 0U; ii < 20U; ++ii) { v[ii] = in_u32[ii]; }\n");
      rep_all("return;",
              "{ if (gtid.x == 0U) { for (uint oi = 0U; oi < 28U; ++oi) { out_u32[oi] = v[20U + oi]; } } return; }");
      auto fbits = [](float x) { std::uint32_t u = 0; std::memcpy(&u, &x, 4); return u; };
      const std::uint32_t r275_in[20] = {
          fbits(1.000732421875f), fbits(-1.000732421875f), fbits(70000.0f), fbits(-70000.0f),
          fbits(3e9f), fbits(-3e9f), 0x7FC00000U, 0x7F800000U, 0xFF800000U, fbits(-1.0f),
          fbits(5e9f), 0xBEEF3C00U, 0xCAFEBC00U, 0xBEEFFFFFU, 0xCAFE0001U,
          0x7FA00001U, 0x80000001U, 0x80000000U, 0x00000001U, 0xBEEFFC00U,
      };
      std::vector<float> dyn_r275(32U, 0.0f);
      std::memcpy(dyn_r275.data(), r275_in, sizeof(r275_in));
      const auto gr275 = ps5::gpu_metal::run_headless_compute_msl(km, cm_on->entry_point, dyn_r275);
      if (!gr275.has_value() || gr275->output.size() < 28U) {
        std::fprintf(stderr, "FAIL: r275 GPU test run failed\n%s\n", km.c_str());
        return 1;
      }
      std::uint32_t rr[28] = {};
      std::memcpy(rr, gr275->output.data(), sizeof(rr));
      const std::uint32_t exp275[28] = {
          0xBC003C00U, 0xFBFF7BFFU,
          0x7FFFFFFFU, 0x80000000U, 0x00000000U, 0x7FFFFFFFU, 0x80000000U,
          0x00000000U, 0x00000000U, 0xFFFFFFFFU, 0xFFFFFFFFU,
          0x00000000U, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU,
          0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU,
          0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU,
          0x00000000U, 0xFFFFFFFFU, 0xFFFFFFFFU,
      };
      int r275_pass = 0;
      for (int i = 0; i < 28; ++i) {
        if (rr[i] == exp275[i]) ++r275_pass;
        else std::fprintf(stderr, "FAIL: r275[%02d] got=%#010x expected=%#010x\n", i, rr[i], exp275[i]);
      }
      if (r275_pass != 28) {
        std::fprintf(stderr, "FAIL: gemini r275 PKRTZ/CVT_SAT/VOPC_16BIT_CLASS (%d/28 GPU checks passed)\n", r275_pass);
        return 1;
      }
      std::fprintf(stdout,
                   "PASS: gemini r275 PKRTZ/CVT_SAT/VOPC_16BIT_CLASS + census/truncation (28/28 GPU checks)\n");
    }
  }

  std::fprintf(stdout, "PASS: RDNA 2 Chapter 13 opcodes executed on '%s'\n",
               ch13_gpu->device_name.c_str());
  return 0;
}
