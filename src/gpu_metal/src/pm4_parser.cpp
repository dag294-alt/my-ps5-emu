#include "ps5/gpu_metal/pm4.hpp"

#include <atomic>
#include <mutex>
#include <set>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

namespace ps5::gpu_metal {

std::atomic<std::uint32_t> g_pm4_flip_now{0U};

namespace {
struct Pm4CondCensus {
  std::atomic<std::uint64_t> pred_pkts{0};
  std::atomic<std::uint64_t> cond_exec{0};
  std::atomic<std::uint64_t> set_pred{0};
  std::atomic<std::uint64_t> pred_exec{0};
  std::atomic<std::uint64_t> cond_write{0};
  std::atomic<std::uint64_t> ib_pkts{0};
  std::atomic<std::uint64_t> op93_pkts{0};
  std::atomic<std::uint64_t> cs404200_pm4_total{0};
  std::atomic<std::uint64_t> cs404200_pm4_zero{0};
  std::atomic<std::uint32_t> op93_logs{0};
  std::atomic<std::uint32_t> pred_logs{0};
  std::atomic<std::uint32_t> dumped_mask{0};
};
Pm4CondCensus& pm4_cond_census() noexcept {
  static Pm4CondCensus s;
  return s;
}
bool pm4_cond_census_on() noexcept {
  static const bool on = (std::getenv("PS5_PM4_COND_CENSUS") != nullptr && std::atoi(std::getenv("PS5_PM4_COND_CENSUS")) != 0);
  return on;
}
void dump_pm4_cond_census(const char* tag, std::uint32_t f) noexcept {
  auto& c = pm4_cond_census();
  std::fprintf(stderr, "[pm4-cond-census %s] f%u pred_pkts=%llu cond_exec=%llu set_pred=%llu pred_exec=%llu cond_write=%llu ib=%llu op93=%llu cs404200_pm4=%llu(zero=%llu)\n",
               tag, f,
               static_cast<unsigned long long>(c.pred_pkts.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(c.cond_exec.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(c.set_pred.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(c.pred_exec.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(c.cond_write.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(c.ib_pkts.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(c.op93_pkts.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(c.cs404200_pm4_total.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(c.cs404200_pm4_zero.load(std::memory_order_relaxed)));
}
}  // namespace
namespace {

float bits_to_float(std::uint32_t bits) noexcept {
  float value = 0.0f;
  std::memcpy(&value, &bits, sizeof(float));
  return value;
}

bool safe_read_pm4(std::uint64_t addr, void* dst, std::size_t size) noexcept {
  if (addr < 0x10000ULL || dst == nullptr || size == 0U) {
    return false;
  }
#ifdef __APPLE__
  mach_vm_size_t out_size = 0;
  const kern_return_t kr = mach_vm_read_overwrite(
      mach_task_self(),
      static_cast<mach_vm_address_t>(addr),
      static_cast<mach_vm_size_t>(size),
      reinterpret_cast<mach_vm_address_t>(dst),
      &out_size);
  return (kr == KERN_SUCCESS && out_size == static_cast<mach_vm_size_t>(size));
#else
  std::memcpy(dst, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(addr)), size);
  return true;
#endif
}

std::array<std::atomic<std::uint64_t>, 256> g_pm4_unknown_op_counts{};
// R288 (logging only, default OFF): PS5_PM4_IGNORED_LOG=1 logs each ignored/unsupported PM4 opcode or sub-mode once
// per kind, and every packet (cap 200) whose payload holds a 64-bit address inside t0 0x71cb340000 + 256 KB.
static void r288_pm4_ignored(const char* kind, std::uint32_t sub, std::span<const std::uint32_t> payload) noexcept {
  static const bool on = [] { const char* e = std::getenv("PS5_PM4_IGNORED_LOG"); return e != nullptr && e[0] == '1'; }();
  if (!on) return;
  bool t0 = false;
  for (std::size_t i = 0; i + 1U < payload.size(); ++i) {
    const std::uint64_t a = static_cast<std::uint64_t>(payload[i] & ~3U) | (static_cast<std::uint64_t>(payload[i + 1U] & 0xFFFFU) << 32U);
    if (a >= 0x71cb340000ULL && a < 0x71cb380000ULL) { t0 = true; break; }
  }
  static std::mutex mu; static std::set<std::string> seen; static std::uint32_t t0_lines = 0U;
  std::lock_guard<std::mutex> lk(mu);
  const std::string key = std::string(kind) + ":" + std::to_string(sub);
  const bool first = seen.insert(key).second;
  if (!first && !(t0 && t0_lines < 200U)) return;
  if (t0) ++t0_lines;
  std::fprintf(stderr, "[r288-pm4-ignored] kind=%s sub=%#x payload_dw=%zu p0=%#010x p1=%#010x p2=%#010x%s%s\n", kind, sub,
               payload.size(), payload.size() > 0U ? payload[0] : 0U, payload.size() > 1U ? payload[1] : 0U,
               payload.size() > 2U ? payload[2] : 0U, first ? " FIRST" : "", t0 ? " T0HIT" : "");
}

struct Pm4RegPair {
  std::uint32_t offset;
  std::uint32_t value;
};

struct ParserRegState {
  Pm4RegLoHi ps;
  Pm4RegLoHi vs;
  Pm4RegLoHi gs;
  Pm4RegLoHi cs;
  Pm4RegLoHi cb0;
  Pm4RegLoHi cb0_cmask;
  Pm4RegLoHi cb0_dcc;
  Pm4RegLoHi db_z;
  Pm4RegLoHi db_s;
  Pm4RegLoHi db_htile;
};

// iter29: PS5_TRACE_PSIN=1 logs SPI_PS_INPUT_CNTL_* writes with the packet kind that wrote them
// (the UI uber-PS saw cntl1=0xff7fffff -> DEFAULT_VAL (1,1,1,1) -> mode attr = 1.0f).
thread_local const char* g_cx_src = "?";
thread_local std::uint32_t g_cx_aux = 0U;
void apply_cx_reg(Pm4CommandList& list, ParserRegState& st, std::uint16_t reg,
                  std::uint32_t val) noexcept {
  if (reg >= 0x191U && reg < 0x191U + 16U) {
    static const bool kTr = std::getenv("PS5_TRACE_PSIN") != nullptr;
    static std::atomic<std::uint32_t> n{0U};
    if (kTr && (val > 0xFFFFFU || (val & 0x20U) != 0U) && n.fetch_add(1U) < 400U) {
      std::fprintf(stderr, "[psin] cntl%u=%#x src=%s aux=%#x\n", static_cast<unsigned>(reg - 0x191U), val, g_cx_src, g_cx_aux);
    }
  }
  // iter25: MRT0..7 / export format / depth read base capture (in addition to the cb0 fields below).
  if (reg >= kCtxRegCbColor0Base && reg < kCtxRegCbColor0Base + 8U * 15U) {
    const unsigned rel = reg - kCtxRegCbColor0Base;
    const unsigned i = rel / 15U;
    const unsigned f = rel % 15U;
    if (f == 0U) list.mrt.base_lo[i] = val;
    else if (f == 4U) list.mrt.info[i] = val;
    else if (f == 6U) list.mrt.dcc_ctrl[i] = val;
    else if (f == 7U) list.mrt.cmask_lo[i] = val;
    else if (f == 11U) list.mrt.clear_word0[i] = val;
    else if (f == 12U) list.mrt.clear_word1[i] = val;
    else if (f == 13U) list.mrt.dcc_lo[i] = val;
  } else if (reg >= kCtxRegCbColor0BaseExt && reg < kCtxRegCbColor0BaseExt + 8U) {
    list.mrt.base_hi[reg - kCtxRegCbColor0BaseExt] = val;
  } else if (reg >= kCtxRegCbColor0CmaskBaseExt && reg < kCtxRegCbColor0CmaskBaseExt + 8U) {
    list.mrt.cmask_hi[reg - kCtxRegCbColor0CmaskBaseExt] = val;
  } else if (reg >= kCtxRegCbColor0DccBaseExt && reg < kCtxRegCbColor0DccBaseExt + 8U) {
    list.mrt.dcc_hi[reg - kCtxRegCbColor0DccBaseExt] = val;
  } else if (reg >= kCtxRegCbColor0Attrib3 && reg < kCtxRegCbColor0Attrib3 + 8U) {
    list.mrt.dims[reg - kCtxRegCbColor0Attrib3] = val;
  } else if (reg >= kCtxRegCbBlend0Control && reg < kCtxRegCbBlend0Control + 8U) {
    list.mrt.blend[reg - kCtxRegCbBlend0Control] = val;
  } else if (reg >= 0x191U && reg < 0x191U + 16U) {  // iter27: SPI_PS_INPUT_CNTL_0..15
    list.mrt.ps_input_cntl[reg - 0x191U] = val;
    list.mrt.ps_input_set |= (1U << (reg - 0x191U));
  } else if (reg == 0x1B3U) {  // gemini 33z: SPI_PS_INPUT_ENA (0x286CC)
    list.mrt.spi_ps_input_ena = val;
  } else if (reg == 0x1B4U) {  // gemini 33z: SPI_PS_INPUT_ADDR (0x286D0)
    list.mrt.spi_ps_input_addr = val;
  } else if (reg == kCtxRegSpiShaderColFormat) {
    list.mrt.spi_col_format = val;
  } else if (reg == kCtxRegCbShaderMask) {
    list.mrt.cb_shader_mask = val;
  } else if (reg == kCtxRegDbZReadBase) {
    list.mrt.db_z_read_lo = val;
  } else if (reg == kCtxRegDbZWriteBaseHi) {
    list.mrt.db_z_read_hi = val;  // 0x1A = DB_Z_READ_BASE_HI on GFX10
  } else if (reg == kCtxRegDbZWriteBaseHi2) {
    list.mrt.db_z_write_hi2 = val;
  }
  if (reg >= kCtxRegClearColorR && reg <= kCtxRegClearColorA) {
    list.current_clear_color[reg - kCtxRegClearColorR] = bits_to_float(val);
  } else if (reg >= kCtxRegCbBlendRed && reg < kCtxRegCbBlendRed + 4U) {
    list.cb_blend_rgba[reg - kCtxRegCbBlendRed] = bits_to_float(val);
  } else if (reg == kCtxRegCbColorControl) {
    list.cb_color_control = val;
  } else if (reg == kCtxRegCbColor0Base) {
    st.cb0.lo = val;
    st.cb0.has_lo = true;
    list.cb0_base = st.cb0.addr256();
  } else if (reg == kCtxRegCbColor0BaseExt) {
    st.cb0.hi = val;
    st.cb0.has_hi = true;
    list.cb0_base = st.cb0.addr256();
  } else if (reg == kCtxRegCbColor0View) {
    list.cb0_view = val;
  } else if (reg == kCtxRegCbColor0Info) {
    list.cb0_info = val;
  } else if (reg == kCtxRegCbColor0Attrib) {
    list.cb0_attrib = val;
  } else if (reg == kCtxRegCbColor0DccCtrl) {
    list.cb0_dcc_ctrl = val;
  } else if (reg == kCtxRegCbColor0Attrib2) {
    list.cb0_attrib2 = val;
    st.cb0_cmask.lo = val;
    st.cb0_cmask.has_lo = true;
    list.cb0_cmask_base = st.cb0_cmask.addr256();
  } else if (reg == kCtxRegCbColor0CmaskBaseExt) {
    st.cb0_cmask.hi = val;
    st.cb0_cmask.has_hi = true;
    list.cb0_cmask_base = st.cb0_cmask.addr256();
  } else if (reg == kCtxRegCbColor0ClearWord0) {
    list.cb0_clear_word0 = val;
  } else if (reg == kCtxRegCbColor0ClearWord1) {
    list.cb0_clear_word1 = val;
  } else if (reg == kCtxRegCbColor0DccBase) {
    st.cb0_dcc.lo = val;
    st.cb0_dcc.has_lo = true;
    list.cb0_dcc_base = st.cb0_dcc.addr256();
  } else if (reg == kCtxRegCbColor0DccBaseExt) {
    st.cb0_dcc.hi = val;
    st.cb0_dcc.has_hi = true;
    list.cb0_dcc_base = st.cb0_dcc.addr256();
  } else if (reg == kCtxRegCbColor0Attrib3) {
    list.cb0_attrib3 = val;
  } else if (reg == kCtxRegCbTargetMask) {
    list.cb_target_mask = val;
  } else if (reg == kCtxRegCbBlend0Control) {
    list.cb0_blend = val;
  } else if (reg == kCtxRegDbRenderControl) {
    list.db_render_control = val;
  } else if (reg == kCtxRegDbCountControl) {
    list.db_count_control = val;
  } else if (reg == kCtxRegDbDepthSizeXy) {
    list.db_depth_size_xy = val;
  } else if (reg == kCtxRegGeMaxOutputPerSubgroup) {
    list.ge_max_output_per_subgroup = val;
  } else if (reg == kCtxRegVgtGsMaxVertOut) {
    list.vgt_gs_max_vert_out = val;
  } else if (reg == kCtxRegGeNggSubgrpCntl) {
    list.ge_ngg_subgrp_cntl = val;
  } else if (reg == kCtxRegDbStencilClear) {
    static std::atomic<std::uint32_t> s_sclr_log_seq{0U};
    const std::uint32_t seq = s_sclr_log_seq.fetch_add(1U, std::memory_order_relaxed);
    if (seq < 512U) {
      std::fprintf(stderr,
                   "[stencil-clear-log] seq=%u s_base=%#llx old=%#x new=%#x src=%s aux=%#x\n",
                   seq, static_cast<unsigned long long>(list.db_stencil_base),
                   list.db_stencil_clear, val, g_cx_src, g_cx_aux);
    }
    list.db_stencil_clear = val;
  } else if (reg == kCtxRegDbDepthBoundsMin) {
    list.db_depth_bounds_min = bits_to_float(val);
  } else if (reg == kCtxRegDbDepthBoundsMax) {
    list.db_depth_bounds_max = bits_to_float(val);
  } else if (reg == kCtxRegDbDepthClear) {
    list.db_depth_clear = bits_to_float(val);
  } else if (reg == kCtxRegDbZInfo) {
    list.db_z_info = val;
  } else if (reg == kCtxRegDbStencilInfo) {
    list.db_stencil_info = val;
  } else if (reg == kCtxRegDbHtileDataBase) {
    st.db_htile.lo = val;
    st.db_htile.has_lo = true;
    list.db_htile_base = st.db_htile.addr256();
  } else if (reg == kCtxRegDbHtileDataBaseHi) {
    st.db_htile.hi = val;
    st.db_htile.has_hi = true;
    list.db_htile_base = st.db_htile.addr256();
  } else if (reg == kCtxRegDbHtileSurface) {
    list.db_htile_surface = val;
  } else if (reg == kCtxRegDbZWriteBase) {
    st.db_z.lo = val;
    st.db_z.has_lo = true;
    list.db_z_base = st.db_z.addr256();
  } else if (reg == kCtxRegDbZWriteBaseHi) {
    st.db_z.hi = val;
    st.db_z.has_hi = true;
    list.db_z_base = st.db_z.addr256();
  } else if (reg == kCtxRegDbStencilReadBase || reg == kCtxRegDbStencilWriteBase) {
    st.db_s.lo = val;
    st.db_s.has_lo = true;
    list.db_stencil_base = st.db_s.addr256();
  } else if (reg == kCtxRegDbStencilReadBaseHi || reg == kCtxRegDbStencilWriteBaseHi) {
    st.db_s.hi = val;
    st.db_s.has_hi = true;
    list.db_stencil_base = st.db_s.addr256();
  } else if (reg == kCtxRegDbStencilControl) {
    list.db_stencil_control = val;
  } else if (reg == kCtxRegDbStencilRefMask) {
    list.db_stencil_refmask = val;
  } else if (reg == kCtxRegDbStencilRefMaskBf) {
    list.db_stencil_refmask_bf = val;
  } else if (reg == kCtxRegDbDepthControl) {
    list.db_depth_control = val;
  } else if (reg == kCtxRegDbShaderControl) {
    list.db_shader_control = val;
  } else if (reg == kCtxRegPaClClipCntl) {
    list.pa_cl_clip_cntl = val;
  } else if (reg == kCtxRegPaSuScModeCntl) {
    list.pa_su_sc_mode_cntl = val;
  } else if (reg == kCtxRegPaClVportXscale) {
    list.vport_xscale = bits_to_float(val);
    list.vport_set = true;
  } else if (reg == kCtxRegPaClVportXoffset) {
    list.vport_xoffset = bits_to_float(val);
    list.vport_set = true;
  } else if (reg == kCtxRegPaClVportYscale) {
    list.vport_yscale = bits_to_float(val);
    list.vport_set = true;
  } else if (reg == kCtxRegPaClVportYoffset) {
    list.vport_yoffset = bits_to_float(val);
    list.vport_set = true;
  } else if (reg == kCtxRegPaClVportZscale) {
    list.vport_zscale = bits_to_float(val);
  } else if (reg == kCtxRegPaClVportZoffset) {
    list.vport_zoffset = bits_to_float(val);
  } else if (reg == kCtxRegPaScScreenScissorTl) {
    list.scissor_tl = val;
  } else if (reg == kCtxRegPaScScreenScissorBr) {
    list.scissor_br = val;
  }
}

void apply_sh_reg(Pm4CommandList& list, ParserRegState& st, std::uint16_t reg,
                  std::uint32_t val) noexcept {
  if (reg == kShRegSpiShaderPgmLoPs) {
    st.ps.lo = val;
    st.ps.has_lo = true;
    list.ps_addr = st.ps.addr256();
  } else if (reg == kShRegSpiShaderPgmHiPs) {
    st.ps.hi = val;
    st.ps.has_hi = true;
    list.ps_addr = st.ps.addr256();
  } else if (reg == kShRegSpiShaderPgmLoVs) {
    st.vs.lo = val;
    st.vs.has_lo = true;
    list.vs_addr = st.vs.addr256();
  } else if (reg == kShRegSpiShaderPgmHiVs) {
    st.vs.hi = val;
    st.vs.has_hi = true;
    list.vs_addr = st.vs.addr256();
  } else if (reg == kShRegSpiShaderPgmRsrc1Vs) {
    list.vs_pgm_rsrc1 = val;
  } else if (reg == kShRegSpiShaderPgmLoGs) {
    st.gs.lo = val;
    st.gs.has_lo = true;
    list.gs_addr = st.gs.addr256();
  } else if (reg == kShRegSpiShaderPgmHiGs) {
    st.gs.hi = val;
    st.gs.has_hi = true;
    list.gs_addr = st.gs.addr256();
  } else if (reg == kShRegSpiShaderPgmRsrc1Gs) {
    list.gs_pgm_rsrc1 = val;
  } else if (reg == kShRegSpiShaderPgmRsrc2Gs) {
    list.gs_pgm_rsrc2 = val;
  } else if (reg == kShRegComputeNumThreadX) {
    list.cs_tg_x = (val & 0xFFFFU) ? (val & 0xFFFFU) : 1U;
  } else if (reg == kShRegComputeNumThreadY) {
    list.cs_tg_y = (val & 0xFFFFU) ? (val & 0xFFFFU) : 1U;
  } else if (reg == kShRegComputeNumThreadZ) {
    list.cs_tg_z = (val & 0xFFFFU) ? (val & 0xFFFFU) : 1U;
  } else if (reg == kShRegComputePgmLo) {
    st.cs.lo = val;
    st.cs.has_lo = true;
    list.cs_addr = st.cs.addr256();
  } else if (reg == kShRegComputePgmHi) {
    st.cs.hi = val;
    st.cs.has_hi = true;
    list.cs_addr = st.cs.addr256();
  } else if (reg == kShRegComputePgmRsrc2) {
    list.cs_pgm_rsrc2 = val;
  } else if (reg >= kShRegSpiShaderUserDataPs0 && reg < kShRegSpiShaderUserDataPs0 + 32U) {
    list.ps_user_data[reg - kShRegSpiShaderUserDataPs0] = val;
    if (reg >= kShRegUserDataBase && reg < kShRegUserDataBase + 16U) {
      list.user_data_sgprs[reg - kShRegUserDataBase] = val;
    }
  } else if (reg >= kShRegSpiShaderUserDataVs0 && reg < kShRegSpiShaderUserDataVs0 + 32U) {
    list.vs_user_data[reg - kShRegSpiShaderUserDataVs0] = val;
  } else if (reg >= kShRegSpiShaderUserDataEs0 && reg < kShRegSpiShaderUserDataEs0 + 32U) {
    list.gs_user_data[reg - kShRegSpiShaderUserDataEs0] = val;
  } else if (reg >= kShRegSpiShaderUserDataGs0 && reg < kShRegSpiShaderUserDataGs0 + 32U) {
    list.gs_user_data[reg - kShRegSpiShaderUserDataGs0] = val;
  } else if (reg >= kShRegComputeUserData0 && reg < kShRegComputeUserData0 + 16U) {
    list.cs_user_data[reg - kShRegComputeUserData0] = val;
  } else if (reg >= kShRegUserDataBase && reg < kShRegUserDataBase + 16U) {
    list.user_data_sgprs[reg - kShRegUserDataBase] = val;
  }
}

void apply_uc_reg(Pm4CommandList& list, std::uint16_t reg, std::uint32_t val) noexcept {
  if (reg == kUcRegVgtPrimitiveType) {
    list.primitive_type = val & 0x3FU;
  } else if (reg == 0x0243U) {
    list.index_32bit = (val & 0x3U) == 1U;
  }
}

}  // namespace

std::expected<std::vector<Pm4PacketView>, Pm4Error>
parse_pm4_stream_impl(std::span<const std::uint32_t> dwords, bool lenient) noexcept {
  if (dwords.empty()) {
    return std::unexpected(Pm4Error::EmptyStream);
  }

  static const bool trace_pm4 = std::getenv("PS5_TRACE_PM4") != nullptr;
  static std::atomic<std::uint32_t> trace_type2_logs{0};
  static std::atomic<std::uint32_t> trace_other_logs{0};
  static std::atomic<std::uint32_t> trace_trunc_logs{0};

  std::vector<Pm4PacketView> packets;
  std::size_t cursor = 0;
  std::size_t prev_cursor = 0;
  std::uint32_t prev_header = 0U;
  while (cursor < dwords.size()) {
    const std::uint32_t header = dwords[cursor];
    if (header == 0U) {
      ++cursor;
      continue;
    }
    if (header == 0xFFFF1000U) {
      packets.push_back(Pm4PacketView{
          .type = 3U,
          .opcode = kPm4Nop,
          .payload = {},
      });
      prev_cursor = cursor;
      prev_header = header;
      ++cursor;
      continue;
    }
    const std::uint8_t type = static_cast<std::uint8_t>((header >> 30U) & 0x3U);
    if (type == 2U) {
      // Standard AMD PM4 Type-2 single-dword filler/NOP packet.
      if (trace_pm4 && trace_type2_logs.fetch_add(1U, std::memory_order_relaxed) < 16U) {
        std::fprintf(stderr,
                     "[pm4] type2 nop at dw=%zu header=%#010x prev_dw=%zu prev_hdr=%#010x stream_dwords=%zu\n",
                     cursor, header, prev_cursor, prev_header, dwords.size());
      }
      prev_cursor = cursor;
      prev_header = header;
      ++cursor;
      continue;
    }
    if (type != 3U) {
      if (trace_pm4 && trace_other_logs.fetch_add(1U, std::memory_order_relaxed) < 32U) {
        std::fprintf(stderr,
                     "[pm4] non-type3 (type=%u lenient=%d) at dw=%zu header=%#010x prev_dw=%zu prev_hdr=%#010x stream_dwords=%zu\n",
                     static_cast<unsigned>(type), lenient ? 1 : 0,
                     cursor, header, prev_cursor, prev_header, dwords.size());
      }
      if (lenient) {
        ++cursor;
        continue;
      }
      return std::unexpected(Pm4Error::UnsupportedPacketType);
    }

    const std::size_t payload_dwords = static_cast<std::size_t>(((header >> 16U) & 0x3FFFU) + 1U);
    const std::uint8_t opcode = static_cast<std::uint8_t>((header >> 8U) & 0xFFU);

    if (cursor + 1U + payload_dwords > dwords.size()) {
      if (trace_pm4 && trace_trunc_logs.fetch_add(1U, std::memory_order_relaxed) < 16U) {
        std::fprintf(stderr,
                     "[pm4] truncated (lenient=%d) at dw=%zu header=%#010x claims=%zu prev_dw=%zu prev_hdr=%#010x stream_dwords=%zu\n",
                     lenient ? 1 : 0, cursor, header, payload_dwords, prev_cursor, prev_header, dwords.size());
      }
      if (lenient) {
        break;
      }
      return std::unexpected(Pm4Error::TruncatedPacket);
    }

    packets.push_back(Pm4PacketView{
        .type = type,
        .opcode = opcode,
        .payload = dwords.subspan(cursor + 1U, payload_dwords),
    });
    prev_cursor = cursor;
    prev_header = header;
    cursor += 1U + payload_dwords;
  }

  return packets;
}

std::expected<std::vector<Pm4PacketView>, Pm4Error>
parse_pm4_stream(std::span<const std::uint32_t> dwords) noexcept {
  return parse_pm4_stream_impl(dwords, false);
}

std::expected<Pm4CommandList, Pm4Error>
process_pm4_stream(std::span<const std::uint32_t> dwords,
                   bool deref_indirect_tables) noexcept {
  return process_pm4_stream(dwords, deref_indirect_tables, nullptr);
}

std::expected<void, Pm4Error>
process_pm4_stream_into(std::span<const std::uint32_t> dwords,
                        bool deref_indirect_tables,
                        Pm4RegisterState* persistent_state,
                        Pm4CommandList& list) noexcept {
  if (dwords.empty()) {
    return std::unexpected(Pm4Error::EmptyStream);
  }

  static const bool trace_pm4 = std::getenv("PS5_TRACE_PM4") != nullptr;
  static std::atomic<std::uint32_t> trace_type2_logs{0};
  static std::atomic<std::uint32_t> trace_other_logs{0};
  static std::atomic<std::uint32_t> trace_trunc_logs{0};

  list.reset_actions();
  ParserRegState reg_state{};
  std::uint32_t current_instances = 1U;
  if (persistent_state != nullptr) {
    list.current_clear_color = persistent_state->current_clear_color;
    list.user_data_sgprs = persistent_state->user_data_sgprs;
    list.vs_user_data = persistent_state->vs_user_data;
    list.ps_user_data = persistent_state->ps_user_data;
    list.gs_user_data = persistent_state->gs_user_data;
    list.cs_user_data = persistent_state->cs_user_data;
    list.vs_addr = persistent_state->vs_addr;
    list.gs_addr = persistent_state->gs_addr;
    list.ps_addr = persistent_state->ps_addr;
    list.vs_pgm_rsrc1 = persistent_state->vs_pgm_rsrc1;
    list.gs_pgm_rsrc1 = persistent_state->gs_pgm_rsrc1;
    list.gs_pgm_rsrc2 = persistent_state->gs_pgm_rsrc2;
    list.ge_max_output_per_subgroup = persistent_state->ge_max_output_per_subgroup;
    list.vgt_gs_max_vert_out = persistent_state->vgt_gs_max_vert_out;
    list.ge_ngg_subgrp_cntl = persistent_state->ge_ngg_subgrp_cntl;
    list.cs_addr = persistent_state->cs_addr;
    list.cb0_base = persistent_state->cb0_base;
    list.cb0_view = persistent_state->cb0_view;
    list.cb0_info = persistent_state->cb0_info;
    list.cb0_attrib = persistent_state->cb0_attrib;
    list.cb0_attrib2 = persistent_state->cb0_attrib2;
    list.cb0_attrib3 = persistent_state->cb0_attrib3;
    list.cb_target_mask = persistent_state->cb_target_mask;
    list.cb0_blend = persistent_state->cb0_blend;
    list.cb_color_control = persistent_state->cb_color_control;
    list.cb_blend_rgba = persistent_state->cb_blend_rgba;
    list.cb0_cmask_base = persistent_state->cb0_cmask_base;
    list.cb0_dcc_base = persistent_state->cb0_dcc_base;
    list.cb0_dcc_ctrl = persistent_state->cb0_dcc_ctrl;
    list.cb0_clear_word0 = persistent_state->cb0_clear_word0;
    list.cb0_clear_word1 = persistent_state->cb0_clear_word1;
    list.db_z_base = persistent_state->db_z_base;
    list.db_z_info = persistent_state->db_z_info;
    list.db_htile_base = persistent_state->db_htile_base;
    list.db_htile_surface = persistent_state->db_htile_surface;
    list.db_stencil_base = persistent_state->db_stencil_base;
    list.db_stencil_info = persistent_state->db_stencil_info;
    list.db_stencil_control = persistent_state->db_stencil_control;
    list.db_stencil_refmask = persistent_state->db_stencil_refmask;
    list.db_stencil_refmask_bf = persistent_state->db_stencil_refmask_bf;
    list.db_stencil_clear = persistent_state->db_stencil_clear;
    list.mrt = persistent_state->mrt;
    list.db_depth_control = persistent_state->db_depth_control;
    list.db_shader_control = persistent_state->db_shader_control;
    list.db_render_control = persistent_state->db_render_control;
    list.db_count_control = persistent_state->db_count_control;
    list.db_depth_size_xy = persistent_state->db_depth_size_xy;
    list.db_depth_clear = persistent_state->db_depth_clear;
    list.db_depth_bounds_min = persistent_state->db_depth_bounds_min;
    list.db_depth_bounds_max = persistent_state->db_depth_bounds_max;
    list.pa_cl_clip_cntl = persistent_state->pa_cl_clip_cntl;
    list.pa_su_sc_mode_cntl = persistent_state->pa_su_sc_mode_cntl;
    list.vport_xscale = persistent_state->vport_xscale;
    list.vport_xoffset = persistent_state->vport_xoffset;
    list.vport_yscale = persistent_state->vport_yscale;
    list.vport_yoffset = persistent_state->vport_yoffset;
    list.vport_zscale = persistent_state->vport_zscale;
    list.vport_zoffset = persistent_state->vport_zoffset;
    list.vport_set = persistent_state->vport_set;
    list.scissor_tl = persistent_state->scissor_tl;
    list.scissor_br = persistent_state->scissor_br;
    list.cs_tg_x = persistent_state->cs_tg_x;
    list.cs_tg_y = persistent_state->cs_tg_y;
    list.cs_tg_z = persistent_state->cs_tg_z;
    list.cs_pgm_rsrc2 = persistent_state->cs_pgm_rsrc2;
    list.primitive_type = persistent_state->primitive_type;
    list.index_32bit = persistent_state->index_32bit;
    list.indirect_base = persistent_state->indirect_base;
    list.indirect_setbase_header = persistent_state->indirect_setbase_header;
    list.index_base = persistent_state->index_base;
    list.index_buffer_size = persistent_state->index_buffer_size;
    current_instances = persistent_state->current_instances > 0U ? persistent_state->current_instances : 1U;
    reg_state.ps = persistent_state->ps;
    reg_state.vs = persistent_state->vs;
    reg_state.gs = persistent_state->gs;
    reg_state.cs = persistent_state->cs;
    reg_state.cb0 = persistent_state->cb0;
    reg_state.cb0_cmask = persistent_state->cb0_cmask;
    reg_state.cb0_dcc = persistent_state->cb0_dcc;
    reg_state.db_z = persistent_state->db_z;
    reg_state.db_s = persistent_state->db_s;
    reg_state.db_htile = persistent_state->db_htile;
  } else {
    list.current_clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
    list.user_data_sgprs = {};
    list.vs_user_data = {};
    list.ps_user_data = {};
    list.gs_user_data = {};
    list.cs_user_data = {};
    list.vs_addr = 0U;
    list.gs_addr = 0U;
    list.ps_addr = 0U;
    list.vs_pgm_rsrc1 = 0U;
    list.gs_pgm_rsrc1 = 0U;
    list.gs_pgm_rsrc2 = 0U;
    list.ge_max_output_per_subgroup = 0U;
    list.vgt_gs_max_vert_out = 0U;
    list.ge_ngg_subgrp_cntl = 0U;
    list.cs_addr = 0U;
    list.cb0_base = 0U;
    list.cb0_view = 0U;
    list.cb0_info = 0U;
    list.cb0_attrib = 0U;
    list.cb0_attrib2 = 0U;
    list.cb0_attrib3 = 0U;
    list.cb_target_mask = 0xFFFFFFFFU;
    list.cb0_blend = 0U;
    list.cb_color_control = 0U;
    list.cb_blend_rgba = {0.0f, 0.0f, 0.0f, 0.0f};
    list.cb0_cmask_base = 0ULL;
    list.cb0_dcc_base = 0ULL;
    list.cb0_dcc_ctrl = 0U;
    list.cb0_clear_word0 = 0U;
    list.cb0_clear_word1 = 0U;
    list.db_z_base = 0ULL;
    list.db_z_info = 0U;
    list.db_htile_base = 0ULL;
    list.db_htile_surface = 0U;
    list.db_stencil_base = 0ULL;
    list.db_stencil_info = 0U;
    list.db_stencil_control = 0U;
    list.db_stencil_refmask = 0U;
    list.db_stencil_refmask_bf = 0U;
    list.db_stencil_clear = 0U;
    list.mrt = {};
    list.db_depth_control = 0U;
    list.db_shader_control = 0U;
    list.db_render_control = 0U;
    list.db_count_control = 0U;
    list.db_depth_size_xy = 0U;
    list.db_depth_clear = 1.0f;
    list.db_depth_bounds_min = 0.0f;
    list.db_depth_bounds_max = 1.0f;
    list.pa_cl_clip_cntl = 0U;
    list.pa_su_sc_mode_cntl = 0U;
    list.vport_xscale = 0.0f;
    list.vport_xoffset = 0.0f;
    list.vport_yscale = 0.0f;
    list.vport_yoffset = 0.0f;
    list.vport_zscale = 1.0f;
    list.vport_zoffset = 0.0f;
    list.vport_set = false;
    list.scissor_tl = 0U;
    list.scissor_br = 0U;
    list.cs_tg_x = 64U;
    list.cs_tg_y = 1U;
    list.cs_tg_z = 1U;
    list.cs_pgm_rsrc2 = 0U;
    list.primitive_type = 4U;
    list.index_32bit = false;
    list.indirect_base = 0ULL;
    list.index_base = 0ULL;
    list.index_buffer_size = 0U;
  }

  std::array<Pm4RegPair, 256> stack_pairs{};
  std::array<std::uint32_t, 256> stack_vals{};
  thread_local std::vector<Pm4RegPair> heap_pairs;
  thread_local std::vector<std::uint32_t> heap_vals;

  auto read_indirect_pairs = [&](std::uint64_t addr, std::uint32_t count) -> const Pm4RegPair* {
    Pm4RegPair* dst = nullptr;
    if (count <= stack_pairs.size()) {
      dst = stack_pairs.data();
    } else {
      heap_pairs.resize(count);
      dst = heap_pairs.data();
    }
    return safe_read_pm4(addr, dst, static_cast<std::size_t>(count) * sizeof(Pm4RegPair)) ? dst : nullptr;
  };
  auto read_indirect_vals = [&](std::uint64_t addr, std::uint32_t count) -> const std::uint32_t* {
    std::uint32_t* dst = nullptr;
    if (count <= stack_vals.size()) {
      dst = stack_vals.data();
    } else {
      heap_vals.resize(count);
      dst = heap_vals.data();
    }
    return safe_read_pm4(addr, dst, static_cast<std::size_t>(count) * sizeof(std::uint32_t)) ? dst : nullptr;
  };

  const bool lenient = deref_indirect_tables;
  std::size_t cursor = 0;
  std::size_t prev_cursor = 0;
  std::uint32_t prev_header = 0U;
  while (cursor < dwords.size()) {
    const std::uint32_t header = dwords[cursor];
    if (header == 0U) {
      ++cursor;
      continue;
    }
    if (header == 0xFFFF1000U) {
      prev_cursor = cursor;
      prev_header = header;
      ++cursor;
      continue;
    }
    const std::uint8_t type = static_cast<std::uint8_t>((header >> 30U) & 0x3U);
    if (type == 2U) {
      if (trace_pm4 && trace_type2_logs.fetch_add(1U, std::memory_order_relaxed) < 16U) {
        std::fprintf(stderr,
                     "[pm4] type2 nop at dw=%zu header=%#010x prev_dw=%zu prev_hdr=%#010x stream_dwords=%zu\n",
                     cursor, header, prev_cursor, prev_header, dwords.size());
      }
      prev_cursor = cursor;
      prev_header = header;
      ++cursor;
      continue;
    }
    if (type != 3U) {
      if (trace_pm4 && trace_other_logs.fetch_add(1U, std::memory_order_relaxed) < 32U) {
        std::fprintf(stderr,
                     "[pm4] non-type3 (type=%u lenient=%d) at dw=%zu header=%#010x prev_dw=%zu prev_hdr=%#010x stream_dwords=%zu\n",
                     static_cast<unsigned>(type), lenient ? 1 : 0,
                     cursor, header, prev_cursor, prev_header, dwords.size());
      }
      if (lenient) {
        ++cursor;
        continue;
      }
      return std::unexpected(Pm4Error::UnsupportedPacketType);
    }

    const std::size_t payload_dwords = static_cast<std::size_t>(((header >> 16U) & 0x3FFFU) + 1U);
    const std::uint8_t opcode = static_cast<std::uint8_t>((header >> 8U) & 0xFFU);
    if (cursor + 1U + payload_dwords > dwords.size()) {
      if (trace_pm4 && trace_trunc_logs.fetch_add(1U, std::memory_order_relaxed) < 16U) {
        std::fprintf(stderr,
                     "[pm4] truncated (lenient=%d) at dw=%zu header=%#010x claims=%zu prev_dw=%zu prev_hdr=%#010x stream_dwords=%zu\n",
                     lenient ? 1 : 0, cursor, header, payload_dwords, prev_cursor, prev_header, dwords.size());
      }
      if (lenient) {
        break;
      }
      return std::unexpected(Pm4Error::TruncatedPacket);
    }

    const std::span<const std::uint32_t> payload = dwords.subspan(cursor + 1U, payload_dwords);
    prev_cursor = cursor;
    prev_header = header;
    cursor += 1U + payload_dwords;
    if (pm4_cond_census_on()) {
      const std::uint32_t cfp = g_pm4_flip_now.load(std::memory_order_relaxed);
      auto& cc = pm4_cond_census();
      if (cfp >= 811U && cfp <= 830U) {
        if ((header & 1U) != 0U) {
          cc.pred_pkts.fetch_add(1U, std::memory_order_relaxed);
          if (cc.pred_logs.fetch_add(1U, std::memory_order_relaxed) < 16U) {
            std::fprintf(stderr, "[pm4-pred] f%u op=%#04x hdr=%#010x p0=%#x cs=%#llx ps=%#llx\n",
                         cfp, static_cast<unsigned>(opcode), header, payload.empty() ? 0U : payload[0],
                         static_cast<unsigned long long>(list.cs_addr), static_cast<unsigned long long>(list.ps_addr));
          }
        }
        if (opcode == 0x22U) cc.cond_exec.fetch_add(1U, std::memory_order_relaxed);
        else if (opcode == 0x20U) cc.set_pred.fetch_add(1U, std::memory_order_relaxed);
        else if (opcode == 0x32U) cc.pred_exec.fetch_add(1U, std::memory_order_relaxed);
        else if (opcode == 0x45U) cc.cond_write.fetch_add(1U, std::memory_order_relaxed);
        else if (opcode == 0x33U || opcode == 0x3FU) cc.ib_pkts.fetch_add(1U, std::memory_order_relaxed);
        else if (opcode == 0x93U) {
          cc.op93_pkts.fetch_add(1U, std::memory_order_relaxed);
          if (cc.op93_logs.fetch_add(1U, std::memory_order_relaxed) < 16U) {
            const std::uint64_t waddr = (payload.size() >= 3U) ? (static_cast<std::uint64_t>(payload[1]) | (static_cast<std::uint64_t>(payload[2]) << 32U)) : 0ULL;
            const std::uint64_t wref = (payload.size() >= 5U) ? (static_cast<std::uint64_t>(payload[3]) | (static_cast<std::uint64_t>(payload[4]) << 32U)) : 0ULL;
            const std::uint64_t wmask = (payload.size() >= 7U) ? (static_cast<std::uint64_t>(payload[5]) | (static_cast<std::uint64_t>(payload[6]) << 32U)) : 0ULL;
            std::uint64_t wlive = 0ULL;
            const bool rd_ok = (waddr >= 0x10000ULL) && safe_read_pm4(waddr, &wlive, sizeof(wlive));
            std::fprintf(stderr, "[pm4-op93] f%u fn=%#x addr=%#llx ref=%#llx mask=%#llx live=%#llx(ok=%d) eq=%d\n",
                         cfp, payload.empty() ? 0U : payload[0],
                         static_cast<unsigned long long>(waddr), static_cast<unsigned long long>(wref),
                         static_cast<unsigned long long>(wmask), static_cast<unsigned long long>(wlive),
                         rd_ok ? 1 : 0, (rd_ok && ((wlive & wmask) == (wref & wmask))) ? 1 : 0);
          }
        }
      }
      if (cfp == 820U && (cc.dumped_mask.fetch_or(1U, std::memory_order_relaxed) & 1U) == 0U) dump_pm4_cond_census("f820", cfp);
      else if (cfp == 824U && (cc.dumped_mask.fetch_or(2U, std::memory_order_relaxed) & 2U) == 0U) dump_pm4_cond_census("f824", cfp);
      else if (cfp == 830U && (cc.dumped_mask.fetch_or(4U, std::memory_order_relaxed) & 4U) == 0U) dump_pm4_cond_census("f830", cfp);
    }

    switch (opcode) {
      case kPm4Nop:
      case kPm4WaitRegMem:
      case kPm4EventWrite:
        break;
      case 0x93U: {  // WAIT_REG_MEM64
        if (payload.size() >= 7U) {
          Pm4WaitRegMem64 w{};
          w.fn = payload[0];
          w.addr = static_cast<std::uint64_t>(payload[1]) | (static_cast<std::uint64_t>(payload[2]) << 32U);
          w.ref = static_cast<std::uint64_t>(payload[3]) | (static_cast<std::uint64_t>(payload[4]) << 32U);
          w.mask = static_cast<std::uint64_t>(payload[5]) | (static_cast<std::uint64_t>(payload[6]) << 32U);
          list.action_order.push_back(Pm4ActionRef{Pm4ActionKind::WaitRegMem64, list.waits_64.size()});
          list.waits_64.push_back(w);
        }
        break;
      }
      case kPm4ReleaseMem: {
        // gemini 30s (Claude GPU-timeline labels spec): record RELEASE_MEM label/timestamp writes in stream order.
        if (payload.size() >= 6U) {
          const std::uint32_t data_select = (payload[1] >> 29U) & 7U;
          const std::uint64_t addr =
              static_cast<std::uint64_t>(payload[2]) |
              (static_cast<std::uint64_t>(payload[3]) << 32U);
          const std::uint64_t val =
              static_cast<std::uint64_t>(payload[4]) |
              (static_cast<std::uint64_t>(payload[5]) << 32U);
          if (addr >= 0x10000ULL && data_select >= 1U && data_select <= 4U) {
            Pm4LabelWrite lw{};
            lw.addr = addr;
            lw.value = val;
            lw.width = (data_select == 1U) ? 4U : 8U;
            lw.is_timestamp = (data_select >= 3U);
            list.action_order.push_back(Pm4ActionRef{Pm4ActionKind::LabelWrite, list.label_writes.size()});
            list.label_writes.push_back(lw);
          }
        }
        break;
      }
      case kPm4EventWriteEop: {
        if (payload.size() >= 5U) {
          const std::uint32_t data_select = (payload[2] >> 29U) & 7U;
          const std::uint64_t addr =
              static_cast<std::uint64_t>(payload[1]) |
              (static_cast<std::uint64_t>(payload[2] & 0xFFFFU) << 32U);
          const std::uint64_t val =
              static_cast<std::uint64_t>(payload[3]) |
              (static_cast<std::uint64_t>(payload[4]) << 32U);
          if (addr >= 0x10000ULL && (data_select == 1U || data_select == 2U)) {
            Pm4LabelWrite lw{};
            lw.addr = addr;
            lw.value = val;
            lw.width = (data_select == 1U) ? 4U : 8U;
            lw.is_timestamp = false;
            list.action_order.push_back(Pm4ActionRef{Pm4ActionKind::LabelWrite, list.label_writes.size()});
            list.label_writes.push_back(lw);
          }
        }
        break;
      }
      case kPm4WriteData: {
        const std::uint32_t dst_sel = (payload.size() >= 4U) ? ((payload[0] >> 8U) & 0xFU) : 0xFFU;
        if (payload.size() >= 4U && dst_sel == 0U) {
          const bool repeat = (payload[0] & 0x10000U) != 0U;
          const std::uint32_t dst_reg = payload[1];
          for (std::size_t i = 3; i < payload.size(); ++i) {
            const std::uint32_t reg = dst_reg + (repeat ? 0U : static_cast<std::uint32_t>(i - 3U));
            if (reg >= 0xC000U && reg < 0xD000U) {
              apply_uc_reg(list, static_cast<std::uint16_t>(reg - 0xC000U), payload[i]);
            } else if (reg >= 0xA000U && reg < 0xB000U) {
              g_cx_src = "write_data"; g_cx_aux = dst_reg;
              apply_cx_reg(list, reg_state, static_cast<std::uint16_t>(reg - 0xA000U), payload[i]);
            } else if (reg >= 0x2C00U && reg < 0x3000U) {
              apply_sh_reg(list, reg_state, static_cast<std::uint16_t>(reg - 0x2C00U), payload[i]);
            }
          }
        } else if (payload.size() >= 4U && (dst_sel == 1U || dst_sel == 2U || dst_sel == 5U)) {
          const std::uint64_t addr =
              static_cast<std::uint64_t>(payload[1] & ~3U) |
              (static_cast<std::uint64_t>(payload[2]) << 32U);
          if (addr >= 0x10000ULL) {
            const bool fixed_address = (payload[0] & (1U << 16U)) != 0U;
            for (std::size_t i = 3; i < payload.size(); ++i) {
              Pm4LabelWrite lw{};
              lw.addr = addr + (fixed_address ? 0ULL : static_cast<std::uint64_t>(i - 3U) * 4ULL);
              lw.value = payload[i];
              lw.width = 4U;
              lw.is_timestamp = false;
              list.action_order.push_back(Pm4ActionRef{Pm4ActionKind::LabelWrite, list.label_writes.size()});
              list.label_writes.push_back(lw);
            }
          }
        } else {
          r288_pm4_ignored("write_data.dst_sel", dst_sel, payload);
        }
        break;
      }
      case kPm4SetUconfigReg:
      case kPm4SetUconfigRegIndex: {
        if (payload.size() < 2U) {
          break;
        }
        const std::uint16_t start_reg = static_cast<std::uint16_t>(payload[0] & 0xFFFFU);
        for (std::size_t i = 1; i < payload.size(); ++i) {
          apply_uc_reg(list, static_cast<std::uint16_t>(start_reg + (i - 1)), payload[i]);
        }
        break;
      }
      case kPm4SetUcRegIndirect: {
        if (payload.size() < 4U || !deref_indirect_tables) {
          break;
        }
        const std::uint64_t table_addr =
            static_cast<std::uint64_t>(payload[0] & ~3U) |
            (static_cast<std::uint64_t>(payload[1]) << 32U);
        const std::uint32_t mode = payload[2];
        const std::uint32_t count = payload[3] & 0x3FFFU;
        if (table_addr >= 0x10000ULL && count > 0U && count <= 4096U) {
          if (mode == 0x80000000U) {
            if (const Pm4RegPair* pairs = read_indirect_pairs(table_addr, count)) {
              for (std::uint32_t j = 0U; j < count; ++j) {
                apply_uc_reg(list, static_cast<std::uint16_t>(pairs[j].offset & 0xFFFFU), pairs[j].value);
              }
            }
          } else if ((mode & ~0xFFFFU) == 0U) {
            if (const std::uint32_t* vals = read_indirect_vals(table_addr, count)) {
              const std::uint16_t base_reg = static_cast<std::uint16_t>(mode & 0xFFFFU);
              for (std::uint32_t j = 0U; j < count; ++j) {
                apply_uc_reg(list, static_cast<std::uint16_t>(base_reg + j), vals[j]);
              }
            }
          }
        }
        break;
      }
      case 0x12:  // CLEAR_STATE
        list.cb_target_mask = 0xFFFFFFFFU;
        list.cb0_blend = 0U;
        list.db_z_base = 0ULL;
        list.db_z_info = 0U;
        list.db_htile_base = 0ULL;
        list.db_htile_surface = 0U;
        list.db_stencil_base = 0ULL;
        list.db_stencil_info = 0U;
        list.db_stencil_control = 0U;
        list.db_stencil_refmask = 0U;
        list.db_stencil_refmask_bf = 0U;
        list.db_stencil_clear = 0U;
        list.mrt = {};
        list.db_depth_control = 0U;
        list.db_shader_control = 0U;
        list.db_render_control = 0U;
        list.db_count_control = 0U;
        list.db_depth_size_xy = 0U;
        list.db_depth_clear = 1.0f;
        list.db_depth_bounds_min = 0.0f;
        list.db_depth_bounds_max = 1.0f;
        list.pa_cl_clip_cntl = 0U;
        list.pa_su_sc_mode_cntl = 0U;
        reg_state.db_z = {};
        reg_state.db_s = {};
        reg_state.db_htile = {};
        list.scissor_tl = 0U;
        list.scissor_br = 0U;
        list.vport_set = false;
        list.primitive_type = 4U;
        list.index_32bit = false;
        list.indirect_base = 0ULL;
        list.index_base = 0ULL;
        list.index_buffer_size = 0U;
        current_instances = 1U;
        break;
      case kPm4SetBase:
        if (payload.size() >= 3U) {
          const std::uint32_t base_idx = payload[0] & 0xFU;
          if (base_idx == 1U) {
            list.indirect_setbase_header = header;
            list.indirect_base = static_cast<std::uint64_t>(payload[1] & ~7U) |
                                 (static_cast<std::uint64_t>(payload[2] & 0xFFFFU) << 32U);
          }
        }
        break;
      case kPm4IndexBufferSize:
        if (!payload.empty()) {
          list.index_buffer_size = payload[0];
        }
        break;
      case kPm4IndexBase:
        if (payload.size() >= 2U) {
          list.index_base = static_cast<std::uint64_t>(payload[0] & ~1U) |
                            (static_cast<std::uint64_t>(payload[1] & 0xFFFFU) << 32U);
        }
        break;
      case kPm4NumInstances:
        if (!payload.empty()) {
          current_instances = payload[0] > 0U ? payload[0] : 1U;
        }
        break;
      case kPm4IndexType:
        if (!payload.empty()) {
          list.index_32bit = (payload[0] & 0x3U) == 1U;
        }
        break;
      case kPm4SetContextReg: {
        if (payload.size() < 2) {
          break;
        }
        const std::uint16_t start_reg = static_cast<std::uint16_t>(payload[0] & 0xFFFFU);
        for (std::size_t i = 1; i < payload.size(); ++i) {
          const std::uint16_t reg = static_cast<std::uint16_t>(start_reg + (i - 1));
          g_cx_src = "set_context_reg"; g_cx_aux = (static_cast<std::uint32_t>(payload.size()) << 16U) | start_reg;
          apply_cx_reg(list, reg_state, reg, payload[i]);
        }
        break;
      }
      case kPm4SetShReg: {
        if (payload.size() < 2) {
          break;
        }
        const std::uint16_t start_reg = static_cast<std::uint16_t>(payload[0] & 0xFFFFU);
        if (start_reg == 0x0000U && payload.size() >= 3) {
          list.vs_addr = static_cast<std::uint64_t>(payload[1]) |
                         (static_cast<std::uint64_t>(payload[2]) << 32U);
        } else if (start_reg == 0x0010U && payload.size() >= 3) {
          list.ps_addr = static_cast<std::uint64_t>(payload[1]) |
                         (static_cast<std::uint64_t>(payload[2]) << 32U);
        } else {
          for (std::size_t i = 1; i < payload.size(); ++i) {
            const std::uint16_t reg = static_cast<std::uint16_t>(start_reg + (i - 1));
            apply_sh_reg(list, reg_state, reg, payload[i]);
          }
        }
        break;
      }
      case kPm4SetShRegIndirect:
      case kPm4SetCxRegIndirect: {
        if (payload.size() < 4U) {
          break;
        }
        if (opcode == kPm4SetShRegIndirect) {
          ++list.indirect_sh_tables;
        } else {
          ++list.indirect_cx_tables;
        }
        if (!deref_indirect_tables) {
          break;
        }
        const std::uint64_t table_addr =
            static_cast<std::uint64_t>(payload[0] & ~3U) |
            (static_cast<std::uint64_t>(payload[1]) << 32U);
        const std::uint32_t mode = payload[2];
        const std::uint32_t count = payload[3] & 0x3FFFU;
        if (table_addr >= 0x10000ULL && count > 0U && count <= 4096U) {
          if (mode == 0x80000000U) {
            if (const Pm4RegPair* pairs = read_indirect_pairs(table_addr, count)) {
              // iter29: indirect pair tables arrive with runs of non-register data (64-bit pointers,
              // floats) mixed in (34-pair blocks seen in front of / behind the real pairs). Their low 16
              // bits were applied as register offsets, e.g. SPI_PS_INPUT_CNTL_1 = 0xff7fffff -> PS attr1
              // = DEFAULT (1,1,1,1) -> UI uber-PS mode 1.0f instead of its real mode. Context and SH
              // register offsets are < 0x400; skip pairs whose full 32-bit offset is out of range.
              // PS5_NO_PAIR_FILTER=1 restores the old behaviour (SH pairs: count only unless PS5_PAIR_FILTER_SH=1).
              static const bool kNoPairFilter = std::getenv("PS5_NO_PAIR_FILTER") != nullptr;
              static const bool kPairFilterSh = std::getenv("PS5_PAIR_FILTER_SH") != nullptr;
              static std::atomic<std::uint64_t> n_bad_cx{0U}, n_bad_sh{0U}, n_pairs{0U};
              for (std::uint32_t j = 0U; j < count; ++j) {
                const std::uint16_t reg = static_cast<std::uint16_t>(pairs[j].offset & 0xFFFFU);
                const bool bad = pairs[j].offset >= 0x400U;
                const std::uint64_t np = n_pairs.fetch_add(1U) + 1U;
                if (bad) {
                  const std::uint64_t nb = (opcode == kPm4SetShRegIndirect ? n_bad_sh : n_bad_cx).fetch_add(1U) + 1U;
                  if (opcode != kPm4SetShRegIndirect && reg == kCtxRegDbStencilClear) {
                    static std::atomic<std::uint32_t> s_sclr_drop{0U};
                    if (s_sclr_drop.fetch_add(1U, std::memory_order_relaxed) < 64U) {
                      std::fprintf(stderr, "[stencil-clear-dropped] raw_off=%#x val=%#x j=%u count=%u\n",
                                   pairs[j].offset, pairs[j].value, j, count);
                    }
                  }
                  if ((nb & (nb - 1U)) == 0U && nb >= 64U) {
                    std::fprintf(stderr, "[pm4-pairs] skipped_bad cx=%llu sh=%llu of %llu pairs (filter cx=%d sh=%d)\n",
                                 (unsigned long long)n_bad_cx.load(), (unsigned long long)n_bad_sh.load(),
                                 (unsigned long long)np, kNoPairFilter ? 0 : 1, (!kNoPairFilter && kPairFilterSh) ? 1 : 0);
                  }
                  if (!kNoPairFilter && (opcode != kPm4SetShRegIndirect || kPairFilterSh)) continue;
                }
                if (opcode == kPm4SetShRegIndirect) {
                  apply_sh_reg(list, reg_state, reg, pairs[j].value);
                } else {
                  g_cx_src = "cx_indirect_pairs"; g_cx_aux = (j << 16U) | count;
                  apply_cx_reg(list, reg_state, reg, pairs[j].value);
                }
              }
              static const bool kTrT = std::getenv("PS5_TRACE_PSIN") != nullptr;
              static std::atomic<std::uint32_t> ntab{0U};
              if (kTrT && opcode != kPm4SetShRegIndirect) {
                bool hit = false;
                for (std::uint32_t j = 0U; j < count; ++j) {
                  const std::uint32_t r = pairs[j].offset & 0xFFFFU;
                  if (r >= 0x191U && r < 0x1A1U) hit = true;
                }
                if (hit && ntab.fetch_add(1U) < 8U) {
                  std::string o = "[psin-tab] addr=" + std::to_string(table_addr) + " count=" + std::to_string(count) + " hdr=" + std::to_string(header) + " pl:";
                  { char t2[24]; for (std::size_t q = 0; q < payload.size() && q < 8U; ++q) { std::snprintf(t2, sizeof(t2), " %x", payload[q]); o += t2; } }
                  o += " |";
                  char t[40];
                  for (std::uint32_t j = 0U; j < count && j < 128U; ++j) {
                    std::snprintf(t, sizeof(t), " %x=%x", pairs[j].offset, pairs[j].value); o += t;
                  }
                  std::fprintf(stderr, "%s\n", o.c_str());
                }
              }
            }
          } else if ((mode & ~0xFFFFU) == 0U) {
            if (const std::uint32_t* vals = read_indirect_vals(table_addr, count)) {
              const std::uint16_t base_reg = static_cast<std::uint16_t>(mode & 0xFFFFU);
              for (std::uint32_t j = 0U; j < count; ++j) {
                const std::uint16_t reg = static_cast<std::uint16_t>(base_reg + j);
                if (opcode == kPm4SetShRegIndirect) {
                  apply_sh_reg(list, reg_state, reg, vals[j]);
                } else {
                  g_cx_src = "cx_indirect_vals"; g_cx_aux = (static_cast<std::uint32_t>(base_reg) << 16U) | count;
                  apply_cx_reg(list, reg_state, reg, vals[j]);
                }
              }
            }
          }
        }
        break;
      }
      case kPm4DrawIndex:
      case kPm4DrawIndexAuto:
      case kPm4DrawIndexOffset2:
      case kPm4DrawIndexMultiAuto:
      case kPm4DrawIndirect:
      case kPm4DrawIndexIndirect:
      case kPm4DrawIndirectMulti:
      case kPm4DrawIndexIndirectMulti: {
        if (payload.empty()) {
          return std::unexpected(Pm4Error::InvalidPayload);
        }
        const bool is_indirect = (opcode == kPm4DrawIndirect || opcode == kPm4DrawIndexIndirect ||
                                  opcode == kPm4DrawIndirectMulti || opcode == kPm4DrawIndexIndirectMulti);
        const bool is_multi = (opcode == kPm4DrawIndirectMulti || opcode == kPm4DrawIndexIndirectMulti);
        const bool is_indexed = (opcode == kPm4DrawIndex || opcode == kPm4DrawIndexOffset2 ||
                                 opcode == kPm4DrawIndexIndirect || opcode == kPm4DrawIndexIndirectMulti);
        std::uint32_t vertex_count = is_indirect ? 0U : payload[0];
        std::uint64_t index_addr = is_indexed ? list.index_base : 0ULL;
        std::uint64_t indirect_addr = 0ULL;
        std::uint32_t draw_count = 1U;
        std::uint32_t indirect_stride = 0U;
        const std::uint16_t base_vtx_loc =
            (is_indirect && payload.size() >= 2U) ? static_cast<std::uint16_t>(payload[1] & 0xFFFFU) : 0U;
        const std::uint16_t start_inst_loc =
            (is_indirect && payload.size() >= 3U) ? static_cast<std::uint16_t>(payload[2] & 0xFFFFU) : 0U;
        const std::uint16_t draw_index_loc =
            (is_multi && payload.size() >= 4U) ? static_cast<std::uint16_t>(payload[3] & 0xFFFFU) : 0U;
        const bool has_start_inst_reg = (start_inst_loc != 0U && start_inst_loc != 0x280U);
        if (opcode == kPm4DrawIndex && payload.size() >= 4U) {
          index_addr = static_cast<std::uint64_t>(payload[1]) |
                       (static_cast<std::uint64_t>(payload[2]) << 32U);
          vertex_count = payload[3] != 0U ? payload[3] : payload[0];
        } else if (opcode == kPm4DrawIndexOffset2 && payload.size() >= 3U) {
          const std::uint32_t base_off = payload[1];
          vertex_count = payload[2] != 0U ? payload[2] : payload[0];
          if (index_addr >= 0x10000ULL && base_off > 0U) {
            index_addr += static_cast<std::uint64_t>(base_off) * (list.index_32bit ? 4ULL : 2ULL);
          }
        } else if (is_indirect) {
          const std::uint64_t data_off = static_cast<std::uint64_t>(payload[0]);
          indirect_addr = (list.indirect_base >= 0x10000ULL) ? (list.indirect_base + data_off) : data_off;
          if (is_multi && payload.size() >= 8U) {
            const bool count_indirect = (payload[3] & (1U << 30U)) != 0U;
            draw_count = std::min<std::uint32_t>(payload[4], 4096U);
            const std::uint64_t count_addr = static_cast<std::uint64_t>(payload[5]) |
                                             (static_cast<std::uint64_t>(payload[6] & 0xFFFFU) << 32U);
            indirect_stride = payload[7];
            if (count_indirect && count_addr >= 0x10000ULL && deref_indirect_tables) {
              std::uint32_t actual_cnt = 0U;
              if (safe_read_pm4(count_addr, &actual_cnt, sizeof(actual_cnt))) {
                draw_count = std::min(actual_cnt, draw_count);
              }
            }
          }
        }
        list.action_order.push_back(Pm4ActionRef{Pm4ActionKind::Draw, list.draws.size()});
        list.draws.push_back(Pm4DrawAction{
            .clear_color = list.current_clear_color,
            .user_data_sgprs = list.user_data_sgprs,
            .vs_user_data = list.vs_user_data,
            .ps_user_data = list.ps_user_data,
            .gs_user_data = list.gs_user_data,
            .vs_addr = list.vs_addr,
            .gs_addr = list.gs_addr,
            .ps_addr = list.ps_addr,
            .vs_pgm_rsrc1 = list.vs_pgm_rsrc1,
            .gs_pgm_rsrc1 = list.gs_pgm_rsrc1,
            .gs_pgm_rsrc2 = list.gs_pgm_rsrc2,
            .ge_max_output_per_subgroup = list.ge_max_output_per_subgroup,
            .vgt_gs_max_vert_out = list.vgt_gs_max_vert_out,
            .ge_ngg_subgrp_cntl = list.ge_ngg_subgrp_cntl,
            .index_addr = index_addr,
            .index_buffer_size = list.index_buffer_size,
            .indirect_addr = indirect_addr,
            .draw_count = draw_count,
            .indirect_stride = indirect_stride,
            .cb0_base = list.cb0_base,
            .cb0_view = list.cb0_view,
            .cb0_info = list.cb0_info,
            .cb0_attrib = list.cb0_attrib,
            .cb0_attrib2 = list.cb0_attrib2,
            .cb0_attrib3 = list.cb0_attrib3,
            .cb_target_mask = list.cb_target_mask,
            .cb0_blend = list.cb0_blend,
            .cb_color_control = list.cb_color_control,
            .cb_blend_rgba = list.cb_blend_rgba,
            .cb0_cmask_base = list.cb0_cmask_base,
            .cb0_dcc_base = list.cb0_dcc_base,
            .cb0_dcc_ctrl = list.cb0_dcc_ctrl,
            .cb0_clear_word0 = list.cb0_clear_word0,
            .cb0_clear_word1 = list.cb0_clear_word1,
            .db_z_base = list.db_z_base,
            .db_z_info = list.db_z_info,
            .db_htile_base = list.db_htile_base,
            .db_htile_surface = list.db_htile_surface,
            .db_stencil_base = list.db_stencil_base,
            .db_stencil_info = list.db_stencil_info,
            .db_stencil_control = list.db_stencil_control,
            .db_stencil_refmask = list.db_stencil_refmask,
            .db_stencil_refmask_bf = list.db_stencil_refmask_bf,
            .db_stencil_clear = list.db_stencil_clear,
            .db_depth_control = list.db_depth_control,
            .db_shader_control = list.db_shader_control,
            .db_render_control = list.db_render_control,
            .db_count_control = list.db_count_control,
            .db_depth_size_xy = list.db_depth_size_xy,
            .db_depth_clear = list.db_depth_clear,
            .db_depth_bounds_min = list.db_depth_bounds_min,
            .db_depth_bounds_max = list.db_depth_bounds_max,
            .pa_cl_clip_cntl = list.pa_cl_clip_cntl,
            .pa_su_sc_mode_cntl = list.pa_su_sc_mode_cntl,
            .vport_xscale = list.vport_xscale,
            .vport_xoffset = list.vport_xoffset,
            .vport_yscale = list.vport_yscale,
            .vport_yoffset = list.vport_yoffset,
            .vport_zscale = list.vport_zscale,
            .vport_zoffset = list.vport_zoffset,
            .vport_set = list.vport_set,
            .scissor_tl = list.scissor_tl,
            .scissor_br = list.scissor_br,
            .vertex_count = vertex_count,
            .instance_count = current_instances,
            .primitive_type = list.primitive_type,
            .indexed = is_indexed,
            .index_32bit = list.index_32bit,
            .indirect = is_indirect,
            .has_start_inst_reg = has_start_inst_reg,
            .base_vtx_loc = base_vtx_loc,
            .start_inst_loc = start_inst_loc,
            .draw_index_loc = draw_index_loc,
            .mrt = list.mrt,
        });
        break;
      }
      case kPm4DispatchDirect: {
        if (payload.size() < 3) {
          return std::unexpected(Pm4Error::InvalidPayload);
        }
        if (pm4_cond_census_on() && list.cs_addr == 0x71d0404200ULL) {
          const std::uint32_t cfp = g_pm4_flip_now.load(std::memory_order_relaxed);
          if (cfp >= 811U && cfp <= 835U) {
            auto& cc = pm4_cond_census();
            cc.cs404200_pm4_total.fetch_add(1U, std::memory_order_relaxed);
            if (payload[0] == 0U || payload[1] == 0U || payload[2] == 0U) cc.cs404200_pm4_zero.fetch_add(1U, std::memory_order_relaxed);
            static std::atomic<std::uint32_t> s_404_pm4{0U};
            if (s_404_pm4.fetch_add(1U, std::memory_order_relaxed) < 64U) {
              std::fprintf(stderr, "[cs404200-pm4] f%u kind=direct dims=(%u,%u,%u) pred=%u\n",
                           cfp, payload[0], payload[1], payload[2], header & 1U);
            }
          }
        }
        list.action_order.push_back(Pm4ActionRef{Pm4ActionKind::Dispatch, list.dispatches.size()});
        list.dispatches.push_back(Pm4DispatchAction{
            .cs_addr = list.cs_addr,
            .cs_user_data = list.cs_user_data,
            .dim_x = payload[0],
            .dim_y = payload[1],
            .dim_z = payload[2],
            .tg_x = list.cs_tg_x,
            .tg_y = list.cs_tg_y,
            .tg_z = list.cs_tg_z,
            .pgm_rsrc2 = list.cs_pgm_rsrc2,
            .direct_payload_addr = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(payload.data())),
        });
        break;
      }
      case kPm4DispatchIndirect: {
        std::uint32_t gx = 1U;
        std::uint32_t gy = 1U;
        std::uint32_t gz = 1U;
        std::uint64_t ind_addr = 0ULL;
        if (deref_indirect_tables && payload.size() >= 3U) {
          // iter15: 4-dword form {lo, hi, flags} = absolute args pointer (ACB stub).
          ind_addr = static_cast<std::uint64_t>(payload[0]) | (static_cast<std::uint64_t>(payload[1]) << 32U);
          std::array<std::uint32_t, 3> dims{};
          if (ind_addr >= 0x10000ULL && safe_read_pm4(ind_addr, dims.data(), sizeof(dims))) {
            gx = dims[0];
            gy = dims[1];
            gz = dims[2];
          }
        } else if (deref_indirect_tables && !payload.empty() && list.indirect_base >= 0x10000ULL) {
          ind_addr = list.indirect_base + static_cast<std::uint64_t>(payload[0]);
          std::array<std::uint32_t, 3> dims{};
          if (safe_read_pm4(ind_addr, dims.data(), sizeof(dims))) {
            gx = dims[0];
            gy = dims[1];
            gz = dims[2];
          }
        }
        if (pm4_cond_census_on() && list.cs_addr == 0x71d0404200ULL) {
          const std::uint32_t cfp = g_pm4_flip_now.load(std::memory_order_relaxed);
          if (cfp >= 811U && cfp <= 835U) {
            auto& cc = pm4_cond_census();
            cc.cs404200_pm4_total.fetch_add(1U, std::memory_order_relaxed);
            if (gx == 0U || gy == 0U || gz == 0U) cc.cs404200_pm4_zero.fetch_add(1U, std::memory_order_relaxed);
            static std::atomic<std::uint32_t> s_404_pm4i{0U};
            if (s_404_pm4i.fetch_add(1U, std::memory_order_relaxed) < 32U) {
              std::fprintf(stderr, "[cs404200-pm4] f%u kind=indirect dims=(%u,%u,%u) pred=%u\n",
                           cfp, gx, gy, gz, header & 1U);
            }
          }
        }
        list.action_order.push_back(Pm4ActionRef{Pm4ActionKind::Dispatch, list.dispatches.size()});
        list.dispatches.push_back(Pm4DispatchAction{
            .cs_addr = list.cs_addr,
            .cs_user_data = list.cs_user_data,
            .dim_x = gx,
            .dim_y = gy,
            .dim_z = gz,
            .tg_x = list.cs_tg_x,
            .tg_y = list.cs_tg_y,
            .tg_z = list.cs_tg_z,
            .pgm_rsrc2 = list.cs_pgm_rsrc2,
            .indirect = true,
            .indirect_addr = ind_addr,
            .indirect_header = header,
            .indirect_payload0 = payload.empty() ? 0U : payload[0],
            .indirect_payload1 = payload.size() > 1U ? payload[1] : 0U,
            .setbase_header = list.indirect_setbase_header,
        });
        break;
      }
      case kPm4DmaData: {
        if (payload.size() < 6U) {
          break;
        }
        const std::uint32_t ctrl = payload[0];
        const std::uint32_t cmd = payload[5];
        const std::uint32_t num_bytes = cmd & 0x3FFFFFFU;
        const std::uint32_t src_sel =
            ((ctrl >> 29U) & 3U) | ((cmd >> 24U) & 4U) | ((cmd >> 25U) & 8U);
        const std::uint32_t dst_sel =
            ((ctrl >> 20U) & 3U) | ((cmd >> 25U) & 4U) | ((cmd >> 26U) & 8U);
        const std::uint64_t src_addr =
            static_cast<std::uint64_t>(payload[1]) |
            (static_cast<std::uint64_t>(payload[2]) << 32U);
        const std::uint64_t dst_addr =
            static_cast<std::uint64_t>(payload[3]) |
            (static_cast<std::uint64_t>(payload[4]) << 32U);
        // R308b: catch ANY DMA_DATA targeting the main depth/HTILE/stencil range before src_sel/dst_sel filtering.
        {
          constexpr std::uint64_t kR308HtileLo = 0x7129fc0000ULL;
          constexpr std::uint64_t kR308HtileHi = 0x712bf00000ULL;
          const std::uint64_t dst_end = dst_addr + (num_bytes > 0U ? static_cast<std::uint64_t>(num_bytes) : 4ULL);
          if (dst_addr < kR308HtileHi && dst_end > kR308HtileLo) {
            static std::atomic<std::uint32_t> s_r308_dma_htile_logs{0U};
            if (s_r308_dma_htile_logs.fetch_add(1U, std::memory_order_relaxed) < 32U) {
              std::fprintf(stderr,
                           "[r308-dma-htile] f%u dst=%#llx src=%#llx bytes=%u src_sel=%u dst_sel=%u ctrl=%#x cmd=%#x\n",
                           g_pm4_flip_now.load(std::memory_order_relaxed),
                           static_cast<unsigned long long>(dst_addr),
                           static_cast<unsigned long long>(src_addr),
                           num_bytes, src_sel, dst_sel, ctrl, cmd);
            }
          }
        }
        // R286: PS5_DMA_L2=1 (default OFF) also accepts sel 3 (address via L2, the normal GFX10 path) on either side.
        // PS5_DMA_LOG=1 (default OFF) logs every DMA_DATA we drop.
        static const bool r286_l2 = [] { const char* e = std::getenv("PS5_DMA_L2"); return e != nullptr && e[0] == '1'; }();
        static const bool r286_log = [] { const char* e = std::getenv("PS5_DMA_LOG"); return e != nullptr && e[0] == '1'; }();
        // R287: PS5_GDS=1 (default OFF) also accepts the GDS side (sel 1): DATA/memory -> GDS and GDS -> memory.
        static const bool r287_gds = [] { const char* e = std::getenv("PS5_GDS"); return e != nullptr && e[0] == '1'; }();
        const bool mem_dst = (dst_sel == 0U || dst_sel == 5U || (r286_l2 && dst_sel == 3U));
        const bool mem_src = (src_sel == 0U || src_sel == 5U || (r286_l2 && src_sel == 3U));
        const bool gds_to = r287_gds && dst_sel == 1U && (src_sel == 2U || mem_src) && dst_addr < 0x10000ULL;
        const bool gds_from = r287_gds && src_sel == 1U && mem_dst && src_addr < 0x10000ULL;
        const bool dst_ok = (mem_dst && src_sel != 1U) || gds_to || gds_from;
        const bool src_ok = (mem_src || src_sel == 2U) || gds_from;
        if (r286_log && !(num_bytes > 0U && num_bytes <= (64U * 1024U * 1024U) && (dst_addr >= 0x10000ULL || gds_to) && dst_ok && src_ok)) {
          r288_pm4_ignored("dma_data.sel", (src_sel << 4U) | dst_sel, payload);
          static std::atomic<std::uint32_t> s_r286_logs{0U};
          if (s_r286_logs.fetch_add(1U, std::memory_order_relaxed) < 400U) {
            std::fprintf(stderr, "[r286-dma-drop] ctrl=%#010x cmd=%#010x src_sel=%u dst_sel=%u src=%#llx dst=%#llx bytes=%u\n",
                         ctrl, cmd, src_sel, dst_sel, static_cast<unsigned long long>(src_addr),
                         static_cast<unsigned long long>(dst_addr), num_bytes);
          }
        }
        if (num_bytes > 0U && num_bytes <= (64U * 1024U * 1024U) &&
            (dst_addr >= 0x10000ULL || gds_to) && dst_ok && src_ok) {
          list.action_order.push_back(Pm4ActionRef{Pm4ActionKind::DmaData, list.dma_copies.size()});
          list.dma_copies.push_back(Pm4DmaDataAction{
              .src_addr = src_addr,
              .dst_addr = dst_addr,
              .num_bytes = num_bytes,
              .src_sel = src_sel,
              .dst_sel = dst_sel,
              .fill_value = payload[1],
          });
        }
        break;
      }
      default: {
        g_pm4_unknown_op_counts[opcode].fetch_add(1U, std::memory_order_relaxed);
        r288_pm4_ignored("opcode", opcode, payload);
        if (opcode == 0x4CU || opcode == 0x4DU || opcode == 0x4EU) {
          ++list.mesh_packets;
          static std::atomic<std::uint32_t> s_mesh_logs{0U};
          if (s_mesh_logs.fetch_add(1U, std::memory_order_relaxed) < 16U) {
            std::fprintf(stderr, "[pm4-mesh] opcode=%#04x payload_dwords=%zu header=%#010x\n",
                         static_cast<unsigned>(opcode), payload.size(), header);
          }
        }
        if (trace_pm4) {
          static std::atomic<std::uint64_t> seen_unknown_opcodes[4]{};
          const std::uint64_t mask = 1ULL << (opcode & 63U);
          if ((seen_unknown_opcodes[opcode >> 6U].fetch_or(mask, std::memory_order_relaxed) & mask) == 0ULL) {
            std::fprintf(stderr,
                         "[pm4] unknown type3 opcode=%#04x payload_dwords=%zu header=%#010x\n",
                         static_cast<unsigned>(opcode), payload.size(), header);
          }
        }
        break;
      }
    }
  }

  if (persistent_state != nullptr) {
    persistent_state->current_clear_color = list.current_clear_color;
    persistent_state->user_data_sgprs = list.user_data_sgprs;
    persistent_state->vs_user_data = list.vs_user_data;
    persistent_state->ps_user_data = list.ps_user_data;
    persistent_state->gs_user_data = list.gs_user_data;
    persistent_state->cs_user_data = list.cs_user_data;
    persistent_state->vs_addr = list.vs_addr;
    persistent_state->gs_addr = list.gs_addr;
    persistent_state->ps_addr = list.ps_addr;
    persistent_state->vs_pgm_rsrc1 = list.vs_pgm_rsrc1;
    persistent_state->gs_pgm_rsrc1 = list.gs_pgm_rsrc1;
    persistent_state->gs_pgm_rsrc2 = list.gs_pgm_rsrc2;
    persistent_state->ge_max_output_per_subgroup = list.ge_max_output_per_subgroup;
    persistent_state->vgt_gs_max_vert_out = list.vgt_gs_max_vert_out;
    persistent_state->ge_ngg_subgrp_cntl = list.ge_ngg_subgrp_cntl;
    persistent_state->cs_addr = list.cs_addr;
    persistent_state->cb0_base = list.cb0_base;
    persistent_state->cb0_view = list.cb0_view;
    persistent_state->cb0_info = list.cb0_info;
    persistent_state->cb0_attrib = list.cb0_attrib;
    persistent_state->cb0_attrib2 = list.cb0_attrib2;
    persistent_state->cb0_attrib3 = list.cb0_attrib3;
    persistent_state->cb_target_mask = list.cb_target_mask;
    persistent_state->cb0_blend = list.cb0_blend;
    persistent_state->cb_color_control = list.cb_color_control;
    persistent_state->cb_blend_rgba = list.cb_blend_rgba;
    persistent_state->cb0_cmask_base = list.cb0_cmask_base;
    persistent_state->cb0_dcc_base = list.cb0_dcc_base;
    persistent_state->cb0_dcc_ctrl = list.cb0_dcc_ctrl;
    persistent_state->cb0_clear_word0 = list.cb0_clear_word0;
    persistent_state->cb0_clear_word1 = list.cb0_clear_word1;
    persistent_state->cb0_cmask = reg_state.cb0_cmask;
    persistent_state->cb0_dcc = reg_state.cb0_dcc;
    persistent_state->db_z_base = list.db_z_base;
    persistent_state->db_z_info = list.db_z_info;
    persistent_state->db_htile_base = list.db_htile_base;
    persistent_state->db_htile_surface = list.db_htile_surface;
    persistent_state->db_stencil_base = list.db_stencil_base;
    persistent_state->db_stencil_info = list.db_stencil_info;
    persistent_state->db_stencil_control = list.db_stencil_control;
    persistent_state->db_stencil_refmask = list.db_stencil_refmask;
    persistent_state->db_stencil_refmask_bf = list.db_stencil_refmask_bf;
    persistent_state->db_stencil_clear = list.db_stencil_clear;
    persistent_state->mrt = list.mrt;
    persistent_state->db_depth_control = list.db_depth_control;
    persistent_state->db_shader_control = list.db_shader_control;
    persistent_state->db_render_control = list.db_render_control;
    persistent_state->db_count_control = list.db_count_control;
    persistent_state->db_depth_size_xy = list.db_depth_size_xy;
    persistent_state->db_depth_clear = list.db_depth_clear;
    persistent_state->db_depth_bounds_min = list.db_depth_bounds_min;
    persistent_state->db_depth_bounds_max = list.db_depth_bounds_max;
    persistent_state->pa_cl_clip_cntl = list.pa_cl_clip_cntl;
    persistent_state->pa_su_sc_mode_cntl = list.pa_su_sc_mode_cntl;
    persistent_state->db_z = reg_state.db_z;
    persistent_state->db_s = reg_state.db_s;
    persistent_state->db_htile = reg_state.db_htile;
    persistent_state->vport_xscale = list.vport_xscale;
    persistent_state->vport_xoffset = list.vport_xoffset;
    persistent_state->vport_yscale = list.vport_yscale;
    persistent_state->vport_yoffset = list.vport_yoffset;
    persistent_state->vport_zscale = list.vport_zscale;
    persistent_state->vport_zoffset = list.vport_zoffset;
    persistent_state->vport_set = list.vport_set;
    persistent_state->scissor_tl = list.scissor_tl;
    persistent_state->scissor_br = list.scissor_br;
    persistent_state->cs_tg_x = list.cs_tg_x;
    persistent_state->cs_tg_y = list.cs_tg_y;
    persistent_state->cs_tg_z = list.cs_tg_z;
    persistent_state->cs_pgm_rsrc2 = list.cs_pgm_rsrc2;
    persistent_state->current_instances = current_instances;
    persistent_state->primitive_type = list.primitive_type;
    persistent_state->index_32bit = list.index_32bit;
    persistent_state->indirect_base = list.indirect_base;
    persistent_state->indirect_setbase_header = list.indirect_setbase_header;
    persistent_state->index_base = list.index_base;
    persistent_state->index_buffer_size = list.index_buffer_size;
    persistent_state->ps = reg_state.ps;
    persistent_state->vs = reg_state.vs;
    persistent_state->gs = reg_state.gs;
    persistent_state->cs = reg_state.cs;
    persistent_state->cb0 = reg_state.cb0;
  }

  return {};
}

std::expected<Pm4CommandList, Pm4Error>
process_pm4_stream(std::span<const std::uint32_t> dwords,
                   bool deref_indirect_tables,
                   Pm4RegisterState* persistent_state) noexcept {
  Pm4CommandList list;
  auto res = process_pm4_stream_into(dwords, deref_indirect_tables, persistent_state, list);
  if (!res.has_value()) {
    return std::unexpected(res.error());
  }
  return list;
}

void dump_pm4_unknown_opcodes(std::uint32_t flip) noexcept {
  std::string out = "[pm4-unknown] flip=" + std::to_string(flip) + " counts:";
  bool any = false;
  for (std::size_t op = 0; op < g_pm4_unknown_op_counts.size(); ++op) {
    const std::uint64_t c = g_pm4_unknown_op_counts[op].load(std::memory_order_relaxed);
    if (c != 0ULL) {
      char buf[40];
      std::snprintf(buf, sizeof(buf), " 0x%02zx=%llu", op, static_cast<unsigned long long>(c));
      out += buf;
      any = true;
    }
  }
  if (!any) out += " none";
  std::fprintf(stderr, "%s\n", out.c_str());
}

}  // namespace ps5::gpu_metal
