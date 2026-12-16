#include "ps5/gpu_metal/metal_backend.hpp"

#include <cmath>
#include <cstdio>
#include <span>
#include <vector>
#include <cstdlib>
#include "ps5/gpu_metal/pm4.hpp"

int main() {
  constexpr std::size_t kCount = 64;
  std::vector<float> input(kCount);
  for (std::size_t i = 0; i < kCount; ++i) {
    input[i] = static_cast<float>(i) * 1.5f;
  }

  const auto result = ps5::gpu_metal::run_headless_compute_add_one(input);
  if (!result.has_value()) {
    std::fprintf(stderr, "Headless Metal compute failed (error code %u)\n",
                 static_cast<unsigned>(result.error()));
    return 1;
  }

  if (result->device_name.empty()) {
    std::fprintf(stderr, "Expected non-empty Metal device name\n");
    return 1;
  }

  if (result->output.size() != kCount) {
    std::fprintf(stderr, "Unexpected output size: %zu\n", result->output.size());
    return 1;
  }

  for (std::size_t i = 0; i < kCount; ++i) {
    const float expected = input[i] + 1.0f;
    if (std::fabs(result->output[i] - expected) > 1e-5f) {
      std::fprintf(stderr, "Mismatch at %zu: got %f, expected %f\n", i, result->output[i], expected);
      return 1;
    }
  }

  std::fprintf(stdout, "PASS: Metal compute sanity on '%s' (%zu elements)\n",
               result->device_name.c_str(), kCount);

  // gemini 31r (Claude Round 56): verify GPU gfx10_retile kernel against CPU tile_level0 on 960x540 mode=27.
  const auto retile_res = ps5::gpu_metal::run_headless_retile_sanity(960U, 540U, 27U, 4U);
  if (!retile_res.has_value()) {
    std::fprintf(stderr, "FAIL: GPU gfx10_retile 960x540 mode=27 mismatch (error code %u)\n",
                 static_cast<unsigned>(retile_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: GPU gfx10_retile 960x540 mode=27 bit-exact vs CPU tile_level0\n");

  // Apple Metal / Apple Silicon ARM: verify persistent MTLBinaryArchive + MTLLibrary dedup + -Os.
  const auto archive_res = ps5::gpu_metal::run_headless_binary_archive_sanity();
  if (!archive_res.has_value()) {
    std::fprintf(stderr, "FAIL: Metal MTLBinaryArchive + -Os sanity failed (error code %u)\n",
                 static_cast<unsigned>(archive_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Metal persistent MTLBinaryArchive (render+mesh+compute) + -Os + MTLLibrary cache\n");

  // Round 276 gate: >4096-dword PS read window + bidirectional RG32Float <-> RG32Uint format views.
  const auto r276_res = ps5::gpu_metal::run_headless_r276_sanity();
  if (!r276_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 276 read-window / format-view GPU sanity failed (error code %u)\n",
                 static_cast<unsigned>(r276_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 276 >4096-dword PS read window + RG32Float<->RG32Uint format views (3/3 GPU checks)\n");

  // Round 277 gate: PS5_INT32_FLOAT_BIND draw + UAV integer bit-pattern round-trip through float-typed slots.
  const auto r277_res = ps5::gpu_metal::run_headless_r277_sanity();
  if (!r277_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 277 int32-float-bind GPU sanity failed (error code %u)\n",
                 static_cast<unsigned>(r277_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 277 PS5_INT32_FLOAT_BIND draw+UAV -> float-slot bit-exactness (3/3 GPU checks)\n");

  // Round 278 gate: layered read-only+delta MTLBinaryArchive persistence + CB encoder errorOptions.
  const auto r278_res = ps5::gpu_metal::run_headless_r278_sanity();
  if (!r278_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 278 layered binary archive / CB errorOptions sanity failed (error code %u)\n",
                 static_cast<unsigned>(r278_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 278 layered MTLBinaryArchive shards + CB encoderExecutionStatus (2/2 GPU checks)\n");

  // Round 284 gate: PS5_VGPR256 -- guest v128..v255 no longer alias v0..v127.
  const auto r284_res = ps5::gpu_metal::run_headless_r284_sanity();
  if (!r284_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 284 VGPR256 GPU sanity failed (error code %u)\n",
                 static_cast<unsigned>(r284_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 284 PS5_VGPR256 v130/v2 distinct + movrel 127->128 + per-shader v[] sizing + v127/v128/v255 distinct ON & alias OFF (5/5 GPU checks)\n");

  // Round 286 gate: PS5_DMA_L2 -- a DMA_DATA with src_sel=3/dst_sel=3 (address via L2) is parsed as a copy.
  // R287: the PM4 parser reads PS5_GDS once per process (first DMA_DATA), so it is set before the first parse.
  setenv("PS5_GDS", "1", 1);
  {
    setenv("PS5_DMA_L2", "1", 1);
    const std::uint32_t pkt[7] = {(3U << 30U) | (5U << 16U) | (0x50U << 8U), (3U << 29U) | (3U << 20U),
                                  0x00100000U, 0x71U, 0x00200000U, 0x72U, 64U};
    const auto parsed = ps5::gpu_metal::process_pm4_stream(std::span<const std::uint32_t>(pkt, 7));
    unsetenv("PS5_DMA_L2");
    bool ok = false;
    if (parsed.has_value() && parsed->dma_copies.size() == 1U) {
      const auto& d = parsed->dma_copies[0];
      ok = d.src_addr == 0x7100100000ULL && d.dst_addr == 0x7200200000ULL && d.num_bytes == 64U && d.src_sel == 3U && d.dst_sel == 3U;
    }
    if (!ok) {
      std::fprintf(stderr, "FAIL: Round 286 PS5_DMA_L2 DMA_DATA sel=3 parse\n");
      return 1;
    }
    std::fprintf(stdout, "PASS: Round 286 PS5_DMA_L2 DMA_DATA src_sel=3/dst_sel=3 parsed as copy (1/1 checks)\n");
  }

  // Round 287 gate: PS5_GDS -- ds_append gds counter round-trip + DMA_DATA GDS clear/readback.
  const auto r287_res = ps5::gpu_metal::run_headless_r287_sanity();
  if (!r287_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 287 GDS sanity failed (error code %u)\n", static_cast<unsigned>(r287_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 287 PS5_GDS OFF no-binding + ds_append gds counter=64 + per-wave returns {0,32} + DMA_DATA GDS clear/readback (4/4 checks)\n");
  // Round 289 gate: PS5_INT_VIEW_8BIT -- 8-bit UINT T# on a unorm view returns the integer (OFF/ON/bit-clear arms).
  if (const auto r289_res = ps5::gpu_metal::run_headless_r289_sanity(); !r289_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 289 INT_VIEW_8BIT sanity failed (error code %u)\n", static_cast<unsigned>(r289_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 289 PS5_INT_VIEW_8BIT R8 pattern: OFF float n/255 16/16, ON uint n 16/16, ON bit-clear float 16/16 (3/3 checks)\n");
  // Round 294 gate: PS5_BIN0_UNCAP exempts only cs 0x71d0323c00, only up to 921600 groups (1-D), only when on.
  if (const auto r294_res = ps5::gpu_metal::run_headless_r294_sanity(); !r294_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 294 BIN0_UNCAP gate failed\n");
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 294 PS5_BIN0_UNCAP: keyed shader within bound exempt; over bound, 2-D, other shaders, flag off all keep the cap (8/8 cases)\n");
  // Round 295 gate: PS5_BIN0_CHUNK chunked dispatch (base group via s_regs[23], replayed bindings) == whole dispatch.
  if (const auto r295_res = ps5::gpu_metal::run_headless_r295_sanity(); !r295_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 295 BIN0_CHUNK gate failed (error code %u)\n", static_cast<unsigned>(r295_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 295 PS5_BIN0_CHUNK: 300000 groups whole == 3 chunks (own CBs, replayed bindings), identity, flag-off compile differs\n");
  // Round 299 gate: PS5_BIN0_LOOPMIN only raises the bin-0 pass (other shaders keep their cap) + auto chunk sizing.
  if (const auto r299_res = ps5::gpu_metal::run_headless_r299_sanity(); !r299_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 299 LOOPMIN gate failed (error code %u)\n", static_cast<unsigned>(r299_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 299 PS5_BIN0_LOOPMIN: bin-0 only, others keep cap, off unchanged, clamp; auto chunk sizing (10/10)\n");
  // Round 298 gate: PS5_BIG_RT sizing/lookup helpers + 8192x10240 Depth16 render, exact far-corner readback through texture2d<float>.
  if (const auto r298_res = ps5::gpu_metal::run_headless_r298_sanity(); !r298_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 298 BIG_RT gate failed (error code %u)\n", static_cast<unsigned>(r298_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 298 PS5_BIG_RT: helpers 9/9 + 8192x10240 Depth16 far corner/origin/inside/outside exact (13/13 checks)\n");
  // Round 292 gate: PS5_MESH_INSTANCES object-grid instance rows.
  if (const auto r292_res = ps5::gpu_metal::run_headless_r292_sanity(); !r292_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 292 MESH_INSTANCES gate failed (error code %u)\n", static_cast<unsigned>(r292_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 292 PS5_MESH_INSTANCES rows: 300/1->1, 300/256->256, 100/256->100, 2000/256->256 exact (4/4 checks)\n");
  // Round 291 gate: PS5_STENCIL_ALIAS stencil -> 8-bit copy reads back exactly.
  if (const auto r291_res = ps5::gpu_metal::run_headless_r291_sanity(); !r291_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 291 STENCIL_ALIAS gate failed (error code %u)\n", static_cast<unsigned>(r291_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 291 PS5_STENCIL_ALIAS: 256x144 stencil pattern -> R8 bytes 36864/36864 and sampled uint 36864/36864 exact (2/2 checks)\n");
  // Round 290 gate: PS5_ALIAS_RETILE round trip (8bpp 1280x720 mode 27 written, 32_UINT 640x360 read).
  if (const auto r290_res = ps5::gpu_metal::run_headless_r290_sanity(); !r290_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 290 ALIAS_RETILE round-trip failed (error code %u)\n", static_cast<unsigned>(r290_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 290 PS5_ALIAS_RETILE round trip: GPU re-tile 8bpp 1280x720 m27 == CPU, equal footprint, 230400/230400 32_UINT words exact (3/3 checks)\n");
  // Round 288 gate: PS5_MUBUF_RANGE store range check (arm follows the process env: OFF -> 64 writes, ON -> 10).
  if (const auto r288_res = ps5::gpu_metal::run_headless_r288_sanity(); !r288_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 288 MUBUF range sanity failed (error code %u)\n", static_cast<unsigned>(r288_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 288 PS5_MUBUF_RANGE=%s idxen store range check (guard presence + %s/64 writes)\n",
               (std::getenv("PS5_MUBUF_RANGE") != nullptr && std::getenv("PS5_MUBUF_RANGE")[0] == '1') ? "1" : "0",
               (std::getenv("PS5_MUBUF_RANGE") != nullptr && std::getenv("PS5_MUBUF_RANGE")[0] == '1') ? "10" : "64");
  // Round 311 gate: PS5_MIMG_GET_RESINFO (2D/3D mip dims + OOB mip + dmask) & PS5_MIMG_SAMPLE_C_LZ (depth_compare_func).
  if (const auto r311_res = ps5::gpu_metal::run_headless_r311_mimg_sanity(); !r311_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 311 MIMG GET_RESINFO/SAMPLE_C_LZ gate failed (error code %u)\n", static_cast<unsigned>(r311_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 311 PS5_MIMG_GET_RESINFO (2D/3D mips+OOB+dmask) & PS5_MIMG_SAMPLE_C_LZ (GREATER/LESS/NEVER/ALWAYS) gate\n");
  // Round 316 gate: PS5_VARIANT_SYNC_BASES (CS RGBA16F write -> variant sync -> RG11B10 graphics read).
  if (const auto r316_res = ps5::gpu_metal::run_headless_r316_sanity(); !r316_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 316 variant-sync RGBA16F<->RG11B10 gate failed (error code %u)\n", static_cast<unsigned>(r316_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 316 PS5_VARIANT_SYNC_BASES: CS RGBA16F write -> variant sync -> RG11B10 graphics read + reverse sync exact within RG11B10 precision\n");
  // Round 318 gate: PS5_CFG_SLOAD_FIX (early-exit s_load vs user-data, equal CONFLICT, differing CONFLICT) + default-OFF mask/gather_o ops.
  if (const auto r318_res = ps5::gpu_metal::run_headless_r318_sanity(); !r318_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 318 CFG_SLOAD_FIX/CONFLICT gate failed (error code %u)\n", static_cast<unsigned>(r318_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 318 PS5_CFG_SLOAD_FIX (definite early-exit user-data + equal CONFLICT bind + differing CONFLICT preserve/log) + SCALAR_MASK_OPS/MIMG_GATHER_O\n");
  // Round 319 gate: PS5_BINDLESS_TEX + PS5_BINDLESS_TEX_ONLY scoping + 4-entry Metal GPU bindless T# table + PS5_CHUNK_LOOP_BUDGET helper.
  if (const auto r319_res = ps5::gpu_metal::run_headless_r319_sanity(); !r319_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 319 BINDLESS_TEX gate failed (error code %u)\n", static_cast<unsigned>(r319_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 319 PS5_BINDLESS_TEX + _ONLY scoping + 4-entry GPU bindless T# table (exact 4/4 textures + used-idx telemetry) + CHUNK_LOOP_BUDGET helper\n");
  // Round 320 gate: PS5_DIAG_BIN_RGB + PS5_DIAG_BIN_RGB_ONLY scoping (alpha>0 -> 0.5*alpha RGB, alpha==0 untouched).
  if (const auto r320_res = ps5::gpu_metal::run_headless_r320_sanity(); !r320_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 320 DIAG_BIN_RGB gate failed (error code %u)\n", static_cast<unsigned>(r320_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 320 PS5_DIAG_BIN_RGB + _ONLY scoping (alpha>0 -> 0.5*alpha RGB, alpha==0 untouched)\n");
  // Round 321 gate: PS5_CS_BIND_CFG_WALK + _ONLY scoping (CFG worklist resolves bindings behind early-out branches that clobber base SGPRs).
  if (const auto r321_res = ps5::gpu_metal::run_headless_r321_sanity(); !r321_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 321 CS_BIND_CFG_WALK gate failed (error code %u)\n", static_cast<unsigned>(r321_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 321 PS5_CS_BIND_CFG_WALK + _ONLY scoping (early-out s[12:13] clobber isolated, b5/b6/b8/b11 resolved live)\n");
  // Round 322 gate: PS5_TEX2D_ARRAY (dim=5 -> texture2d_array + 3-slice GPU round-trip), PS5_IMG_EXTRA_8 (cap 3->8 + overflow census),
  // PS5_CFG_WALK_DEEP (walk-scoped 16384 steps / 256 states, upsampler unchanged, wo>4096 reached), PS5_IMG_STORE_ZERO_FILL (dmask=0x7 alpha 1.0f vs 0.0f).
  if (const auto r322_res = ps5::gpu_metal::run_headless_r322_sanity(); !r322_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 322 gate failed (error code %u)\n", static_cast<unsigned>(r322_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 322 PS5_TEX2D_ARRAY (dim=5 + 3-slice GPU round-trip) + PS5_IMG_EXTRA_8 (3->8) + PS5_CFG_WALK_DEEP (upsampler invariant + wo>4096) + PS5_IMG_STORE_ZERO_FILL (dmask=0x7 alpha 0.0f)\n");
  // Round 323 gate: PS5_MIMG_ATOMICS + _ONLY scoping, ISA-correct RDNA2 MIMG atomic opcodes (15..31 excl. 19),
  // slice-aware texture2d_array/2D/3D hardware Metal texture atomics on R32Uint views + live 3-slice GPU round-trip.
  if (const auto r323_res = ps5::gpu_metal::run_headless_r323_sanity(); !r323_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 323 gate failed (error code %u)\n", static_cast<unsigned>(r323_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 323 PS5_MIMG_ATOMICS + _ONLY (ISA opcodes 15..31, dim=5/2D/3D Metal texture atomics + 3-slice GPU round-trip)\n");
  // Round 324 gate: (1) PS5_MIMG_ATOMICS no R32Float view on is_write for existing R32Uint+ShaderAtomic (two writes, same base, full-size atomic),
  // (2) match_tex_type 1-slice 2DArray view for type-9 2D textures read with dim=5 (GPU round-trip), (3) PS5_R324_DIAG default-off.
  if (const auto r324_res = ps5::gpu_metal::run_headless_r324_sanity(); !r324_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 324 gate failed (error code %u)\n", static_cast<unsigned>(r324_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 324 atomic R32Uint no-R32Float-view on 2nd write + 1-slice 2DArray view GPU read + PS5_R324_DIAG default-off\n");
  // Round 325 gate: PS5_WRITES_MEM_ADDR=1 (default-off) passes ps_addr into ps_writes_mem() so PS5_MIMG_ATOMICS_ONLY-listed
  // PS draws with wmask=0 and no depth write are kept and set atomic bits; flag OFF and unlisted PS stay unchanged.
  if (const auto r325_res = ps5::gpu_metal::run_headless_r325_sanity(); !r325_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 325 gate failed (error code %u)\n", static_cast<unsigned>(r325_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 325 PS5_WRITES_MEM_ADDR=1 (default-off, address-aware ps_writes_mem_cache, GPU atomic OR wmask=0 kept, unlisted unchanged)\n");
  // Round 326 gate (test-only): RG32Uint -> RG32Float view read + as_type<uint>() bit-exactness under fast math (CS + PS).
  if (const auto r326_res = ps5::gpu_metal::run_headless_r326_sanity(); !r326_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 326 gate failed (error code %u)\n", static_cast<unsigned>(r326_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 326 RG32Float view fast-math read + as_type<uint>() bit-exactness (t6 NaNs + subnormals, CS + PS)\n");
  // Round 327 gate: PS5_EXEC_LO_LANE + PS5_EXEC_LO_LANE_ONLY scoping (default-off; wave32 scalar bitmask -> per-lane exec_on).
  if (const auto r327_res = ps5::gpu_metal::run_headless_r327_sanity(); !r327_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 327 gate failed (error code %u)\n", static_cast<unsigned>(r327_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 327 PS5_EXEC_LO_LANE + _ONLY scoping (default-off, scalar mask 0x1 -> lane 0 only + divergent if/else ON==OFF on GPU)\n");
  // Round 328 gate: r316_encode_variant_copy flushes an open render encoder on the same CB, preserves earlier draw pixels via MTLLoadActionLoad, and skips mismatched size/usage.
  if (const auto r328_res = ps5::gpu_metal::run_headless_r328_sanity(); !r328_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 328 gate failed (error code %u)\n", static_cast<unsigned>(r328_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 328 r316_encode_variant_copy mid-pass flush + MTLLoadActionLoad preservation + size/usage mismatch skip\n");
  if (!ps5::gpu_metal::run_headless_r331_sanity()) {
    std::fprintf(stderr, "FAIL: Round 331 GPU gates\n");
    return 1;
  }
  std::puts("PASS: Round 331 SDWA_CNDMASK_FMOD and DIAG_COMP_UI_ALPHA0 OFF/miss/ON GPU gates");
  if (!ps5::gpu_metal::run_headless_r330_sanity()) {
    std::fprintf(stderr, "FAIL: Round 330 V# reaching definitions\n");
    return 1;
  }
  std::puts("PASS: Round 330 PS5_VSHARP_DEFS OFF/miss/ON GPU quad reuse");
  // Round 329 gate: (1) PS5_SDWA_MOV_FMOD + _ONLY (WORD_0/WORD_1/BYTE/DWORD x neg/abs/abs+neg + dst_preserve),
  // (2) PS5_NULL_BUF_CENSUS ([r329-null-buf]), (3) PS5_ZERO_NULL_RO_BUF + _ONLY (poisoned dummy vs clean zero_ro + write isolation).
  if (const auto r329_res = ps5::gpu_metal::run_headless_r329_sanity(); !r329_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 329 gate failed (error code %u)\n", static_cast<unsigned>(r329_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 329 PS5_SDWA_MOV_FMOD + PS5_NULL_BUF_CENSUS + PS5_ZERO_NULL_RO_BUF (all 3 gates ON/OFF/_ONLY)\n");
  if (const auto r333_res = ps5::gpu_metal::run_headless_r333_sanity(); !r333_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 333 MUBUF load range gate failed (error code %u)\n", static_cast<unsigned>(r333_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 333 PS5_MUBUF_LOAD_RANGE + _ONLY (idxen/raw/dwordx4-straddle/format-SEL_1 OFF/miss/ON)\n");
  if (const auto r335_res = ps5::gpu_metal::run_headless_r335_sanity(); !r335_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 335 SMEM load range gate failed (error code %u)\n", static_cast<unsigned>(r335_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 335 PS5_SMEM_LOAD_RANGE (mode 1/2/_ONLY/LOG) + PROBE_BUF_DW 1-shader cap lift\n");
  if (const auto r336_res = ps5::gpu_metal::run_headless_r336_sanity(); !r336_res.has_value()) {
    std::fprintf(stderr, "FAIL: Round 336 loopcap64 / ind_hist gate failed (error code %u)\n", static_cast<unsigned>(r336_res.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 336/336.2 LOOPCAP64 + IND_HIST + STICKY + EXEC_MOV_B64 + PS5_DIAG_VGPR_FORCE (OFF/miss/refuse/ON/active-lane)\n");
  if (const auto r337_di = ps5::gpu_metal::run_headless_r337_depth_init_sanity(); !r337_di.has_value()) {
    std::fprintf(stderr, "FAIL: Round 337 PS5_DEPTH_INIT_FAR gate failed (error code %u)\n", static_cast<unsigned>(r337_di.error()));
    return 1;
  }
  std::fprintf(stdout, "PASS: Round 337 PS5_DEPTH_INIT_FAR (Depth32Float+Depth16Unorm OFF/_ONLY-empty/_ONLY-miss/ON 1.0 readback + post-init revert)\n");
  return 0;
}
