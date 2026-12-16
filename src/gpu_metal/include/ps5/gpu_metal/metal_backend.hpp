#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::gpu_metal {

enum class GpuError : std::uint8_t {
  NoMetalDevice,
  InvalidLayer,
  InvalidBufferSize,
  ShaderCompileFailed,
  PipelineCreationFailed,
  CommandQueueFailed,
  CommandBufferFailed,
  Pm4ParseFailed,
  TextureCreationFailed,
};

struct ComputeSanityResult {
  std::string device_name;
  std::vector<float> output;
};

struct HeadlessRenderResult {
  std::string device_name;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::vector<std::uint8_t> bgra8_pixels;
};

struct GpuTelemetry {
  std::uint64_t translated_pipelines = 0;
  std::uint64_t fallback_pipelines = 0;
  std::uint64_t render_targets = 0;
  std::uint64_t draws_executed = 0;
  std::uint64_t dispatches_seen = 0;
  std::uint64_t video_out_presents = 0;
  std::uint64_t command_buffers_committed = 0;
};

/// Runs a headless Metal compute shader (`out[i] = in[i] + 1.0f`) on the default GPU.
[[nodiscard]] std::expected<ComputeSanityResult, GpuError>
run_headless_compute_add_one(std::span<const float> input) noexcept;

/// Compiles and runs an arbitrary MSL compute kernel (`buffer(0)` in, `buffer(1)` out) on the default GPU.
[[nodiscard]] std::expected<ComputeSanityResult, GpuError>
run_headless_compute_msl(std::string_view msl_source,
                         std::string_view entry_point,
                         std::span<const float> input) noexcept;

/// iter25: compiles an MSL source into a library only (no pipeline); returns true on success and
/// writes the compiler message into `err` on failure. Used by tests for generated shaders.
[[nodiscard]] bool metal_compile_msl_ok(std::string_view msl_source, std::string& err) noexcept;

/// Renders a triangle using Apple Silicon native Metal 3 mesh shaders (MTLMeshRenderPipelineDescriptor)
/// into an offscreen BGRA8 texture and returns the readback pixels.
[[nodiscard]] std::expected<HeadlessRenderResult, GpuError>
run_headless_mesh_render(std::uint32_t width, std::uint32_t height) noexcept;

/// gemini 31r (Claude Round 56): runs the live GPU gfx10_retile compute kernel on a width x height
/// surface and verifies byte-for-byte equality against CPU gfx10::tile_level0.
[[nodiscard]] std::expected<void, GpuError>
run_headless_retile_sanity(std::uint32_t width,
                           std::uint32_t height,
                           std::uint32_t swizzle_mode,
                           std::uint32_t bpp) noexcept;

/// Verifies persistent on-disk MTLBinaryArchive (render, mesh, and >64KB -Os compute PSOs),
/// MTLLibrary deduplication cache, and archive reload on the live Metal GPU.
[[nodiscard]] std::expected<void, GpuError>
run_headless_binary_archive_sanity() noexcept;

/// Round 267/270/272 diagnostic (kept out of the install gate):
/// - nullptr: create A, add P1, serialize; load B, add P2, serialize; load C and check P1/P2/P3.
/// - non-null path: load existing archive (read-only), serialize twice to /tmp with no additions,
///   add one compute pipeline and serialize a third time, then verify reload hit/miss.
[[nodiscard]] std::expected<void, GpuError>
run_headless_binary_archive_reserialize_test(const char* existing_archive_path = nullptr) noexcept;

/// Round 276 gate checks:
/// 1) Synthetic >4096-dword PS truncated at 4096 (endpgm=0, mrt0_exp=0) and complete at 65536
///    (endpgm=1, mrt0_exp=1) with exact GPU rendered colour.
/// 2) RG32Float -> RG32Uint format-view read bit-exactness.
/// 3) RG32Uint format-view write -> RG32Float parent read bit-exactness (incl. subnormal + NaN).
[[nodiscard]] std::expected<void, GpuError>
run_headless_r276_sanity() noexcept;

/// Round 277 gate checks:
/// 1) Draw -> RG32Float RT -> texture2d<float, access::sample>::read() + as_type<uint> bit-exactness.
/// 2) Draw -> R32Float RT -> texture2d<float, access::sample>::read() + as_type<uint> bit-exactness.
/// 3) CS texture2d<float, access::write> -> R32Float UAV -> texture2d<float, access::sample>::read() bit-exactness.
[[nodiscard]] std::expected<void, GpuError>
run_headless_r277_sanity() noexcept;

/// Round 278 gate checks:
/// 1) Layered read-only base + fresh writable delta MTLBinaryArchive shard persistence & multi-archive HIT.
/// 2) MTLCommandBufferDescriptor with MTLCommandBufferErrorOptionEncoderExecutionStatus + labeled encoder.
[[nodiscard]] std::expected<void, GpuError>
run_headless_r278_sanity() noexcept;

// Round 284 gate: PS5_VGPR256 (v130 vs v2, movrel 127->128, per-shader v[] sizing).
[[nodiscard]] std::expected<void, GpuError>
run_headless_r284_sanity() noexcept;

struct Pm4DmaDataAction;
// Round 287 gate: PS5_GDS (ds_append gds counter round-trip + DMA_DATA GDS clear/readback).
[[nodiscard]] std::expected<void, GpuError>
run_headless_r287_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r288_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r289_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r290_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r294_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r295_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r298_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r299_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r291_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r292_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r311_mimg_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r316_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r318_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r319_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r320_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r321_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r322_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r323_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r324_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r325_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r326_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r327_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r328_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r331_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r330_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r329_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r333_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r335_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r336_sanity() noexcept;
[[nodiscard]] std::expected<void, GpuError> run_headless_r337_depth_init_sanity() noexcept;

// R287: apply one GDS-side DMA_DATA (dst_sel 1 or src_sel 1) to a 64 KB GDS image; returns the first dword.
std::uint32_t r287_gds_dma_apply(std::uint8_t* gds, const Pm4DmaDataAction& dma, std::uint8_t* dst_host) noexcept;

/// Flushes any newly harvested pipelines in the persistent MTLBinaryArchive to disk.
void flush_binary_archive_cache() noexcept;

/// Native Metal backend executing PM4 Type-3 command buffers against CAMetalLayer or headless textures.
class TriangleRenderer {
 public:
  ~TriangleRenderer();

  TriangleRenderer(const TriangleRenderer&) = delete;
  TriangleRenderer& operator=(const TriangleRenderer&) = delete;
  TriangleRenderer(TriangleRenderer&&) noexcept = default;
  TriangleRenderer& operator=(TriangleRenderer&&) noexcept = default;

  [[nodiscard]] static std::expected<std::unique_ptr<TriangleRenderer>, GpuError>
  create(void* ca_metal_layer) noexcept;

  [[nodiscard]] static std::expected<std::unique_ptr<TriangleRenderer>, GpuError>
  create_headless(std::uint32_t width, std::uint32_t height) noexcept;

  /// Compiles and binds custom MSL vertex/fragment shaders (e.g., translated from RDNA 2).
  [[nodiscard]] std::expected<void, GpuError>
  set_shaders_msl(std::string_view vertex_msl,
                  std::string_view vertex_entry,
                  std::string_view fragment_msl,
                  std::string_view fragment_entry) noexcept;

  /// Executes a PM4 Type-3 command stream against the active layer or offscreen render target.
  [[nodiscard]] std::expected<void, GpuError>
  submit_pm4(std::span<const std::uint32_t> pm4_dwords) noexcept;

  /// Executes a live guest AGC PM4 DCB (dereferencing indirect register tables, caching offscreen
  /// render targets by CB_COLOR0_BASE, and translating/caching RDNA2 shaders to native Metal).
  [[nodiscard]] std::expected<void, GpuError>
  submit_pm4_guest(std::span<const std::uint32_t> pm4_dwords) noexcept;

  /// Presents a guest VideoOut swapchain buffer (or matching offscreen Metal render target)
  /// to the CAMetalLayer on VideoOut flip.
  void present_video_out(std::uint64_t buf_addr,
                         std::uint32_t width,
                         std::uint32_t height,
                         std::uint32_t pitch_in_pixel,
                         std::uint64_t pixel_format) noexcept;

  /// Returns live GPU pipeline/render-target telemetry.
  [[nodiscard]] GpuTelemetry telemetry() const noexcept;

  /// Reads back BGRA8 pixels from a headless render target.
  [[nodiscard]] std::expected<HeadlessRenderResult, GpuError>
  readback_headless() const noexcept;

  /// Convenience per-frame method that constructs and submits a PM4 clear+draw command stream.
  void render_frame(double elapsed_seconds) noexcept;
  void resize(std::uint32_t width_px, std::uint32_t height_px) noexcept;
  [[nodiscard]] std::string_view device_name() const noexcept;

 private:
  struct Impl;
  explicit TriangleRenderer(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

/// Resolves the mesh-only indirect vertex cap override (`PS5_MESH_INDIRECT_CAP`, 24-bit max),
/// falling back to `compute_cap` (`PS5_INDIRECT_CAP`) when unset or empty.
[[nodiscard]] std::uint32_t resolve_mesh_indirect_cap(const char* mesh_cap_env,
                                                      std::uint32_t compute_cap) noexcept;

}  // namespace ps5::gpu_metal
