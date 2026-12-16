#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace ps5::shader_rdna2 {

enum class ShaderStage : std::uint8_t {
  Vertex,
  Fragment,
  Compute,
  Mesh,
};

enum class Rdna2Error : std::uint8_t {
  EmptyBytecode,
  TruncatedInstruction,
  MissingEndPgm,
  UnsupportedOpcode,
};

enum class Rdna2Opcode : std::uint16_t {
  S_NOP,
  S_ENDPGM,
  S_BRANCH,
  S_CBRANCH,
  S_BARRIER,
  S_WAITCNT,
  S_CLAUSE,
  S_MOV_B32,
  S_MOVK_I32,
  S_ADD_U32,
  S_SUB_U32,
  S_CMP,
  S_LOAD_DWORD,
  V_NOP,
  V_MOV_B32,
  V_CNDMASK_B32,
  V_ADD_F32,
  V_SUB_F32,
  V_SUBREV_F32,
  V_MUL_F32,
  V_MIN_F32,
  V_MAX_F32,
  V_FMAC_F32,
  V_FMAMK_F32,
  V_FMAAK_F32,
  V_FMA_F32,
  V_ADD_NC_U32,
  V_SUB_NC_U32,
  V_AND_B32,
  V_OR_B32,
  V_XOR_B32,
  V_LSHLREV_B32,
  V_LSHRREV_B32,
  V_ASHRREV_I32,
  V_CVT_F32_I32,
  V_CVT_F32_U32,
  V_CVT_I32_F32,
  V_CVT_U32_F32,
  V_RCP_F32,
  V_RSQ_F32,
  V_SQRT_F32,
  V_CMP,
  V_INTERP_P1_F32,
  V_INTERP_P2_F32,
  V_INTERP_MOV_F32,
  DS_OP,
  MUBUF_OP,
  MIMG_OP,
  FLAT_OP,
  EXP,
};

struct DecodedInstruction {
  std::uint32_t byte_offset = 0;
  std::uint8_t word_count = 1;
  Rdna2Opcode opcode = Rdna2Opcode::S_NOP;
  std::uint16_t dst = 0;
  std::uint16_t src0 = 0;
  std::uint16_t src1 = 0;
  std::uint16_t src2 = 0;
  std::uint32_t literal = 0;
  std::uint32_t raw_w0 = 0;
  std::uint32_t raw_w1 = 0;
  std::uint16_t sub_op = 0;
  bool has_literal = false;
  // VINTRP fields
  std::uint8_t interp_attr = 0;
  std::uint8_t interp_chan = 0;
  // EXP fields
  std::uint8_t exp_target = 0;
  std::uint8_t exp_en = 0;
  std::uint8_t exp_vsrc[4] = {0, 0, 0, 0};
  std::string mnemonic;
};

struct DisassembledInstruction {
  std::uint32_t byte_offset = 0;
  std::uint32_t raw_word = 0;
  std::string mnemonic;
};

struct MslResourceBinding {
  std::uint8_t sgpr_base = 0;
  bool is_buffer = false;
  bool is_write = false;
  bool active = false;
  std::uint32_t word_offset = 0;
  bool is_vsharp = true;
  bool is_3d = false;  // gemini 32e (Claude Round 71): MIMG dim==2 (3D texture/image)
  std::uint32_t max_static_smem_dw = 0;  // gemini 33y (Claude Round 212): max (byte_off>>2)+cnt read via SMEM
  bool is_2d_array = false;  // R322 (PS5_TEX2D_ARRAY): MIMG dim==5 (2D array texture/image)
  bool is_atomic = false;    // R323 (PS5_MIMG_ATOMICS): MIMG atomic target (texture*<uint, access::read_write>)
};

inline constexpr int kGuestBufferSlots = 26;
inline constexpr int kGuestTextureSlots = 24;
inline constexpr int kMaxImgExtraSlots = 8;  // R322: default cap 3, expanded to 8 under PS5_IMG_EXTRA_8
inline constexpr int kGuestUavBufferIndex = 3 + kGuestBufferSlots;
inline constexpr int kGuestBufferLengthsIndex = kGuestUavBufferIndex + 1;
// Gemini iter28b: Metal 3 bindless texture argument buffer index for compute shaders that
// dynamically load 8-dword T# descriptors via SMEM with a runtime soffset. Reuses the last
// buffer slot (28) only for bindless shaders so Metal's 0..30 buffer table limit is respected
// and non-bindless shaders keep byte-identical MSL.
inline constexpr int kGuestBindlessTexBufferIndex = 3 + kGuestBufferSlots - 1;
inline constexpr std::uint32_t kMaxBindlessTextures = 16384U;

struct UnhandledOpcodeEntry {
  std::string enc;
  std::uint32_t op = 0;
  std::uint32_t count = 0;
};

struct MslTranslationResult {
  ShaderStage stage = ShaderStage::Compute;
  std::string entry_point;
  std::string msl_source;
  std::int8_t gds_buffer_index = -1;  // R287: PS5_GDS=1 GDS buffer index (-1 = none)
  bool is_wave64 = false;  // grokie iter20: b64 exec ops seen (runs as 2 simdgroups)
  std::string lane_ops_summary;  // gemini 33h (Rounds 124/129): cross-lane / EXEC / DS_APPEND / readlane census
  std::string unhandled_ops_summary;  // gemini 33k (Round 137 Guard 1): unhandled opcodes seen in this shader
  std::vector<UnhandledOpcodeEntry> unhandled_entries;  // gemini r274: full per-opcode unhandled/mistranslated census
  std::uint8_t num_buffers = 0;
  std::uint8_t num_textures = 0;
  std::uint32_t slot_overflows = 0;  // iter28: bindings that fell back to slot 0 (slots full)
  std::array<MslResourceBinding, kGuestBufferSlots> buffers{};
  std::array<MslResourceBinding, kGuestTextureSlots> textures{};
  MslResourceBinding uav0{};
  MslResourceBinding img0{};
  // iter26 / R322: additional distinct storage-image targets (image_store to other T#s).
  // Default cap 3 (g_img1..3); expanded to kMaxImgExtraSlots (8, g_img1..8) under PS5_IMG_EXTRA_8.
  std::array<MslResourceBinding, kMaxImgExtraSlots> img_extra{};
  std::uint8_t num_img_extra = 0;
  std::uint32_t img_extra_overflows = 0;  // R322: distinct write-image bindings that exceeded active cap
  // Gemini iter28b: compute bindless texture table (buffers[bindless_tex_buf_slot] holds the T# array).
  std::int8_t bindless_tex_buf_slot = -1;
  bool has_bindless_tex = false;
  bool has_pos_export = false;
  bool has_exp_prim = false;  // gemini 30v: RDNA2 NGG EXP_PRIM (target 20)
  bool has_mrt0_export = false;
  bool writes_memory = false;  // gemini 30d: shader performs buffer or image store/atomic
  std::uint8_t mrt_export_mask = 0;  // iter25: bit n = shader exports MRTn
  std::uint32_t guest_op_count = 0;  // gemini 33r: decoded RDNA2 instruction count
  std::uint16_t scalarized_vgprs = 0;  // gemini 33r: count of scalarized VGPRs (0 if array kept)
  std::uint16_t scalarized_sgprs = 0;  // gemini 33r: count of scalarized SGPRs (0 if array kept)
  bool vgpr_scalarized = false;  // gemini 33r: true if v[128] replaced with vrN scalars
  bool sgpr_scalarized = false;  // gemini 33r: true if s[108] replaced with srN scalars
  bool has_branches = false;     // gemini 33t (Round 198): shader has SOPP branches
  bool has_back_edge = false;    // gemini 33t (Round 198): shader has backward branch (loop)
  bool dag_unrolled = false;     // gemini 33t (Round 198): forward DAG emitted without switch(pc) loop
  std::uint32_t fma_mix_count = 0;  // gemini r271: count of translated V_FMA_MIX_F32 / MIXLO / MIXHI ops
  std::uint32_t fma_mix_inline_f16_count = 0;  // gemini r272: count of inline float constants in f16 V_FMA_MIX slots
  std::uint32_t translated_dwords = 0;  // gemini r275: guest dwords scanned/translated
  bool reached_endpgm = false;          // gemini r275: true if S_ENDPGM/SAVED/ORDERED reached
  std::uint32_t branch_oob_count = 0;   // gemini r275: SOPP branch targets falling outside words window
  // R318 (PS5_CFG_SLOAD_FIX): CFG-aware descriptor provenance fixes & join-point conflicts.
  struct CfgConflictCandidate {
    std::uint32_t def_word_offset = 0;   // 0 if entry user-data; else defining instruction word_offset
    std::uint32_t snap_word_offset = 0;  // 0 if entry user-data; else PC right after defining op
    std::uint8_t sgpr_base = 0;
    bool is_entry = false;
  };
  struct CfgConflictSite {
    std::uint32_t use_word_offset = 0;   // word_offset of the SMEM/MUBUF/MIMG consumer
    std::uint8_t slot_kind = 0;          // 0=buffers[slot_idx], 1=textures[slot_idx], 2=uav0, 3=img0, 4=img_extra[slot_idx]
    std::uint8_t slot_idx = 0;
    std::uint8_t sgpr_base = 0;
    bool is_buffer = false;
    bool is_vsharp = true;
    bool is_write = false;
    std::vector<CfgConflictCandidate> candidates;
  };
  std::vector<CfgConflictSite> cfg_conflicts;
  std::uint32_t cfg_definite_fixes = 0;
};

/// Decodes RDNA 2 (gfx1013) 32/64-bit instructions without throwing exceptions.
[[nodiscard]] std::expected<std::vector<DecodedInstruction>, Rdna2Error>
decode_gfx1013(std::span<const std::uint32_t> words) noexcept;

/// Disassembles RDNA 2 (gfx1013) instruction words into human-readable mnemonics.
[[nodiscard]] std::expected<std::vector<DisassembledInstruction>, Rdna2Error>
disassemble_gfx1013(std::span<const std::uint32_t> words) noexcept;

/// Translates RDNA 2 (gfx1013) bytecode into compilable Metal Shading Language (MSL).
[[nodiscard]] std::expected<MslTranslationResult, Rdna2Error>
compile_gfx1013_to_msl(std::span<const std::uint32_t> words, ShaderStage stage) noexcept;

/// Scans live guest RDNA 2 (gfx1013) bytecode up to S_ENDPGM and translates it to compilable MSL.
[[nodiscard]] std::expected<MslTranslationResult, Rdna2Error>
compile_gfx1013_guest_shader(std::span<const std::uint32_t> words, ShaderStage stage,
                             std::uint64_t shader_addr = 0ULL) noexcept;

/// iter25 (grokie): pixel-shader color output description (multiple render targets).
/// col_format = SPI_SHADER_COL_FORMAT (4 bits per slot: 0 ZERO, 1 32_R, 2 32_GR, 3 32_AR,
/// 4 FP16_ABGR, 5 UNORM16_ABGR, 6 SNORM16_ABGR, 7 UINT16_ABGR, 8 SINT16_ABGR, 9 32_ABGR).
/// kind[n] = MSL output type for [[color(n)]]: 0 float4, 1 uint4, 2 int4 (from CB_COLORn_INFO.NUMBER_TYPE).
/// GFX10 has MRT holes: export target MRTn writes color slot n.
struct FragmentOutputDesc {
  std::uint32_t col_format = 0;
  std::array<std::uint8_t, 8> kind{};
  bool debug_capture = false;
  bool cfg_probe = false;  // gemini 33s (Claude Round 196): CFG iter & SIMD divergence probe at buffer(1)
  bool depth_probe = false;  // gemini 33x (Claude Round 208): sparse 64-tile EXP_MRTZ depth record at buffer(1)
  std::uint8_t conservative_z = 0;  // gemini 33x (Claude Round 208): 0=any, 1=less, 2=greater
  bool has_depth_attachment = false;  // gemini 30c.1: gate [[depth(any)]] on bound depth attachment
  // iter27: SPI_PS_INPUT_CNTL_0..15 (OFFSET[5:0] = VS param index, 0x20 = use DEFAULT_VAL[9:8],
  // FLAT_SHADE[10]); bit n of ps_input_set = register n was written. Unset inputs map 1:1.
  std::array<std::uint32_t, 16> ps_input_cntl{};
  std::uint32_t ps_input_set = 0;
  std::uint32_t ps_input_ena = 0;   // gemini 33z: SPI_PS_INPUT_ENA (0x286CC)
  std::uint32_t ps_input_addr = 0;  // gemini 33z: SPI_PS_INPUT_ADDR (0x286D0)
};
[[nodiscard]] std::expected<MslTranslationResult, Rdna2Error>
compile_gfx1013_guest_shader(std::span<const std::uint32_t> words, ShaderStage stage,
                             const FragmentOutputDesc* frag,
                             std::uint64_t shader_addr = 0ULL, unsigned trace334 = 0) noexcept;

/// Emits the MSL expression for an MRT export of slot format `fmt` (see FragmentOutputDesc), output
/// kind `kind`, enable mask `en`, compressed flag and the four source VGPR indices. Exposed for tests.
[[nodiscard]] std::string emit_mrt_export_expr(std::uint32_t fmt, std::uint8_t kind, std::uint32_t en,
                                               bool compr, const std::uint32_t vsrc[4]);

}  // namespace ps5::shader_rdna2
