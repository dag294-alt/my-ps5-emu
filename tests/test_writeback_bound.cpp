#include "gfx10_detile.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

int main() {
  using ps5::gpu_metal::gfx10::Level0Layout;
  using ps5::gpu_metal::gfx10::detile_level0;
  using ps5::gpu_metal::gfx10::plan_tiled_writeback;
  using ps5::gpu_metal::gfx10::plan_writeback;
  using ps5::gpu_metal::gfx10::tile_level0;

  // 1. Raw linear write-back plan checks.
  const auto tiled = plan_writeback(40U * 64U * 1024U, 40U * 64U * 1024U, true);
  if (tiled || tiled.reason == nullptr) {
    std::fprintf(stderr, "FAIL: tiled descriptor must be rejected by raw linear plan\n");
    return 1;
  }
  const auto ok_reader = plan_writeback(1024U, 2048U, false);
  if (!ok_reader || ok_reader.offset != 0U || ok_reader.bytes != 1024U) {
    std::fprintf(stderr, "FAIL: complete linear footprint must succeed\n");
    return 1;
  }
  const auto short_reader = plan_writeback(4096U, 1024U, false);
  if (short_reader || short_reader.bytes != 0U) {
    std::fprintf(stderr, "FAIL: short linear reader must be rejected\n");
    return 1;
  }
  const auto empty_fp = plan_writeback(0U, 4096U, false);
  if (empty_fp || empty_fp.bytes != 0U) {
    std::fprintf(stderr, "FAIL: empty footprint must be rejected\n");
    return 1;
  }

  // 2. Claude Round 34/37: 960x540 4bpp SW_64KB tiled footprint = 1024x640x4 = 2,621,440 (40x64KB).
  {
    Level0Layout L{};
    const auto tp_short = plan_tiled_writeback(25U, 4U, 2U, 960U, 540U, 1U, 960U * 540U * 4U, L);
    if (tp_short || tp_short.bytes != 0U) {
      std::fprintf(stderr, "FAIL: tight 960x540 reader must be rejected for 40x64KB tiled footprint\n");
      return 1;
    }
    const auto tp_ok = plan_tiled_writeback(25U, 4U, 2U, 960U, 540U, 1U, 40U * 64U * 1024U, L);
    if (!tp_ok || tp_ok.bytes != 40U * 64U * 1024U) {
      std::fprintf(stderr, "FAIL: 960x540 4bpp SW_64KB_S_X expected 2621440 bytes, got %zu\n", tp_ok.bytes);
      return 1;
    }
  }

  // 3. Claude Round 37: tile_level0 -> detile_level0 byte-exact round-trip across GFX10 swizzle modes.
  struct Case {
    std::uint32_t mode;
    std::uint32_t elem_log2;
    std::uint32_t w;
    std::uint32_t h;
    std::uint32_t xor_bytes;
  };
  const Case cases[] = {
      {5U,  0U, 64U,  48U,  0U},      // SW_4KB_S, 1 bpp
      {6U,  1U, 80U,  45U,  0U},      // SW_4KB_D, 2 bpp
      {9U,  2U, 128U, 72U,  0U},      // SW_64KB_S, 4 bpp
      {10U, 3U, 96U,  54U,  0U},      // SW_64KB_D, 8 bpp
      {25U, 2U, 160U, 90U,  0x300U},  // SW_64KB_S_X, 4 bpp with pipe/bank XOR
      {26U, 3U, 64U,  64U,  0x700U},  // SW_64KB_D_X, 8 bpp with pipe/bank XOR
      {25U, 2U, 960U, 540U, 0U},      // Wolverine 0x7164a00000 exact dimensions (960x540, 4 bpp)
  };
  for (const auto& c : cases) {
    Level0Layout L{};
    const auto tp = plan_tiled_writeback(c.mode, 4U, c.elem_log2, c.w, c.h, 1U, 64ULL << 20U, L);
    if (!tp) {
      std::fprintf(stderr, "FAIL: plan_tiled_writeback failed for mode=%u elem_log2=%u\n", c.mode, c.elem_log2);
      return 1;
    }
    const std::size_t eb = 1U << c.elem_log2;
    const std::size_t row_bytes = static_cast<std::size_t>(c.w) * eb;
    const std::size_t lin_bytes = row_bytes * c.h;
    std::vector<std::uint8_t> src(lin_bytes);
    for (std::size_t i = 0; i < lin_bytes; ++i) {
      src[i] = static_cast<std::uint8_t>((i * 131U + c.mode * 17U + 7U) & 0xFFU);
    }
    std::vector<std::uint8_t> tiled_buf(static_cast<std::size_t>(L.bytes), 0xA5U);
    std::vector<std::uint8_t> roundtrip(lin_bytes, 0x00U);
    tile_level0(src.data(), row_bytes, L, c.elem_log2, c.w, c.h, c.xor_bytes, tiled_buf.data(), tiled_buf.size());
    detile_level0(tiled_buf.data(), tiled_buf.size(), L, c.elem_log2, c.w, c.h, c.xor_bytes, roundtrip.data(), row_bytes);
    if (roundtrip != src) {
      std::fprintf(stderr, "FAIL: tile->detile round-trip mismatch for mode=%u elem_log2=%u %ux%u xor=%#x\n",
                   c.mode, c.elem_log2, c.w, c.h, c.xor_bytes);
      return 1;
    }
  }

  std::printf("PASS: writeback_bound_sanity (linear + tiled footprint + 7 GFX10 round-trips)\n");
  return 0;
}
