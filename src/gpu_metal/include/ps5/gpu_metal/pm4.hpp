#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace ps5::gpu_metal {

enum class Pm4Error : std::uint8_t {
  EmptyStream,
  UnsupportedPacketType,
  TruncatedPacket,
  InvalidPayload,
};

inline constexpr std::uint8_t kPm4Nop = 0x10;
inline constexpr std::uint8_t kPm4SetBase = 0x11;
inline constexpr std::uint8_t kPm4IndexBufferSize = 0x13;
inline constexpr std::uint8_t kPm4DispatchDirect = 0x15;
inline constexpr std::uint8_t kPm4DispatchIndirect = 0x16;
inline constexpr std::uint8_t kPm4DrawIndirect = 0x24;
inline constexpr std::uint8_t kPm4DrawIndexIndirect = 0x25;
inline constexpr std::uint8_t kPm4IndexBase = 0x26;
inline constexpr std::uint8_t kPm4DrawIndex = 0x27;
inline constexpr std::uint8_t kPm4IndexType = 0x2A;
inline constexpr std::uint8_t kPm4DrawIndirectMulti = 0x2C;
inline constexpr std::uint8_t kPm4DrawIndexAuto = 0x2D;
inline constexpr std::uint8_t kPm4DrawIndexImmd = 0x2E;
inline constexpr std::uint8_t kPm4NumInstances = 0x2F;
inline constexpr std::uint8_t kPm4DrawIndexMultiAuto = 0x30;
inline constexpr std::uint8_t kPm4DrawIndexOffset2 = 0x35;
inline constexpr std::uint8_t kPm4WriteData = 0x37;
inline constexpr std::uint8_t kPm4DrawIndexIndirectMulti = 0x38;
inline constexpr std::uint8_t kPm4WaitRegMem = 0x3C;
inline constexpr std::uint8_t kPm4EventWrite = 0x46;
inline constexpr std::uint8_t kPm4EventWriteEop = 0x47;
inline constexpr std::uint8_t kPm4ReleaseMem = 0x49;
inline constexpr std::uint8_t kPm4DmaData = 0x50;
inline constexpr std::uint8_t kPm4SetShRegIndirect = 0x63;
inline constexpr std::uint8_t kPm4SetUcRegIndirect = 0x64;
inline constexpr std::uint8_t kPm4SetContextReg = 0x69;
inline constexpr std::uint8_t kPm4SetShReg = 0x76;
inline constexpr std::uint8_t kPm4SetUconfigReg = 0x79;
inline constexpr std::uint8_t kPm4SetUconfigRegIndex = 0x7A;
inline constexpr std::uint8_t kPm4SetCxRegIndirect = 0x9F;

// Synthetic context register offsets (relative to 0xA000 base in SET_CONTEXT_REG).
// Placed at 0x0FF0..0x0FF3 (outside real RDNA2 CX window 0x0000..0x03FF) so they
// never alias DB_DEPTH_CONTROL (0x0200), CB_COLOR_CONTROL (0x0202), or DB_SHADER_CONTROL (0x0203).
inline constexpr std::uint16_t kCtxRegClearColorR = 0x0FF0;
inline constexpr std::uint16_t kCtxRegClearColorG = 0x0FF1;
inline constexpr std::uint16_t kCtxRegClearColorB = 0x0FF2;
inline constexpr std::uint16_t kCtxRegClearColorA = 0x0FF3;

// Real RDNA2 / Prospero (gfx1013) CX register offsets (relative to 0xA000).
inline constexpr std::uint16_t kCtxRegDbRenderControl = 0x0000;
inline constexpr std::uint16_t kCtxRegDbCountControl = 0x0001;
inline constexpr std::uint16_t kCtxRegDbHtileDataBase = 0x0005;
inline constexpr std::uint16_t kCtxRegDbDepthSizeXy = 0x0007;
inline constexpr std::uint16_t kCtxRegDbDepthBoundsMin = 0x0008;
inline constexpr std::uint16_t kCtxRegDbDepthBoundsMax = 0x0009;
inline constexpr std::uint16_t kCtxRegDbStencilClear = 0x000A;
inline constexpr std::uint16_t kCtxRegDbDepthClear = 0x000B;
inline constexpr std::uint16_t kCtxRegPaScScreenScissorTl = 0x000C;
inline constexpr std::uint16_t kCtxRegPaScScreenScissorBr = 0x000D;
inline constexpr std::uint16_t kCtxRegDbZInfo = 0x0010;
inline constexpr std::uint16_t kCtxRegDbStencilInfo = 0x0011;
inline constexpr std::uint16_t kCtxRegDbZReadBase = 0x0012;
inline constexpr std::uint16_t kCtxRegDbStencilReadBase = 0x0013;
inline constexpr std::uint16_t kCtxRegDbZWriteBase = 0x0014;
inline constexpr std::uint16_t kCtxRegDbStencilWriteBase = 0x0015;
inline constexpr std::uint16_t kCtxRegDbHtileDataBaseHi = 0x0019;
inline constexpr std::uint16_t kCtxRegDbZWriteBaseHi = 0x001A;
inline constexpr std::uint16_t kCtxRegDbHtileSurface = 0x02AF;
inline constexpr std::uint16_t kCtxRegDbStencilReadBaseHi = 0x001B;
inline constexpr std::uint16_t kCtxRegDbZWriteBaseHi2 = 0x001C;
inline constexpr std::uint16_t kCtxRegDbStencilWriteBaseHi = 0x001D;
inline constexpr std::uint16_t kCtxRegCbTargetMask = 0x008E;
inline constexpr std::uint16_t kCtxRegCbShaderMask = 0x008F;
inline constexpr std::uint16_t kCtxRegDbStencilControl = 0x010B;
inline constexpr std::uint16_t kCtxRegDbStencilRefMask = 0x010C;
inline constexpr std::uint16_t kCtxRegDbStencilRefMaskBf = 0x010D;
inline constexpr std::uint16_t kCtxRegPaClVportXscale = 0x010F;
inline constexpr std::uint16_t kCtxRegPaClVportXoffset = 0x0110;
inline constexpr std::uint16_t kCtxRegPaClVportYscale = 0x0111;
inline constexpr std::uint16_t kCtxRegPaClVportYoffset = 0x0112;
inline constexpr std::uint16_t kCtxRegPaClVportZscale = 0x0113;
inline constexpr std::uint16_t kCtxRegPaClVportZoffset = 0x0114;
inline constexpr std::uint16_t kCtxRegSpiShaderColFormat = 0x01C5;
inline constexpr std::uint16_t kCtxRegCbBlendRed = 0x0105;
inline constexpr std::uint16_t kCtxRegCbBlend0Control = 0x01E0;
inline constexpr std::uint16_t kCtxRegDbDepthControl = 0x0200;
inline constexpr std::uint16_t kCtxRegDbShaderControl = 0x0203;
inline constexpr std::uint16_t kCtxRegCbColorControl = 0x0202;
inline constexpr std::uint16_t kCtxRegPaClClipCntl = 0x0204;
inline constexpr std::uint16_t kCtxRegPaSuScModeCntl = 0x0205;
inline constexpr std::uint16_t kCtxRegGeMaxOutputPerSubgroup = 0x021F;
inline constexpr std::uint16_t kCtxRegVgtGsMaxVertOut = 0x02CF;
inline constexpr std::uint16_t kCtxRegGeNggSubgrpCntl = 0x02D1;
inline constexpr std::uint16_t kCtxRegCbColor0Base = 0x0318;
inline constexpr std::uint16_t kCtxRegCbColor0View = 0x031B;
inline constexpr std::uint16_t kCtxRegCbColor0Info = 0x031C;
inline constexpr std::uint16_t kCtxRegCbColor0Attrib = 0x031D;
inline constexpr std::uint16_t kCtxRegCbColor0DccCtrl = 0x031E;
inline constexpr std::uint16_t kCtxRegCbColor0Attrib2 = 0x031F;  // CB_COLOR0_CMASK on GFX10
inline constexpr std::uint16_t kCtxRegCbColor0ClearWord0 = 0x0323;
inline constexpr std::uint16_t kCtxRegCbColor0ClearWord1 = 0x0324;
inline constexpr std::uint16_t kCtxRegCbColor0DccBase = 0x0325;
inline constexpr std::uint16_t kCtxRegCbColor0BaseExt = 0x0390;
inline constexpr std::uint16_t kCtxRegCbColor0CmaskBaseExt = 0x0398;
inline constexpr std::uint16_t kCtxRegCbColor0DccBaseExt = 0x03A8;
inline constexpr std::uint16_t kCtxRegCbColor0Attrib3 = 0x03B0;

// Real RDNA2 / Prospero (gfx1013) SH register offsets (relative to 0x2C00).
inline constexpr std::uint16_t kShRegSpiShaderPgmLoPs = 0x0008;
inline constexpr std::uint16_t kShRegSpiShaderPgmHiPs = 0x0009;
inline constexpr std::uint16_t kShRegSpiShaderUserDataPs0 = 0x000C;
inline constexpr std::uint16_t kShRegSpiShaderPgmLoVs = 0x0048;
inline constexpr std::uint16_t kShRegSpiShaderPgmHiVs = 0x0049;
inline constexpr std::uint16_t kShRegSpiShaderPgmRsrc1Vs = 0x004A;
inline constexpr std::uint16_t kShRegSpiShaderUserDataVs0 = 0x004C;
inline constexpr std::uint16_t kShRegSpiShaderPgmLoGs = 0x00C8;
inline constexpr std::uint16_t kShRegSpiShaderPgmHiGs = 0x00C9;
inline constexpr std::uint16_t kShRegSpiShaderPgmRsrc1Gs = 0x00CA;
inline constexpr std::uint16_t kShRegSpiShaderPgmRsrc2Gs = 0x00CB;
inline constexpr std::uint16_t kShRegSpiShaderUserDataEs0 = 0x008C;
inline constexpr std::uint16_t kShRegSpiShaderUserDataGs0 = 0x00CC;
inline constexpr std::uint16_t kShRegSpiShaderPgmLoHs = 0x0148;
inline constexpr std::uint16_t kShRegSpiShaderPgmHiHs = 0x0149;
inline constexpr std::uint16_t kShRegComputeNumThreadX = 0x0207;
inline constexpr std::uint16_t kShRegComputeNumThreadY = 0x0208;
inline constexpr std::uint16_t kShRegComputeNumThreadZ = 0x0209;
inline constexpr std::uint16_t kShRegComputePgmLo = 0x020C;
inline constexpr std::uint16_t kShRegComputePgmHi = 0x020D;
inline constexpr std::uint16_t kShRegComputePgmRsrc2 = 0x0213;
inline constexpr std::uint16_t kShRegComputeUserData0 = 0x0240;

// Real RDNA2 / Prospero (gfx1013) UCONFIG register offsets (relative to 0xC000).
inline constexpr std::uint16_t kUcRegVgtPrimitiveType = 0x0242;

// Synthetic shader (SH) register offsets for SPI user-data SGPRs s[0..15].
inline constexpr std::uint16_t kShRegUserDataBase = 0x0020;

struct Pm4PacketView {
  std::uint8_t type = 0;
  std::uint8_t opcode = 0;
  std::span<const std::uint32_t> payload;
};

// iter25 (grokie): MRT1..7 + depth read base + export formats. Raw lo/hi words so the
// address is always base_lo<<8 | (base_hi&0xFF)<<40 (index 0 mirrors CB_COLOR0).
struct Pm4MrtState {
  std::array<std::uint32_t, 8> base_lo{};
  std::array<std::uint32_t, 8> base_hi{};
  std::array<std::uint32_t, 8> info{};
  std::array<std::uint32_t, 8> dims{};   // CB_COLORn_ATTRIB2 @0x3B0+n (MIP0 height[13:0], width[27:14])
  std::array<std::uint32_t, 8> blend{};
  std::array<std::uint32_t, 8> cmask_lo{};
  std::array<std::uint32_t, 8> cmask_hi{};
  std::array<std::uint32_t, 8> dcc_lo{};
  std::array<std::uint32_t, 8> dcc_hi{};
  std::array<std::uint32_t, 8> dcc_ctrl{};
  std::array<std::uint32_t, 8> clear_word0{};
  std::array<std::uint32_t, 8> clear_word1{};
  std::uint32_t spi_col_format = 0;      // SPI_SHADER_COL_FORMAT (4 bits per export slot)
  std::uint32_t cb_shader_mask = 0;      // CB_SHADER_MASK
  std::uint32_t db_z_read_lo = 0;
  std::uint32_t db_z_read_hi = 0;
  std::uint32_t db_z_write_hi2 = 0;      // DB_Z_WRITE_BASE_HI (0x1C)
  std::array<std::uint32_t, 16> ps_input_cntl{};  // iter27: SPI_PS_INPUT_CNTL_0..15 (ctx 0x191..0x1A0)
  std::uint32_t ps_input_set = 0;                 // bit n = SPI_PS_INPUT_CNTL_n written
  std::uint32_t spi_ps_input_ena = 0;             // gemini 33z: SPI_PS_INPUT_ENA (0x286CC / ctx 0x1B3)
  std::uint32_t spi_ps_input_addr = 0;            // gemini 33z: SPI_PS_INPUT_ADDR (0x286D0 / ctx 0x1B4)
  [[nodiscard]] std::uint64_t base(int i) const noexcept {
    return (static_cast<std::uint64_t>(base_lo[i]) << 8U) |
           ((static_cast<std::uint64_t>(base_hi[i]) & 0xFFULL) << 40U);
  }
  [[nodiscard]] std::uint64_t cmask_base(int i) const noexcept {
    return (static_cast<std::uint64_t>(cmask_lo[i]) << 8U) |
           ((static_cast<std::uint64_t>(cmask_hi[i]) & 0xFFULL) << 40U);
  }
  [[nodiscard]] std::uint64_t dcc_base(int i) const noexcept {
    return (static_cast<std::uint64_t>(dcc_lo[i]) << 8U) |
           ((static_cast<std::uint64_t>(dcc_hi[i]) & 0xFFULL) << 40U);
  }
  [[nodiscard]] std::uint64_t z_read_base() const noexcept {
    return (static_cast<std::uint64_t>(db_z_read_lo) << 8U) |
           ((static_cast<std::uint64_t>(db_z_read_hi) & 0xFFULL) << 40U);
  }
};

struct Pm4DrawAction {
  std::array<float, 4> clear_color{0.0f, 0.0f, 0.0f, 1.0f};
  std::array<std::uint32_t, 16> user_data_sgprs{};
  std::array<std::uint32_t, 32> vs_user_data{};
  std::array<std::uint32_t, 32> ps_user_data{};
  std::array<std::uint32_t, 32> gs_user_data{};
  std::uint64_t vs_addr = 0;
  std::uint64_t gs_addr = 0;
  std::uint64_t ps_addr = 0;
  std::uint32_t vs_pgm_rsrc1 = 0;
  std::uint32_t gs_pgm_rsrc1 = 0;
  std::uint32_t gs_pgm_rsrc2 = 0;
  std::uint32_t ge_max_output_per_subgroup = 0;
  std::uint32_t vgt_gs_max_vert_out = 0;
  std::uint32_t ge_ngg_subgrp_cntl = 0;
  std::uint64_t index_addr = 0;
  std::uint32_t index_buffer_size = 0;
  std::uint64_t indirect_addr = 0;
  std::uint32_t draw_count = 1;
  std::uint32_t indirect_stride = 0;
  std::uint64_t cb0_base = 0;
  std::uint32_t cb0_view = 0;
  std::uint32_t cb0_info = 0;
  std::uint32_t cb0_attrib = 0;
  std::uint32_t cb0_attrib2 = 0;
  std::uint32_t cb0_attrib3 = 0;
  std::uint32_t cb_target_mask = 0xFFFFFFFFU;
  std::uint32_t cb0_blend = 0;
  std::uint32_t cb_color_control = 0;
  std::array<float, 4> cb_blend_rgba{0.0f, 0.0f, 0.0f, 0.0f};
  std::uint64_t cb0_cmask_base = 0;
  std::uint64_t cb0_dcc_base = 0;
  std::uint32_t cb0_dcc_ctrl = 0;
  std::uint32_t cb0_clear_word0 = 0;
  std::uint32_t cb0_clear_word1 = 0;
  std::uint64_t db_z_base = 0;
  std::uint32_t db_z_info = 0;
  std::uint64_t db_htile_base = 0;
  std::uint32_t db_htile_surface = 0;
  std::uint64_t db_stencil_base = 0;
  std::uint32_t db_stencil_info = 0;
  std::uint32_t db_stencil_control = 0;
  std::uint32_t db_stencil_refmask = 0;
  std::uint32_t db_stencil_refmask_bf = 0;
  std::uint32_t db_stencil_clear = 0;
  std::uint32_t db_depth_control = 0;
  std::uint32_t db_shader_control = 0;
  std::uint32_t db_render_control = 0;
  std::uint32_t db_count_control = 0;
  std::uint32_t db_depth_size_xy = 0;
  float db_depth_clear = 1.0f;
  float db_depth_bounds_min = 0.0f;
  float db_depth_bounds_max = 1.0f;
  std::uint32_t pa_cl_clip_cntl = 0;
  std::uint32_t pa_su_sc_mode_cntl = 0;
  float vport_xscale = 0.0f;
  float vport_xoffset = 0.0f;
  float vport_yscale = 0.0f;
  float vport_yoffset = 0.0f;
  float vport_zscale = 1.0f;
  float vport_zoffset = 0.0f;
  bool vport_set = false;
  std::uint32_t scissor_tl = 0;
  std::uint32_t scissor_br = 0;
  std::uint32_t vertex_count = 0;
  std::uint32_t instance_count = 1;
  std::uint32_t primitive_type = 4;
  bool indexed = false;
  bool index_32bit = false;
  bool indirect = false;
  bool has_start_inst_reg = false;    // gemini 30g/30h: indirect packet names start_instance SGPR (!=0, !=0x280)
  std::uint16_t base_vtx_loc = 0;     // gemini 30h: SH reg offset (rel 0x2C00) for baseVertex, 0/0x280=none
  std::uint16_t start_inst_loc = 0;   // gemini 30h: SH reg offset (rel 0x2C00) for startInstance, 0/0x280=none
  std::uint16_t draw_index_loc = 0;   // gemini 30h: SH reg offset (rel 0x2C00) for drawIndex (MULTI), 0/0x280=none
  Pm4MrtState mrt{};
};

struct Pm4DispatchAction {
  std::uint64_t cs_addr = 0;
  std::array<std::uint32_t, 16> cs_user_data{};
  std::uint32_t dim_x = 1;
  std::uint32_t dim_y = 1;
  std::uint32_t dim_z = 1;
  std::uint32_t tg_x = 64;
  std::uint32_t tg_y = 1;
  std::uint32_t tg_z = 1;
  std::uint32_t pgm_rsrc2 = 0;
  // iter15 (grokie): DISPATCH_INDIRECT provenance. dims above are the CPU read at PARSE
  // time; the Metal backend re-reads indirect_addr after the GPU producer has finished.
  bool indirect = false;
  std::uint64_t indirect_addr = 0;
  std::uint32_t indirect_header = 0;
  std::uint32_t indirect_payload0 = 0;
  std::uint32_t indirect_payload1 = 0;
  std::uint32_t setbase_header = 0;
  // iter16: guest address of a DISPATCH_DIRECT payload (dims), so the backend can re-read
  // dims that a GPU pass patched into the command buffer after the CPU parsed it.
  std::uint64_t direct_payload_addr = 0;
};

struct Pm4DmaDataAction {
  std::uint64_t src_addr = 0;
  std::uint64_t dst_addr = 0;
  std::uint32_t num_bytes = 0;
  std::uint32_t src_sel = 0;
  std::uint32_t dst_sel = 0;
  std::uint32_t fill_value = 0;
};

struct Pm4LabelWrite {
  std::uint64_t addr = 0;
  std::uint64_t value = 0;
  std::uint8_t width = 4;  // 4 or 8 bytes
  bool is_timestamp = false;
};

struct Pm4WaitRegMem64 {
  std::uint32_t fn = 0;
  std::uint64_t addr = 0;
  std::uint64_t ref = 0;
  std::uint64_t mask = 0;
};

enum class Pm4ActionKind : std::uint8_t {
  Draw = 0,
  Dispatch = 1,
  DmaData = 2,
  LabelWrite = 3,
  WaitRegMem64 = 4,
};

struct Pm4ActionRef {
  Pm4ActionKind kind = Pm4ActionKind::Draw;
  std::size_t index = 0;
};

struct Pm4RegLoHi {
  std::uint32_t lo = 0;
  std::uint32_t hi = 0;
  bool has_lo = false;
  bool has_hi = false;

  [[nodiscard]] std::uint64_t addr256() const noexcept {
    return (static_cast<std::uint64_t>(lo) << 8U) |
           ((static_cast<std::uint64_t>(hi) & 0xFFULL) << 40U);
  }
};

struct Pm4RegisterState {
  std::array<float, 4> current_clear_color{0.0f, 0.0f, 0.0f, 1.0f};
  std::array<std::uint32_t, 16> user_data_sgprs{};
  std::array<std::uint32_t, 32> vs_user_data{};
  std::array<std::uint32_t, 32> ps_user_data{};
  std::array<std::uint32_t, 32> gs_user_data{};
  std::array<std::uint32_t, 16> cs_user_data{};
  Pm4RegLoHi ps{};
  Pm4RegLoHi vs{};
  Pm4RegLoHi gs{};
  Pm4RegLoHi cs{};
  Pm4RegLoHi cb0{};
  Pm4RegLoHi cb0_cmask{};
  Pm4RegLoHi cb0_dcc{};
  Pm4RegLoHi db_z{};
  Pm4RegLoHi db_s{};
  Pm4RegLoHi db_htile{};
  std::uint64_t vs_addr = 0;
  std::uint64_t gs_addr = 0;
  std::uint64_t ps_addr = 0;
  std::uint32_t vs_pgm_rsrc1 = 0;
  std::uint32_t gs_pgm_rsrc1 = 0;
  std::uint32_t gs_pgm_rsrc2 = 0;
  std::uint32_t ge_max_output_per_subgroup = 0;
  std::uint32_t vgt_gs_max_vert_out = 0;
  std::uint32_t ge_ngg_subgrp_cntl = 0;
  std::uint64_t cs_addr = 0;
  std::uint64_t cb0_base = 0;
  std::uint32_t cb0_view = 0;
  std::uint32_t cb0_info = 0;
  std::uint32_t cb0_attrib = 0;
  std::uint32_t cb0_attrib2 = 0;
  std::uint32_t cb0_attrib3 = 0;
  std::uint32_t cb_target_mask = 0xFFFFFFFFU;
  std::uint32_t cb0_blend = 0;
  std::uint32_t cb_color_control = 0;
  std::array<float, 4> cb_blend_rgba{0.0f, 0.0f, 0.0f, 0.0f};
  std::uint64_t cb0_cmask_base = 0;
  std::uint64_t cb0_dcc_base = 0;
  std::uint32_t cb0_dcc_ctrl = 0;
  std::uint32_t cb0_clear_word0 = 0;
  std::uint32_t cb0_clear_word1 = 0;
  std::uint64_t db_z_base = 0;
  std::uint32_t db_z_info = 0;
  std::uint64_t db_htile_base = 0;
  std::uint32_t db_htile_surface = 0;
  std::uint64_t db_stencil_base = 0;
  std::uint32_t db_stencil_info = 0;
  std::uint32_t db_stencil_control = 0;
  std::uint32_t db_stencil_refmask = 0;
  std::uint32_t db_stencil_refmask_bf = 0;
  std::uint32_t db_stencil_clear = 0;
  Pm4MrtState mrt{};
  std::uint32_t db_depth_control = 0;
  std::uint32_t db_shader_control = 0;
  std::uint32_t db_render_control = 0;
  std::uint32_t db_count_control = 0;
  std::uint32_t db_depth_size_xy = 0;
  float db_depth_clear = 1.0f;
  float db_depth_bounds_min = 0.0f;
  float db_depth_bounds_max = 1.0f;
  std::uint32_t pa_cl_clip_cntl = 0;
  std::uint32_t pa_su_sc_mode_cntl = 0;
  float vport_xscale = 0.0f;
  float vport_xoffset = 0.0f;
  float vport_yscale = 0.0f;
  float vport_yoffset = 0.0f;
  float vport_zscale = 1.0f;
  float vport_zoffset = 0.0f;
  bool vport_set = false;
  std::uint32_t scissor_tl = 0;
  std::uint32_t scissor_br = 0;
  std::uint32_t cs_tg_x = 64;
  std::uint32_t cs_tg_y = 1;
  std::uint32_t cs_tg_z = 1;
  std::uint32_t cs_pgm_rsrc2 = 0;
  std::uint32_t current_instances = 1;
  std::uint32_t primitive_type = 4;
  bool index_32bit = false;
  std::uint64_t indirect_base = 0;
  std::uint32_t indirect_setbase_header = 0;
  std::uint64_t index_base = 0;
  std::uint32_t index_buffer_size = 0;
};

struct Pm4CommandList {
  std::array<float, 4> current_clear_color{0.0f, 0.0f, 0.0f, 1.0f};
  std::array<std::uint32_t, 16> user_data_sgprs{};
  std::array<std::uint32_t, 32> vs_user_data{};
  std::array<std::uint32_t, 32> ps_user_data{};
  std::array<std::uint32_t, 32> gs_user_data{};
  std::array<std::uint32_t, 16> cs_user_data{};
  std::uint64_t vs_addr = 0;
  std::uint64_t gs_addr = 0;
  std::uint64_t ps_addr = 0;
  std::uint32_t vs_pgm_rsrc1 = 0;
  std::uint32_t gs_pgm_rsrc1 = 0;
  std::uint32_t gs_pgm_rsrc2 = 0;
  std::uint32_t ge_max_output_per_subgroup = 0;
  std::uint32_t vgt_gs_max_vert_out = 0;
  std::uint32_t ge_ngg_subgrp_cntl = 0;
  std::uint64_t cs_addr = 0;
  std::uint64_t cb0_base = 0;
  std::uint32_t cb0_view = 0;
  std::uint32_t cb0_info = 0;
  std::uint32_t cb0_attrib = 0;
  std::uint32_t cb0_attrib2 = 0;
  std::uint32_t cb0_attrib3 = 0;
  std::uint32_t cb_target_mask = 0xFFFFFFFFU;
  std::uint32_t cb0_blend = 0;
  std::uint32_t cb_color_control = 0;
  std::array<float, 4> cb_blend_rgba{0.0f, 0.0f, 0.0f, 0.0f};
  std::uint64_t cb0_cmask_base = 0;
  std::uint64_t cb0_dcc_base = 0;
  std::uint32_t cb0_dcc_ctrl = 0;
  std::uint32_t cb0_clear_word0 = 0;
  std::uint32_t cb0_clear_word1 = 0;
  std::uint64_t db_z_base = 0;
  std::uint32_t db_z_info = 0;
  std::uint64_t db_htile_base = 0;
  std::uint32_t db_htile_surface = 0;
  std::uint64_t db_stencil_base = 0;
  std::uint32_t db_stencil_info = 0;
  std::uint32_t db_stencil_control = 0;
  std::uint32_t db_stencil_refmask = 0;
  std::uint32_t db_stencil_refmask_bf = 0;
  std::uint32_t db_stencil_clear = 0;
  Pm4MrtState mrt{};
  std::uint32_t db_depth_control = 0;
  std::uint32_t db_shader_control = 0;
  std::uint32_t db_render_control = 0;
  std::uint32_t db_count_control = 0;
  std::uint32_t db_depth_size_xy = 0;
  float db_depth_clear = 1.0f;
  float db_depth_bounds_min = 0.0f;
  float db_depth_bounds_max = 1.0f;
  std::uint32_t pa_cl_clip_cntl = 0;
  std::uint32_t pa_su_sc_mode_cntl = 0;
  float vport_xscale = 0.0f;
  float vport_xoffset = 0.0f;
  float vport_yscale = 0.0f;
  float vport_yoffset = 0.0f;
  float vport_zscale = 1.0f;
  float vport_zoffset = 0.0f;
  bool vport_set = false;
  std::uint32_t scissor_tl = 0;
  std::uint32_t scissor_br = 0;
  std::uint32_t cs_tg_x = 64;
  std::uint32_t cs_tg_y = 1;
  std::uint32_t cs_tg_z = 1;
  std::uint32_t cs_pgm_rsrc2 = 0;
  std::uint32_t primitive_type = 4;
  bool index_32bit = false;
  std::uint64_t indirect_base = 0;
  std::uint32_t indirect_setbase_header = 0;
  std::uint64_t index_base = 0;
  std::uint32_t index_buffer_size = 0;
  std::uint32_t indirect_sh_tables = 0;
  std::uint32_t indirect_cx_tables = 0;
  std::uint32_t mesh_packets = 0;  // gemini 30f: count GFX10.3 mesh draw opcodes (0x4C/0x4D/0x4E)
  std::vector<Pm4DrawAction> draws;
  std::vector<Pm4DispatchAction> dispatches;
  std::vector<Pm4DmaDataAction> dma_copies;
  std::vector<Pm4LabelWrite> label_writes;
  std::vector<Pm4WaitRegMem64> waits_64;
  std::vector<Pm4ActionRef> action_order;

  void reset_actions() noexcept {
    indirect_sh_tables = 0U;
    indirect_cx_tables = 0U;
    mesh_packets = 0U;
    draws.clear();
    dispatches.clear();
    dma_copies.clear();
    label_writes.clear();
    waits_64.clear();
    action_order.clear();
  }
};

/// Encodes a PM4 Type-3 packet header dword.
[[nodiscard]] constexpr std::uint32_t make_pm4_type3_header(std::uint8_t opcode,
                                                            std::uint16_t payload_dwords) noexcept {
  const std::uint32_t count = (payload_dwords > 0) ? static_cast<std::uint32_t>(payload_dwords - 1U) : 0U;
  return (3U << 30U) | ((count & 0x3FFFU) << 16U) | (static_cast<std::uint32_t>(opcode) << 8U);
}

/// Parses raw PM4 Type-3 dwords into packet views without throwing exceptions.
[[nodiscard]] std::expected<std::vector<Pm4PacketView>, Pm4Error>
parse_pm4_stream(std::span<const std::uint32_t> dwords) noexcept;

/// Processes PM4 Type-3 packets into a caller-owned reusable Pm4CommandList (zero per-DCB heap allocs).
[[nodiscard]] std::expected<void, Pm4Error>
process_pm4_stream_into(std::span<const std::uint32_t> dwords,
                        bool deref_indirect_tables,
                        Pm4RegisterState* persistent_state,
                        Pm4CommandList& out) noexcept;

/// Processes PM4 Type-3 packets into register updates and Metal draw/dispatch actions.
[[nodiscard]] std::expected<Pm4CommandList, Pm4Error>
process_pm4_stream(std::span<const std::uint32_t> dwords,
                   bool deref_indirect_tables = false) noexcept;

/// Processes PM4 Type-3 packets while persisting SH/CX register state across command buffers.
[[nodiscard]] std::expected<Pm4CommandList, Pm4Error>
process_pm4_stream(std::span<const std::uint32_t> dwords,
                   bool deref_indirect_tables,
                   Pm4RegisterState* persistent_state) noexcept;

/// gemini 30k: dumps per-opcode counts of unknown/ignored PM4 Type-3 packets seen so far.
void dump_pm4_unknown_opcodes(std::uint32_t flip) noexcept;

}  // namespace ps5::gpu_metal
