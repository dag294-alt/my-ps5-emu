#include "ps5/gpu_metal/agc_device.hpp"
#include "ps5/gpu_metal/metal_backend.hpp"
#include "ps5/gpu_metal/pm4.hpp"
#include "ps5/shader_rdna2/compiler.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {

std::uint32_t float_bits(float v) noexcept {
  std::uint32_t out = 0;
  std::memcpy(&out, &v, sizeof(float));
  return out;
}

}  // namespace

int main() {
  // Translate a minimal RDNA 2 fragment shader (passes color -> exp mrt0 -> s_endpgm) to MSL.
  const std::array<std::uint32_t, 3> rdna2_ps = {
      0xF800000FU,  // exp mrt0, v0, v1, v2, v3
      0x03020100U,
      0xBF810000U,  // s_endpgm
  };
  const auto ps_msl =
      ps5::shader_rdna2::compile_gfx1013_to_msl(rdna2_ps, ps5::shader_rdna2::ShaderStage::Fragment);
  if (!ps_msl.has_value()) {
    std::fprintf(stderr, "Failed to translate RDNA 2 fragment shader\n");
    return 1;
  }

  constexpr const char* kTestVertexMsl = R"(
#include <metal_stdlib>
using namespace metal;

struct VertexOut {
  float4 position [[position]];
  float4 color;
};

vertex VertexOut vertex_main(uint vid [[vertex_id]]) {
  constexpr float2 pos[3] = {
      float2( 0.0f,  0.8f),
      float2(-0.8f, -0.8f),
      float2( 0.8f, -0.8f),
  };
  VertexOut out;
  out.position = float4(pos[vid], 0.0f, 1.0f);
  out.color = float4(1.0f, 0.0f, 0.0f, 1.0f);  // Solid red triangle
  return out;
}
)";

  auto renderer = ps5::gpu_metal::TriangleRenderer::create_headless(64, 64);
  if (!renderer.has_value()) {
    std::fprintf(stderr, "Failed to create headless Metal renderer\n");
    return 1;
  }

  const auto bound = (*renderer)->set_shaders_msl(
      kTestVertexMsl, "vertex_main", ps_msl->msl_source, ps_msl->entry_point);
  if (!bound.has_value()) {
    std::fprintf(stderr, "Failed to bind translated MSL shaders\n");
    return 1;
  }

  // Clear to solid blue (0, 0, 1, 1) via PM4 SET_CONTEXT_REG + DRAW_INDEX_AUTO(3)
  const std::array<std::uint32_t, 8> pm4_stream = {
      ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 5),
      ps5::gpu_metal::kCtxRegClearColorR,
      float_bits(0.0f),
      float_bits(0.0f),
      float_bits(1.0f),
      float_bits(1.0f),
      ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4DrawIndexAuto, 1),
      3U,
  };

  if (const auto sub = (*renderer)->submit_pm4(pm4_stream); !sub.has_value()) {
    std::fprintf(stderr, "submit_pm4 failed (%u)\n", static_cast<unsigned>(sub.error()));
    return 1;
  }

  const auto fb = (*renderer)->readback_headless();
  if (!fb.has_value() || fb->bgra8_pixels.size() != 64U * 64U * 4U) {
    std::fprintf(stderr, "readback_headless failed\n");
    return 1;
  }

  // Top-left corner (0, 0) should be clear color: BGRA = (255, 0, 0, 255) (blue)
  const std::size_t corner_idx = 0;
  if (fb->bgra8_pixels[corner_idx + 0] < 240 || fb->bgra8_pixels[corner_idx + 2] > 15) {
    std::fprintf(stderr, "Expected blue clear pixel at (0,0), got BGRA=(%u,%u,%u,%u)\n",
                 fb->bgra8_pixels[corner_idx + 0],
                 fb->bgra8_pixels[corner_idx + 1],
                 fb->bgra8_pixels[corner_idx + 2],
                 fb->bgra8_pixels[corner_idx + 3]);
    return 1;
  }

  // Center pixel (32, 32) is inside the red triangle: BGRA = (0, 0, 255, 255) (red)
  const std::size_t center_idx = (32U * 64U + 32U) * 4U;
  if (fb->bgra8_pixels[center_idx + 2] < 240 || fb->bgra8_pixels[center_idx + 0] > 15) {
    std::fprintf(stderr, "Expected red triangle pixel at (32,32), got BGRA=(%u,%u,%u,%u)\n",
                 fb->bgra8_pixels[center_idx + 0],
                 fb->bgra8_pixels[center_idx + 1],
                 fb->bgra8_pixels[center_idx + 2],
                 fb->bgra8_pixels[center_idx + 3]);
    return 1;
  }

  std::fprintf(stdout, "PASS: PM4 -> RDNA2-MSL -> Metal headless render & pixel readback on '%s'\n",
               fb->device_name.c_str());

  // Verify native Metal 3 mesh shader rendering (MTLMeshRenderPipelineDescriptor)
  const auto mesh_fb = ps5::gpu_metal::run_headless_mesh_render(64, 64);
  if (!mesh_fb.has_value() || mesh_fb->bgra8_pixels.size() != 64U * 64U * 4U) {
    std::fprintf(stderr, "run_headless_mesh_render failed (%u)\n",
                 static_cast<unsigned>(mesh_fb.error()));
    return 1;
  }
  // Center (32, 32) should have mesh triangle color float4(0.0, 1.0, 0.5, 1.0) -> BGRA ~ (128, 255, 0, 255)
  if (mesh_fb->bgra8_pixels[center_idx + 1] < 240 ||
      mesh_fb->bgra8_pixels[center_idx + 0] < 100 ||
      mesh_fb->bgra8_pixels[center_idx + 2] > 15) {
    std::fprintf(stderr, "Unexpected Metal 3 mesh pixel at (32,32): BGRA=(%u,%u,%u,%u)\n",
                 mesh_fb->bgra8_pixels[center_idx + 0],
                 mesh_fb->bgra8_pixels[center_idx + 1],
                 mesh_fb->bgra8_pixels[center_idx + 2],
                 mesh_fb->bgra8_pixels[center_idx + 3]);
    return 1;
  }
  const ps5::gpu_metal::AgcSubmitDesc agc_desc{
      .queue = ps5::gpu_metal::AgcQueueKind::DirectCommandBuffer,
      .guest_cmd_ptr = reinterpret_cast<std::uintptr_t>(pm4_stream.data()),
      .dword_count = static_cast<std::uint32_t>(pm4_stream.size()),
      .fence_addr = 0ULL,
      .fence_value = 0ULL,
  };
  if (agc_desc.queue != ps5::gpu_metal::AgcQueueKind::DirectCommandBuffer ||
      agc_desc.dword_count != pm4_stream.size()) {
    std::fprintf(stderr, "AgcSubmitDesc check failed\n");
    return 1;
  }

  // Verify multi-DCB guest batching: multiple submit_pm4_guest calls stay in one pending command buffer until flip.
  {
    auto batch_renderer = ps5::gpu_metal::TriangleRenderer::create_headless(64, 64);
    if (!batch_renderer.has_value()) {
      std::fprintf(stderr, "Failed to create batch test renderer\n");
      return 1;
    }
    const std::array<std::uint32_t, 3> rdna2_vs = {
        0xF80000CF,  // exp pos0, v0, v1, v2, v3
        0x03020100U,
        0xBF810000U,  // s_endpgm
    };
    const std::uint64_t vs_addr = reinterpret_cast<std::uintptr_t>(rdna2_vs.data());
    const std::uint64_t ps_addr = reinterpret_cast<std::uintptr_t>(rdna2_ps.data());
    const std::array<std::uint32_t, 12> guest_dcb = {
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetShReg, 3),
        ps5::gpu_metal::kShRegSpiShaderPgmLoVs,
        static_cast<std::uint32_t>(vs_addr >> 8U),
        static_cast<std::uint32_t>(vs_addr >> 40U),
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetShReg, 3),
        ps5::gpu_metal::kShRegSpiShaderPgmLoPs,
        static_cast<std::uint32_t>(ps_addr >> 8U),
        static_cast<std::uint32_t>(ps_addr >> 40U),
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4DrawIndexAuto, 1),
        3U,
    };
    const std::span<const std::uint32_t> dcb_span(guest_dcb.data(), 10U);
    for (int i = 0; i < 4; ++i) {
      if (const auto sub = (*batch_renderer)->submit_pm4_guest(dcb_span); !sub.has_value()) {
        std::fprintf(stderr, "submit_pm4_guest[%d] failed (%u)\n", i, static_cast<unsigned>(sub.error()));
        return 1;
      }
    }
    const auto mid_tel = (*batch_renderer)->telemetry();
    if (mid_tel.draws_executed != 4ULL || mid_tel.command_buffers_committed != 0ULL) {
      std::fprintf(stderr, "Expected 4 batched draws and 0 commits before flip, got draws=%llu commits=%llu\n",
                   static_cast<unsigned long long>(mid_tel.draws_executed),
                   static_cast<unsigned long long>(mid_tel.command_buffers_committed));
      return 1;
    }
    (*batch_renderer)->present_video_out(0ULL, 64U, 64U, 64U, 0ULL);
    const auto post_tel = (*batch_renderer)->telemetry();
    if (post_tel.command_buffers_committed != 1ULL) {
      std::fprintf(stderr, "Expected 1 committed command buffer on flip, got %llu\n",
                   static_cast<unsigned long long>(post_tel.command_buffers_committed));
      return 1;
    }

    // 34b: verify RELEASE_MEM + WAIT_REG_MEM64 GPU-timeline MTLEvent sync without errors.
    alignas(16) std::uint64_t sync_label = 0ULL;
    const std::uint64_t label_addr = reinterpret_cast<std::uintptr_t>(&sync_label);
    const std::uint64_t expected_val = 0xCAFEBABE12345678ULL;
    const std::array<std::uint32_t, 17> sync_dcb = {
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4ReleaseMem, 6),
        0U,
        (2U << 29U),  // data_select=2 (64-bit immediate)
        static_cast<std::uint32_t>(label_addr & 0xFFFFFFFFULL),
        static_cast<std::uint32_t>(label_addr >> 32U),
        static_cast<std::uint32_t>(expected_val & 0xFFFFFFFFULL),
        static_cast<std::uint32_t>(expected_val >> 32U),
        ps5::gpu_metal::make_pm4_type3_header(0x93U, 7),  // WAIT_REG_MEM64
        3U,                                               // fn = EQ
        static_cast<std::uint32_t>(label_addr & 0xFFFFFFFFULL),
        static_cast<std::uint32_t>(label_addr >> 32U),
        static_cast<std::uint32_t>(expected_val & 0xFFFFFFFFULL),
        static_cast<std::uint32_t>(expected_val >> 32U),
        0xFFFFFFFFU,
        0xFFFFFFFFU,
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4DrawIndexAuto, 1),
        3U,
    };
    if (const auto sub = (*batch_renderer)->submit_pm4_guest(sync_dcb); !sub.has_value()) {
      std::fprintf(stderr, "34b sync submit_pm4_guest failed (%u)\n", static_cast<unsigned>(sub.error()));
      return 1;
    }
    (*batch_renderer)->present_video_out(0ULL, 64U, 64U, 64U, 0ULL);
    for (int w = 0; w < 200 && __atomic_load_n(&sync_label, __ATOMIC_ACQUIRE) != expected_val; ++w) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (__atomic_load_n(&sync_label, __ATOMIC_ACQUIRE) != expected_val) {
      std::fprintf(stderr, "34b RELEASE_MEM+WAIT_REG_MEM64 label mismatch: got=%#llx exp=%#llx\n",
                   static_cast<unsigned long long>(sync_label),
                   static_cast<unsigned long long>(expected_val));
      return 1;
    }
    const auto sync_tel = (*batch_renderer)->telemetry();
    if (sync_tel.draws_executed != post_tel.draws_executed + 1ULL ||
        sync_tel.command_buffers_committed <= post_tel.command_buffers_committed) {
      std::fprintf(stderr, "34b sync unexpected telemetry: draws=%llu committed=%llu (prev=%llu)\n",
                   static_cast<unsigned long long>(sync_tel.draws_executed),
                   static_cast<unsigned long long>(sync_tel.command_buffers_committed),
                   static_cast<unsigned long long>(post_tel.command_buffers_committed));
      return 1;
    }
  }

  // Iteration 30d: verify GFX10 stencil + DB_COUNT_CONTROL PM4 parsing, persistence, and CLEAR_STATE reset.
  {
    ps5::gpu_metal::Pm4RegisterState st{};
    const std::uint64_t stencil_addr = 0x71b0ee0000ULL;
    const std::array<std::uint32_t, 22> dcb1 = {
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2),
        ps5::gpu_metal::kCtxRegDbStencilInfo, 0x1U,
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2),
        ps5::gpu_metal::kCtxRegDbStencilWriteBase, static_cast<std::uint32_t>(stencil_addr >> 8U),
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2),
        ps5::gpu_metal::kCtxRegDbStencilWriteBaseHi, static_cast<std::uint32_t>(stencil_addr >> 40U),
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 4),
        ps5::gpu_metal::kCtxRegDbStencilControl, 0x00580310U, 0x01FFAA01U, 0x01FFBB02U,
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2),
        ps5::gpu_metal::kCtxRegDbStencilClear, 0x5AU,
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4SetContextReg, 2),
        ps5::gpu_metal::kCtxRegDbCountControl, 0x10001U,
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4DrawIndexAuto, 1),
        3U,
    };
    const auto r1 = ps5::gpu_metal::process_pm4_stream(dcb1, false, &st);
    if (!r1.has_value() || r1->draws.size() != 1U) {
      std::fprintf(stderr, "30d stencil PM4 parse failed\n");
      return 1;
    }
    const auto& d = r1->draws[0];
    if (d.db_stencil_base != stencil_addr || d.db_stencil_info != 0x1U ||
        d.db_stencil_control != 0x00580310U || d.db_stencil_refmask != 0x01FFAA01U ||
        d.db_stencil_refmask_bf != 0x01FFBB02U || d.db_stencil_clear != 0x5AU ||
        d.db_count_control != 0x10001U) {
      std::fprintf(stderr, "30d stencil PM4 register mismatch: base=%#llx info=%#x ctrl=%#x rm=%#x rmbf=%#x clr=%#x cnt=%#x\n",
                   static_cast<unsigned long long>(d.db_stencil_base), d.db_stencil_info,
                   d.db_stencil_control, d.db_stencil_refmask, d.db_stencil_refmask_bf,
                   d.db_stencil_clear, d.db_count_control);
      return 1;
    }
    const std::array<std::uint32_t, 4> dcb2 = {
        ps5::gpu_metal::make_pm4_type3_header(0x12, 1), 0U,  // CLEAR_STATE
        ps5::gpu_metal::make_pm4_type3_header(ps5::gpu_metal::kPm4DrawIndexAuto, 1), 3U,
    };
    const auto r2 = ps5::gpu_metal::process_pm4_stream(dcb2, false, &st);
    if (!r2.has_value() || r2->draws.size() != 1U ||
        r2->draws[0].db_stencil_base != 0ULL || r2->draws[0].db_stencil_info != 0U ||
        r2->draws[0].db_count_control != 0U) {
      std::fprintf(stderr, "30d CLEAR_STATE did not reset stencil/occlusion regs\n");
      return 1;
    }
  }

  {
    // [mesh-indirect-cap-gate]: default OFF falls back to compute cap; set overrides to 24-bit value.
    if (ps5::gpu_metal::resolve_mesh_indirect_cap(nullptr, 65536U) != 65536U ||
        ps5::gpu_metal::resolve_mesh_indirect_cap("", 65536U) != 65536U ||
        ps5::gpu_metal::resolve_mesh_indirect_cap("262144", 65536U) != 262144U ||
        ps5::gpu_metal::resolve_mesh_indirect_cap("0x40000", 65536U) != 262144U) {
      std::fprintf(stderr, "mesh_indirect_cap gate failed\n");
      return 1;
    }
  }

  std::fprintf(stdout, "PASS: Native Metal 3 mesh shader render on '%s'\n",
               mesh_fb->device_name.c_str());
  return 0;
}
