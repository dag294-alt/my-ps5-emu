#pragma once

#include "ps5/gpu_metal/metal_backend.hpp"

#include <cstdint>
#include <expected>

namespace ps5::gpu_metal {

enum class AgcQueueKind : std::uint8_t {
  DirectCommandBuffer,  // sceAgcDriverSubmitDcb
  AsyncComputeBuffer,   // sceAgcDriverSubmitAcb
};

struct AgcSubmitDesc {
  AgcQueueKind queue = AgcQueueKind::DirectCommandBuffer;
  std::uint64_t guest_cmd_ptr = 0;
  std::uint32_t dword_count = 0;
  std::uint64_t fence_addr = 0;
  std::uint64_t fence_value = 0;
};

struct AgcShaderStageDesc {
  std::uint64_t shader_addr = 0;
  std::uint32_t sgpr_count = 0;
  std::uint32_t vgpr_count = 0;
};

struct AgcScanoutDesc {
  std::uint32_t buffer_index = 0;
  std::uint64_t guest_surface_ptr = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t pitch = 0;
  std::uint32_t pixel_format = 0;
};

struct AgcDeviceStats {
  std::uint64_t dcb_submissions = 0;
  std::uint64_t acb_submissions = 0;
  std::uint64_t shaders_compiled = 0;
  std::uint64_t flips_presented = 0;
};

/// 1:1 PS5 AGC/PM4-to-Metal backend boundary separating libSceAgc / libSceAgcDriver HLE
/// from Metal command encoding and RDNA 2 -> MSL shader translation.
class IAgcDevice {
 public:
  virtual ~IAgcDevice() = default;

  /// Executes a guest PM4 DCB or ACB command stream in shared flat memory.
  [[nodiscard]] virtual std::expected<void, GpuError>
  submit_command_buffer(const AgcSubmitDesc& desc) noexcept = 0;

  /// Pre-translates and caches Metal PSO state for RDNA 2 VS/PS/MS stages.
  [[nodiscard]] virtual std::expected<void, GpuError>
  create_prim_state(const AgcShaderStageDesc& vs,
                    const AgcShaderStageDesc& ps) noexcept = 0;

  /// Presents a registered VideoOut scanout buffer via CAMetalLayer or headless readback.
  [[nodiscard]] virtual std::expected<void, GpuError>
  present_scanout(const AgcScanoutDesc& scanout) noexcept = 0;

  [[nodiscard]] virtual AgcDeviceStats agc_stats() const noexcept = 0;
};

}  // namespace ps5::gpu_metal
