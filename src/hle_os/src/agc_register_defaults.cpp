#include "ps5/hle_os/agc_register_defaults.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace ps5::hle_os {
namespace {

// ---- grokie iter13 PS5_TRACE_LATE ring ----
struct LateEv {
  std::uint64_t seq = 0, addr = 0, val = 0, cur = 0;
  std::uint32_t op = 0, extra = 0, extra2 = 0, submit = 0;
};
constexpr std::size_t kLateRing = 1024;
std::atomic<bool> g_late_armed{false};
std::atomic<std::uint64_t> g_late_seq{0};
std::atomic<std::uint32_t> g_late_submit{0};
std::array<LateEv, kLateRing> g_late_ring{};
std::array<std::atomic<std::uint32_t>, 256> g_late_ops{};
std::atomic<std::uint64_t> g_late_unsat_waits{0};
// iter13: sceAgcDcbEventWrite event-type histogram [ev][has_address] and last address per ev.
std::atomic<std::uint32_t> g_evw_hist[64][2];
std::atomic<std::uint64_t> g_evw_last_addr[64];
std::atomic<std::uint64_t> g_pipe_stat_dumps{0};

void late_push(std::uint32_t op, std::uint64_t addr, std::uint64_t val, std::uint64_t cur,
               std::uint32_t extra, std::uint32_t extra2) noexcept {
  const std::uint64_t seq = g_late_seq.fetch_add(1, std::memory_order_relaxed);
  LateEv& e = g_late_ring[seq % kLateRing];
  e.seq = seq;
  e.op = op;
  e.addr = addr;
  e.val = val;
  e.cur = cur;
  e.extra = extra;
  e.extra2 = extra2;
  e.submit = g_late_submit.load(std::memory_order_relaxed);
}

bool wait_reg_mem_satisfied(std::uint32_t func, std::uint32_t v, std::uint32_t ref) noexcept {
  switch (func & 7U) {
    case 0: return true;
    case 1: return v < ref;
    case 2: return v <= ref;
    case 3: return v == ref;
    case 4: return v != ref;
    case 5: return v >= ref;
    case 6: return v > ref;
    default: return true;
  }
}

struct ShaderSharp {
  std::uint16_t offset_dw : 15;
  std::uint16_t size : 1;
};

struct ShaderRegister {
  std::uint32_t offset;
  std::uint32_t value;
};

struct ShaderSpecialRegs {
  ShaderRegister ge_cntl;
  ShaderRegister vgt_shader_stages_en;
  std::uint32_t dispatch_modifier;
  std::uint16_t user_data_range_start;
  std::uint16_t user_data_range_end;
  std::uint64_t draw_modifier;
  ShaderRegister vgt_gs_out_prim_type;
  ShaderRegister ge_user_vgpr_en;
};
static_assert(offsetof(ShaderSpecialRegs, vgt_shader_stages_en) == 0x08U);
static_assert(offsetof(ShaderSpecialRegs, vgt_gs_out_prim_type) == 0x20U);
static_assert(offsetof(ShaderSpecialRegs, ge_user_vgpr_en) == 0x28U);

struct ShaderSemantic {
  std::uint32_t raw;
  [[nodiscard]] constexpr std::uint8_t semantic() const noexcept {
    return static_cast<std::uint8_t>(raw & 0xFFU);
  }
  [[nodiscard]] constexpr std::uint8_t hardware_mapping() const noexcept {
    return static_cast<std::uint8_t>((raw >> 8U) & 0xFFU);
  }
  [[nodiscard]] constexpr std::uint8_t is_f16() const noexcept {
    return static_cast<std::uint8_t>((raw >> 20U) & 0x3U);
  }
  [[nodiscard]] constexpr bool is_flat_shaded() const noexcept { return ((raw >> 22U) & 1U) != 0U; }
  [[nodiscard]] constexpr bool is_custom() const noexcept { return ((raw >> 24U) & 1U) != 0U; }
  [[nodiscard]] constexpr std::uint8_t default_value() const noexcept {
    return static_cast<std::uint8_t>((raw >> 28U) & 0x3U);
  }
  [[nodiscard]] constexpr std::uint8_t default_value_hi() const noexcept {
    return static_cast<std::uint8_t>((raw >> 30U) & 0x3U);
  }
};
static_assert(sizeof(ShaderSemantic) == 4U);

struct ShaderUserData {
  std::uint16_t* direct_resource_offset;
  ShaderSharp* sharp_resource_offset[4];
  std::uint16_t eud_size_dw;
  std::uint16_t srt_size_dw;
  std::uint16_t direct_resource_count;
  std::uint16_t sharp_resource_count[4];
};

struct Shader {
  std::uint32_t file_header;
  std::uint32_t version;
  ShaderUserData* user_data;
  const volatile void* code;
  ShaderRegister* cx_registers;
  ShaderRegister* sh_registers;
  ShaderSpecialRegs* specials;
  ShaderSemantic* input_semantics;
  ShaderSemantic* output_semantics;
  std::uint32_t header_size;
  std::uint32_t shader_size;
  std::uint32_t embedded_constant_buffer_size_dqw;
  std::uint32_t target;
  std::uint32_t num_input_semantics;
  std::uint16_t scratch_size_dw_per_thread;
  std::uint16_t num_output_semantics;
  std::uint16_t special_sizes_bytes;
  std::uint8_t type;
  std::uint8_t num_cx_registers;
  std::uint8_t num_sh_registers;
};
static_assert(offsetof(Shader, type) == 0x5AU);
static_assert(offsetof(Shader, num_sh_registers) == 0x5CU);

template <typename T>
void resolve_relative_ptr(T*& field) noexcept {
  if (field == nullptr) {
    return;
  }
  field = reinterpret_cast<T*>(reinterpret_cast<std::uintptr_t>(field) +
                               reinterpret_cast<std::uintptr_t>(&field));
}

bool program_addr_reg_offset(std::uint8_t type, std::uint32_t& lo_offset) noexcept {
  switch (type) {
    case 0U: lo_offset = 0x20CU; return true;  // Cs
    case 1U: lo_offset = 0x008U; return true;  // Ps
    case 2U: lo_offset = 0x0C8U; return true;  // Gs -> ES
    case 3U: lo_offset = 0x148U; return true;  // Hs -> LS
    case 6U: lo_offset = 0x088U; return true;  // GsBack
    case 7U: lo_offset = 0x108U; return true;  // HsBack
    default: return false;
  }
}

struct TypeIndex {
  std::uint32_t key;
  std::uint32_t bank_index;
};
static_assert(sizeof(TypeIndex) == 8U);

struct RegisterDefaults {
  ShaderRegister** tables[4];
  std::uint32_t register_counts[4];
  void* types;
  std::uint32_t count;
};
static_assert(offsetof(RegisterDefaults, types) == 0x30U);
static_assert(offsetof(RegisterDefaults, count) == 0x38U);

struct CompactBank {
  ShaderRegister* registers;
  std::uint32_t register_count;
  const std::uint16_t* offsets;
  std::uint32_t pointer_count;
};

struct CompactRegisterDefaults {
  CompactBank banks[4];
  std::uint32_t* types;
  std::uint32_t count;
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-braces"
#pragma clang diagnostic ignored "-Wunused-variable"
#include "agc_register_defaults_data.hpp"
#pragma clang diagnostic pop

struct Storage {
  RegisterDefaults defaults{};
  std::array<std::vector<ShaderRegister*>, 4> pointers;
  std::vector<TypeIndex> types;
  bool initialized = false;
};

std::mutex g_defaults_mutex;
std::array<std::array<std::array<Storage, 14>, 2>, 2> g_storage;

}  // namespace

void* get_agc_register_defaults(std::uint32_t version, bool internal,
                                bool compact_types) noexcept {
  if (version >= 14U) {
    version = 13U;
  }
  const auto* source = internal ? agcInternalRegDefaultsByVersion[version]
                                : agcPublicRegDefaultsByVersion[version];
  std::lock_guard lock(g_defaults_mutex);
  const std::size_t layout_idx = compact_types ? 0U : 1U;
  auto& dest = g_storage[internal ? 1U : 0U][layout_idx][version];
  if (!dest.initialized) {
    std::array<std::vector<ShaderRegister*>, 4> pointers;
    RegisterDefaults defaults{};
    for (std::size_t bank = 0U; bank < pointers.size(); ++bank) {
      const auto& input = source->banks[bank];
      auto& table = pointers[bank];
      table.reserve(input.pointer_count);
      for (std::uint32_t idx = 0U; idx < input.pointer_count; ++idx) {
        if (input.registers != nullptr && input.offsets != nullptr &&
            input.offsets[idx] < input.register_count) {
          table.push_back(input.registers + input.offsets[idx]);
        }
      }
      defaults.tables[bank] = table.empty() ? nullptr : table.data();
      defaults.register_counts[bank] = input.register_count;
    }
    std::vector<TypeIndex> types;
    if (!compact_types && source->types != nullptr) {
      types.reserve(source->count);
      for (std::uint32_t entry = 0U; entry < source->count; ++entry) {
        const std::uint32_t bank_idx = source->types[entry * 3U + 1U] & 0x3FFU;
        types.push_back({source->types[entry * 3U], bank_idx});
      }
      defaults.types = types.empty() ? nullptr : types.data();
    } else {
      defaults.types = source->types;
    }
    defaults.count = source->count;
    dest.pointers = std::move(pointers);
    dest.types = std::move(types);
    dest.defaults = defaults;
    dest.initialized = true;
  }
  return &dest.defaults;
}

std::int64_t agc_create_shader(std::uint64_t dst_ptr, std::uint64_t header_ptr,
                               std::uint64_t code_ptr) noexcept {
  if (dst_ptr == 0ULL || header_ptr == 0ULL || code_ptr == 0ULL) {
    return static_cast<std::int64_t>(0x8A6C0001U);
  }
  if ((code_ptr & 0xFFFF0000000000FFULL) != 0ULL) {
    return static_cast<std::int64_t>(0x8A6C0002U);
  }
  auto* h = reinterpret_cast<Shader*>(static_cast<std::uintptr_t>(header_ptr));
  if (h->file_header != 0x34333231U || h->version != 0x00000018U ||
      h->shader_size == 0U || (h->shader_size & 3U) != 0U) {
    return static_cast<std::int64_t>(0x8A6C0005U);
  }
  const std::uint64_t prev_base = reinterpret_cast<std::uintptr_t>(h->code);
  if (prev_base == 0ULL) {
    resolve_relative_ptr(h->cx_registers);
    resolve_relative_ptr(h->sh_registers);
    resolve_relative_ptr(h->user_data);
    resolve_relative_ptr(h->specials);
    resolve_relative_ptr(h->input_semantics);
    resolve_relative_ptr(h->output_semantics);
    if (h->user_data != nullptr) {
      resolve_relative_ptr(h->user_data->direct_resource_offset);
      for (auto*& sharp : h->user_data->sharp_resource_offset) {
        resolve_relative_ptr(sharp);
      }
    }
  }
  h->code = reinterpret_cast<const volatile void*>(static_cast<std::uintptr_t>(code_ptr));

  std::uint32_t lo_offset = 0U;
  if (program_addr_reg_offset(h->type, lo_offset) && h->sh_registers != nullptr) {
    for (std::uint32_t i = 0U; i + 1U < h->num_sh_registers; ++i) {
      if (h->sh_registers[i].offset == lo_offset &&
          h->sh_registers[i + 1U].offset == lo_offset + 1U) {
        const std::uint64_t patched =
            (static_cast<std::uint64_t>(h->sh_registers[i].value) << 8U) |
            ((static_cast<std::uint64_t>(h->sh_registers[i + 1U].value) & 0xFFU) << 40U);
        const std::uint64_t shader_off = patched >= prev_base ? (patched - prev_base) : 0ULL;
        const std::uint64_t addr = code_ptr + shader_off;
        h->sh_registers[i].value = static_cast<std::uint32_t>((addr >> 8U) & 0xFFFFFFFFU);
        h->sh_registers[i + 1U].value =
            (h->sh_registers[i + 1U].value & 0xFFFFFF00U) |
            static_cast<std::uint32_t>((addr >> 40U) & 0xFFU);
        break;
      }
    }
  }

  auto* dst = reinterpret_cast<Shader**>(static_cast<std::uintptr_t>(dst_ptr));
  *dst = h;
  return 0;
}

namespace {
constexpr std::int64_t kAgcErrInvalidArg = static_cast<std::int64_t>(0x8A6C0001U);
constexpr std::int64_t kAgcErrInvalidHalves = static_cast<std::int64_t>(0x8A6C0008U);
// ShaderBinaryType: 2 Gs, 3 Hs, 4 GsFront, 5 HsFront, 6 GsBack, 7 HsBack.
bool fused_halves_valid(const Shader* f, const Shader* b) noexcept {
  return (f->type == 4U && b->type == 6U) || (f->type == 5U && b->type == 7U);
}
ShaderRegister* find_reg(ShaderRegister* r, std::uint32_t n, std::uint32_t off) noexcept {
  for (std::uint32_t i = 0U; r != nullptr && i < n; ++i) {
    if (r[i].offset == off) return &r[i];
  }
  return nullptr;
}
}  // namespace

std::int64_t agc_get_fused_shader_size(std::uint64_t dst_ptr, std::uint64_t front_ptr,
                                       std::uint64_t back_ptr) noexcept {
  if (dst_ptr == 0ULL || front_ptr == 0ULL || back_ptr == 0ULL) return kAgcErrInvalidArg;
  const auto* f = reinterpret_cast<const Shader*>(static_cast<std::uintptr_t>(front_ptr));
  const auto* b = reinterpret_cast<const Shader*>(static_cast<std::uintptr_t>(back_ptr));
  if (!fused_halves_valid(f, b)) return kAgcErrInvalidHalves;
  const std::uint64_t out[2] = {
      static_cast<std::uint64_t>(b->num_sh_registers + f->num_sh_registers) * sizeof(ShaderRegister), 4ULL};
  std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(dst_ptr)), out, sizeof(out));
  return 0;
}

std::int64_t agc_fuse_shader_halves(std::uint64_t out_ptr, std::uint64_t front_ptr,
                                    std::uint64_t back_ptr, std::uint64_t scratch_ptr) noexcept {
  if (out_ptr == 0ULL || front_ptr == 0ULL || back_ptr == 0ULL) return kAgcErrInvalidArg;
  const auto* f = reinterpret_cast<const Shader*>(static_cast<std::uintptr_t>(front_ptr));
  const auto* b = reinterpret_cast<const Shader*>(static_cast<std::uintptr_t>(back_ptr));
  if (!fused_halves_valid(f, b)) return kAgcErrInvalidHalves;
  const bool gs = (f->type == 4U);
  Shader fused{};
  std::memcpy(&fused, b, sizeof(Shader));
  fused.type = gs ? 2U : 3U;
  if (scratch_ptr != 0ULL && b->sh_registers != nullptr && b->num_sh_registers != 0U) {
    auto* regs = reinterpret_cast<ShaderRegister*>(static_cast<std::uintptr_t>(scratch_ptr));
    std::memmove(regs, b->sh_registers, std::size_t{b->num_sh_registers} * sizeof(ShaderRegister));
    fused.sh_registers = regs;
    // Merged-stage resources: max VGPR blocks (RSRC1[5:0]) and front user-SGPR setup (RSRC2).
    const std::uint32_t rsrc1 = gs ? 0x08AU : 0x10AU;
    ShaderRegister* fr1 = find_reg(f->sh_registers, f->num_sh_registers, rsrc1);
    ShaderRegister* fr2 = find_reg(f->sh_registers, f->num_sh_registers, rsrc1 + 1U);
    ShaderRegister* r1 = find_reg(regs, fused.num_sh_registers, rsrc1);
    ShaderRegister* r2 = find_reg(regs, fused.num_sh_registers, rsrc1 + 1U);
    if (fr1 != nullptr && r1 != nullptr) {
      const std::uint32_t v = std::max(fr1->value & 0x3FU, r1->value & 0x3FU);
      r1->value = (r1->value & ~0x3FU) | v;
    }
    if (fr2 != nullptr && r2 != nullptr) {
      r2->value = (r2->value & 0xF7FFFFC1U) | (fr2->value & 0x0800003EU);
    }
    // The merged wave starts in the front half (ES for GS, LS for HS).
    const std::uint32_t lo = gs ? 0x0C8U : 0x148U;
    const std::uint64_t addr = reinterpret_cast<std::uintptr_t>(f->code);
    ShaderRegister* plo = find_reg(regs, fused.num_sh_registers, lo);
    ShaderRegister* phi = find_reg(regs, fused.num_sh_registers, lo + 1U);
    if (plo != nullptr && phi != nullptr && addr != 0ULL) {
      plo->value = static_cast<std::uint32_t>(addr >> 8U);
      phi->value = (phi->value & 0xFFFFFF00U) | static_cast<std::uint32_t>((addr >> 40U) & 0xFFU);
    }
  }
  std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(out_ptr)), &fused, sizeof(Shader));
  static std::atomic<std::uint32_t> s_logged{0};
  if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4U) {
    std::fprintf(stderr, "[agc-fuse] type=%u front=%#llx back=%#llx sh=%u cx=%u scratch=%#llx\n",
                 static_cast<unsigned>(f->type), static_cast<unsigned long long>(front_ptr),
                 static_cast<unsigned long long>(back_ptr), static_cast<unsigned>(fused.num_sh_registers),
                 static_cast<unsigned>(fused.num_cx_registers), static_cast<unsigned long long>(scratch_ptr));
  }
  return 0;
}

namespace {

constexpr std::uint32_t kRegSpiPsInputCntl0 = 0x191U;
constexpr std::uint32_t kRegVgtPrimitiveType = 0x242U;
constexpr std::uint32_t kRegVgtGsOutPrimType = 0x29BU;
constexpr std::uint32_t kRegVgtShaderStagesEn = 0x2D5U;

std::uint32_t prim_type_to_gs_out(std::uint32_t prim_type) noexcept {
  switch (prim_type & 0x1FU) {
    case 1U:  // PointList
      return 0U;
    case 2U:   // LineList
    case 3U:   // LineStrip
    case 10U:  // LineListAdj
    case 11U:  // LineStripAdj
    case 18U:  // LineLoop
      return 1U;
    case 7U:  // RectList
      return 3U;
    case 17U:  // RectListLegacy
      return 4U;
    default:  // TriList / TriStrip / TriFan / Patch / QuadList
      return 2U;
  }
}

}  // namespace

std::int64_t agc_create_interpolant_mapping(std::uint64_t regs_ptr, std::uint64_t gs_ptr,
                                            std::uint64_t ps_ptr, bool split_f16_hi,
                                            bool fill_tail) noexcept {
  if (regs_ptr == 0ULL || gs_ptr == 0ULL || ps_ptr == 0ULL) {
    return kAgcErrInvalidArg;
  }
  auto* regs = reinterpret_cast<ShaderRegister*>(static_cast<std::uintptr_t>(regs_ptr));
  const auto* gs = reinterpret_cast<const Shader*>(static_cast<std::uintptr_t>(gs_ptr));
  const auto* ps = reinterpret_cast<const Shader*>(static_cast<std::uintptr_t>(ps_ptr));

  const std::uint32_t ps_count =
      (ps->input_semantics != nullptr) ? std::min<std::uint32_t>(ps->num_input_semantics, 32U) : 0U;
  const std::uint32_t gs_count =
      (gs->output_semantics != nullptr) ? std::min<std::uint32_t>(gs->num_output_semantics, 32U) : 0U;

  for (std::uint32_t i = 0U; i < ps_count; ++i) {
    const ShaderSemantic ps_sem = ps->input_semantics[i];
    const std::uint32_t ps_word = ps_sem.raw;
    const std::uint8_t target_sem = ps_sem.semantic();

    const ShaderSemantic* matched_gs = nullptr;
    for (std::uint32_t j = 0U; j < gs_count; ++j) {
      if (gs->output_semantics[j].semantic() == target_sem) {
        matched_gs = &gs->output_semantics[j];
        break;
      }
    }

    std::uint32_t cntl = 0U;
    const std::uint8_t f16 = ps_sem.is_f16();
    if (f16 == 0U) {
      // Standard 32-bit interpolant.
      cntl |= static_cast<std::uint32_t>(ps_sem.default_value()) << 8U;
      if (matched_gs == nullptr || ps_sem.is_custom()) {
        cntl |= 0x20U;
      } else {
        cntl |= static_cast<std::uint32_t>(matched_gs->hardware_mapping() & 0x1FU);
      }
      if (ps_sem.is_flat_shaded() || ps_sem.is_custom()) {
        cntl |= 0x400U;
      }
    } else if (split_f16_hi && f16 == 2U) {
      // Split-f16 hi-only (_10000 variant).
      cntl |= ((ps_word << 4U) & 0x03000000U) | (static_cast<std::uint32_t>(ps_sem.default_value_hi()) << 21U);
      cntl |= 0x00080000U;
      cntl |= static_cast<std::uint32_t>(ps_sem.default_value_hi()) << 8U;
      if (matched_gs == nullptr || ((ps_word & matched_gs->raw & 0x00200000U) == 0U)) {
        cntl |= 0x20U;
      } else {
        cntl |= static_cast<std::uint32_t>(matched_gs->hardware_mapping() & 0x1FU);
        if ((ps_word & 0x01400000U) != 0U) {
          cntl |= 0x400U;
        }
      }
    } else {
      // F16 lo or lo+hi interpolant.
      cntl |= ((ps_word << 4U) & 0x03000000U) | (static_cast<std::uint32_t>(ps_sem.default_value_hi()) << 21U);
      cntl |= static_cast<std::uint32_t>(ps_sem.default_value()) << 8U;
      if (matched_gs == nullptr) {
        cntl |= 0x00180020U;
      } else {
        const std::uint32_t both = ps_word & matched_gs->raw;
        if ((both & 0x00100000U) == 0U) {
          cntl |= 0x00080000U;
        }
        if ((both & 0x00200000U) == 0U) {
          cntl |= 0x00100000U;
        }
        if ((both & 0x00300000U) == 0U) {
          cntl |= 0x20U;
        }
        cntl |= static_cast<std::uint32_t>(matched_gs->hardware_mapping() & 0x1FU);
        if ((ps_word & 0x01400000U) != 0U) {
          cntl |= 0x400U;
        }
      }
    }
    regs[i] = ShaderRegister{kRegSpiPsInputCntl0 + i, cntl};
  }

  if (fill_tail) {
    for (std::uint32_t i = ps_count; i < 32U; ++i) {
      regs[i] = ShaderRegister{kRegSpiPsInputCntl0 + i, i};
    }
  }

  static std::atomic<std::uint32_t> s_interp_logged{0};
  if (s_interp_logged.fetch_add(1U, std::memory_order_relaxed) < 4U) {
    const std::uint32_t written = fill_tail ? 32U : ps_count;
    const std::uint32_t c0 = (written > 0U) ? regs[0].value : 0U;
    const std::uint32_t c1 = (written > 1U) ? regs[1].value : 0U;
    const std::uint32_t c2 = (written > 2U) ? regs[2].value : 0U;
    const std::uint32_t c3 = (written > 3U) ? regs[3].value : 0U;
    std::fprintf(stderr,
                 "[agc-interp] ps_in=%u gs_out=%u c0=%#x c1=%#x c2=%#x c3=%#x split=%d tail=%d\n",
                 ps_count, gs_count, c0, c1, c2, c3, split_f16_hi ? 1 : 0, fill_tail ? 1 : 0);
  }
  return 0;
}

std::int64_t agc_create_prim_state(std::uint64_t cx_regs_ptr, std::uint64_t uc_regs_ptr,
                                   std::uint64_t hs_ptr, std::uint64_t gs_ptr,
                                   std::uint32_t prim_type) noexcept {
  if (gs_ptr == 0ULL) {
    return kAgcErrInvalidArg;
  }
  const auto* gs = reinterpret_cast<const Shader*>(static_cast<std::uintptr_t>(gs_ptr));
  const auto* hs =
      (hs_ptr != 0ULL) ? reinterpret_cast<const Shader*>(static_cast<std::uintptr_t>(hs_ptr)) : nullptr;
  if (gs->specials == nullptr) {
    return kAgcErrInvalidArg;
  }
  const ShaderSpecialRegs* gs_sp = gs->specials;
  const ShaderSpecialRegs* hs_sp = (hs != nullptr) ? hs->specials : nullptr;

  if (cx_regs_ptr != 0ULL) {
    auto* cx = reinterpret_cast<ShaderRegister*>(static_cast<std::uintptr_t>(cx_regs_ptr));
    ShaderRegister stages = gs_sp->vgt_shader_stages_en;
    if (stages.offset == 0U) {
      stages.offset = kRegVgtShaderStagesEn;
    }
    if (hs_sp != nullptr) {
      stages.value |= hs_sp->vgt_shader_stages_en.value;
    }
    cx[0] = stages;
    if ((stages.value & 0x20U) != 0U) {
      cx[1] = gs_sp->vgt_gs_out_prim_type;
      if (cx[1].offset == 0U) {
        cx[1].offset = kRegVgtGsOutPrimType;
      }
    } else if (hs_sp != nullptr) {
      cx[1] = hs_sp->vgt_gs_out_prim_type;
      if (cx[1].offset == 0U) {
        cx[1].offset = kRegVgtGsOutPrimType;
      }
    } else {
      cx[1] = ShaderRegister{kRegVgtGsOutPrimType, prim_type_to_gs_out(prim_type)};
    }
  }

  if (uc_regs_ptr != 0ULL) {
    auto* uc = reinterpret_cast<ShaderRegister*>(static_cast<std::uintptr_t>(uc_regs_ptr));
    uc[0] = gs_sp->ge_cntl;
    uc[1] = (hs_sp != nullptr) ? hs_sp->ge_user_vgpr_en : gs_sp->ge_user_vgpr_en;
    uc[2] = ShaderRegister{kRegVgtPrimitiveType, prim_type};
  }

  static std::atomic<std::uint32_t> s_prim_logged{0};
  if (s_prim_logged.fetch_add(1U, std::memory_order_relaxed) < 4U) {
    std::fprintf(stderr, "[agc-prim] prim=%u hs=%d stages=%#x gs_out=%#x\n", prim_type,
                 hs_sp != nullptr ? 1 : 0,
                 cx_regs_ptr != 0ULL
                     ? reinterpret_cast<const ShaderRegister*>(static_cast<std::uintptr_t>(cx_regs_ptr))[0].value
                     : 0U,
                 cx_regs_ptr != 0ULL
                     ? reinterpret_cast<const ShaderRegister*>(static_cast<std::uintptr_t>(cx_regs_ptr))[1].value
                     : 0U);
  }
  return 0;
}

std::int64_t agc_update_prim_state(std::uint64_t cx_regs_ptr, std::uint64_t uc_regs_ptr,
                                   std::uint32_t prim_type) noexcept {
  if (cx_regs_ptr != 0ULL) {
    auto* cx = reinterpret_cast<ShaderRegister*>(static_cast<std::uintptr_t>(cx_regs_ptr));
    if ((cx[0].value & 0x24U) == 0U) {
      cx[1].value = (cx[1].value & ~0x7U) | (prim_type_to_gs_out(prim_type) & 0x7U);
    }
  }
  if (uc_regs_ptr != 0ULL) {
    auto* uc = reinterpret_cast<ShaderRegister*>(static_cast<std::uintptr_t>(uc_regs_ptr));
    uc[2].value = (uc[2].value & ~0x1FU) | (prim_type & 0x1FU);
  }
  return 0;
}

namespace {

struct AgcCommandBuffer {
  using Callback = bool (*)(AgcCommandBuffer*, std::uint32_t, void*);
  std::uint32_t* bottom;
  std::uint32_t* top;
  std::uint32_t* cursor_up;
  std::uint32_t* cursor_down;
  Callback callback;
  void* user_data;
  std::uint32_t reserved_dw;
};

constexpr std::uint32_t pm4_type3_header(std::uint32_t opcode, std::uint32_t count) noexcept {
  return 0xC0000000U | (((count - 2U) & 0x3FFFU) << 16U) | ((opcode & 0xFFU) << 8U);
}

std::atomic<AgcCbCallbackHook> g_agc_cb_callback_hook{nullptr};
std::atomic<void*> g_agc_cb_callback_user_data{nullptr};

std::uint32_t* cb_allocate(AgcCommandBuffer* cb, std::uint32_t count) noexcept {
  if (cb == nullptr || count == 0U) {
    return nullptr;
  }
  auto has_space = [&](std::uintptr_t& up_out, std::uintptr_t& down_out) -> bool {
    up_out = reinterpret_cast<std::uintptr_t>(cb->cursor_up);
    down_out = cb->cursor_down != nullptr ? reinterpret_cast<std::uintptr_t>(cb->cursor_down)
                                          : reinterpret_cast<std::uintptr_t>(cb->top);
    return up_out != 0U && down_out >= up_out &&
           ((down_out - up_out) / sizeof(std::uint32_t)) >= count + cb->reserved_dw;
  };
  std::uintptr_t up = 0U;
  std::uintptr_t down = 0U;
  if (!has_space(up, down)) {
    if (cb->callback == nullptr || cb->reserved_dw > UINT32_MAX - count) {
      return nullptr;
    }
    bool grew = false;
#if defined(__x86_64__)
    grew = cb->callback(cb, count + cb->reserved_dw, cb->user_data);
#else
    if (const auto hook = g_agc_cb_callback_hook.load(std::memory_order_acquire); hook != nullptr) {
      grew = hook(g_agc_cb_callback_user_data.load(std::memory_order_acquire),
                  reinterpret_cast<std::uintptr_t>(cb->callback),
                  reinterpret_cast<std::uintptr_t>(cb),
                  count + cb->reserved_dw,
                  reinterpret_cast<std::uintptr_t>(cb->user_data));
    }
#endif
    if (!grew || !has_space(up, down)) {
      return nullptr;
    }
  }
  std::uint32_t* packet = cb->cursor_up;
  cb->cursor_up += count;
  return packet;
}

}  // namespace

std::int64_t agc_get_data_packet_payload_address(std::uint64_t out_addr_ptr,
                                                 std::uint64_t cmd_ptr,
                                                 std::int32_t type) noexcept {
  if (out_addr_ptr == 0ULL || cmd_ptr == 0ULL) {
    return static_cast<std::int64_t>(0x8A6C0001U);
  }
  auto* cmd = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(cmd_ptr));
  std::uint32_t* payload = nullptr;
  if (type != 0) {
    payload = cmd + 2;
  } else {
    const std::uint32_t header = cmd[0];
    payload = ((~header) & 0x3FFF0000U) != 0U ? (cmd + 1) : nullptr;
  }
  auto* dst = reinterpret_cast<std::uint32_t**>(static_cast<std::uintptr_t>(out_addr_ptr));
  *dst = payload;
  return 0;
}

std::uint64_t agc_cb_alloc_nop(std::uint64_t cb_ptr, std::uint32_t dword_count) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  if (cb == nullptr) {
    return 0ULL;
  }
  if (dword_count == 0U) {
    return reinterpret_cast<std::uintptr_t>(cb->cursor_up);
  }
  std::uint32_t* packet = cb_allocate(cb, dword_count);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = dword_count == 1U ? 0xFFFF1000U : pm4_type3_header(0x10U, dword_count);
  for (std::uint32_t i = 1U; i < dword_count; ++i) {
    packet[i] = 0U;
  }
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_cb_set_register_range_direct(std::uint64_t cb_ptr, std::uint32_t opcode,
                                               std::uint32_t offset, std::uint64_t values_ptr,
                                               std::uint32_t num_values) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  const std::uint32_t count = num_values + 2U;
  std::uint32_t* packet = cb_allocate(cb, count);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(opcode, count);
  packet[1] = offset & 0xFFFFU;
  if (num_values != 0U) {
    if (values_ptr != 0ULL) {
      std::memcpy(packet + 2, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(values_ptr)),
                  static_cast<std::size_t>(num_values) * sizeof(std::uint32_t));
    } else {
      std::memset(packet + 2, 0, static_cast<std::size_t>(num_values) * sizeof(std::uint32_t));
    }
  }
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_cb_set_indirect_registers(std::uint64_t cb_ptr, std::uint32_t opcode,
                                            std::uint64_t regs_ptr,
                                            std::uint32_t num_regs) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 5U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(opcode, 5U);
  packet[1] = static_cast<std::uint32_t>(regs_ptr) & ~3U;
  packet[2] = static_cast<std::uint32_t>(regs_ptr >> 32U);
  packet[3] = 0x80000000U;
  packet[4] = num_regs & 0x3FFFU;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::int64_t agc_patch_indirect_registers_addr(std::uint64_t cmd_ptr,
                                               std::uint64_t regs_ptr) noexcept {
  if (cmd_ptr == 0ULL) {
    return static_cast<std::int64_t>(0x8A6C0001U);
  }
  auto* packet = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(cmd_ptr));
  packet[1] = static_cast<std::uint32_t>(regs_ptr);
  packet[2] = static_cast<std::uint32_t>(regs_ptr >> 32U);
  return 0;
}

std::int64_t agc_patch_indirect_registers_count(std::uint64_t cmd_ptr, std::uint32_t num_regs,
                                                bool accumulate) noexcept {
  if (cmd_ptr == 0ULL) {
    return static_cast<std::int64_t>(0x8A6C0001U);
  }
  auto* packet = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(cmd_ptr));
  if (accumulate) {
    packet[4] = (packet[4] + num_regs) & 0x3FFFU;
  } else {
    packet[4] = num_regs & 0x3FFFU;
  }
  return 0;
}

std::uint64_t agc_cb_dispatch(std::uint64_t cb_ptr, std::uint32_t gx, std::uint32_t gy,
                              std::uint32_t gz, std::uint32_t modifier) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 5U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x15U, 5U);
  packet[1] = gx;
  packet[2] = gy;
  packet[3] = gz;
  packet[4] = (modifier & 0xA038U) | 0x41U;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_cb_release_mem(std::uint64_t cb_ptr, std::uint8_t action,
                                 std::uint16_t gcr_control, std::uint8_t dst,
                                 std::uint8_t cache_policy, std::uint64_t address,
                                 std::uint8_t data_select, std::uint64_t data) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 8U);
  if (packet == nullptr) {
    return 0ULL;
  }
  std::uint32_t control = gcr_control & 0xFFFU;
  if ((control & 0x300U) == 0x100U) {
    control |= 0x200U;
  }
  const std::uint32_t event_index = action >= 0x2FU ? 6U : 5U;
  packet[0] = pm4_type3_header(0x49U, 8U);
  packet[1] = (action & 0x3FU) | (event_index << 8U) | (control << 12U) |
              ((static_cast<std::uint32_t>(cache_policy) & 3U) << 25U);
  packet[2] = ((static_cast<std::uint32_t>(dst) & 1U) << 16U) |
              ((static_cast<std::uint32_t>(data_select) & 7U) << 29U);
  packet[3] = static_cast<std::uint32_t>(address);
  packet[4] = static_cast<std::uint32_t>(address >> 32U);
  packet[5] = static_cast<std::uint32_t>(data);
  packet[6] = static_cast<std::uint32_t>(data >> 32U);
  packet[7] = 0U;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_write_data(std::uint64_t cb_ptr, std::uint8_t dst,
                                 std::uint8_t cache_policy, std::uint64_t address,
                                 std::uint64_t data_ptr, std::uint32_t num_dwords,
                                 std::uint8_t increment,
                                 std::uint8_t write_confirm) noexcept {
  if (cb_ptr == 0ULL || data_ptr == 0ULL || num_dwords == 0U || num_dwords > 0x3FFDU) {
    return 0ULL;
  }
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, num_dwords + 4U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint32_t destination =
      ((static_cast<std::uint32_t>(dst) & 1U) << 30U) |
      ((static_cast<std::uint32_t>(dst) & 0x1EU) << 7U);
  packet[0] = pm4_type3_header(0x37U, num_dwords + 4U);
  packet[1] = destination |
              ((static_cast<std::uint32_t>(increment) & 1U) << 16U) |
              ((static_cast<std::uint32_t>(write_confirm) & 1U) << 20U) |
              ((static_cast<std::uint32_t>(cache_policy) & 3U) << 25U);
  packet[2] = static_cast<std::uint32_t>(address);
  packet[3] = static_cast<std::uint32_t>(address >> 32U);
  std::memcpy(packet + 4U, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(data_ptr)),
              static_cast<std::size_t>(num_dwords) * sizeof(std::uint32_t));
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_acb_write_data(std::uint64_t cb_ptr, std::uint8_t dst,
                                 std::uint8_t cache_policy, std::uint64_t address,
                                 std::uint64_t data_ptr, std::uint32_t num_dwords,
                                 std::uint8_t increment,
                                 std::uint8_t write_confirm) noexcept {
  if (cb_ptr == 0ULL || data_ptr == 0ULL || num_dwords == 0U || num_dwords > 0x3FFDU) {
    return 0ULL;
  }
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, num_dwords + 4U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint32_t destination = (static_cast<std::uint32_t>(dst) & 0xFU) << 8U;
  packet[0] = pm4_type3_header(0x37U, num_dwords + 4U);
  packet[1] = destination |
              ((static_cast<std::uint32_t>(increment) & 1U) << 16U) |
              ((static_cast<std::uint32_t>(write_confirm) & 1U) << 20U) |
              ((static_cast<std::uint32_t>(cache_policy) & 3U) << 25U);
  packet[2] = static_cast<std::uint32_t>(address);
  packet[3] = static_cast<std::uint32_t>(address >> 32U);
  std::memcpy(packet + 4U, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(data_ptr)),
              static_cast<std::size_t>(num_dwords) * sizeof(std::uint32_t));
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_event_write(std::uint64_t cb_ptr, std::uint8_t event_type,
                                  std::uint64_t address) noexcept {
  if (cb_ptr == 0ULL) {
    return 0ULL;
  }
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  const std::uint8_t ev = static_cast<std::uint8_t>(event_type & 0x3FU);
  g_evw_hist[ev][address != 0ULL ? 1 : 0].fetch_add(1U, std::memory_order_relaxed);
  if (address != 0ULL) g_evw_last_addr[ev].store(address, std::memory_order_relaxed);
  if ((ev & 0xFEU) == 0x38U || (ev == 0x15U && address != 0ULL)) {
    std::uint32_t* packet = cb_allocate(cb, 4U);
    if (packet == nullptr) {
      return 0ULL;
    }
    packet[0] = pm4_type3_header(0x46U, 4U);
    packet[1] = 0x100U | ev;
    packet[2] = static_cast<std::uint32_t>(address);
    packet[3] = static_cast<std::uint32_t>(address >> 32U);
    return reinterpret_cast<std::uintptr_t>(packet);
  }
  std::uint32_t* packet = cb_allocate(cb, 2U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint32_t event_index = (ev == 7U || ev == 15U || ev == 16U) ? 0x400U : 0U;
  packet[0] = pm4_type3_header(0x46U, 2U);
  packet[1] = event_index | ev;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_acb_event_write(std::uint64_t cb_ptr, std::uint8_t event_type,
                                  std::uint64_t /*address*/) noexcept {
  if (cb_ptr == 0ULL) {
    return 0ULL;
  }
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 2U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint8_t ev = static_cast<std::uint8_t>(event_type & 0x3FU);
  packet[0] = pm4_type3_header(0x46U, 2U);
  packet[1] = static_cast<std::uint32_t>(ev) | (ev == 7U ? 0x400U : 0U);
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::int64_t agc_queue_eop_patch_address(std::uint64_t cmd_ptr,
                                         std::uint64_t address) noexcept {
  if (cmd_ptr == 0ULL) {
    return static_cast<std::int64_t>(0x8A6C0001U);
  }
  auto* cmd = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(cmd_ptr));
  const std::uint32_t opcode = (cmd[0] >> 8U) & 0xFFU;
  if (opcode == 0x49U) {
    cmd[3] = static_cast<std::uint32_t>(address);
    cmd[4] = static_cast<std::uint32_t>(address >> 32U);
  } else if (opcode == 0x47U) {
    cmd[2] = static_cast<std::uint32_t>(address);
    cmd[3] = (cmd[3] & 0xFFFF0000U) | (static_cast<std::uint32_t>(address >> 32U) & 0xFFFFU);
  }
  return 0;
}

std::int64_t agc_write_data_patch_address(std::uint64_t cmd_ptr,
                                          std::uint64_t address) noexcept {
  if (cmd_ptr == 0ULL) {
    return static_cast<std::int64_t>(0x8A6C0001U);
  }
  auto* cmd = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(cmd_ptr));
  if (((cmd[0] >> 8U) & 0xFFU) != 0x37U) {
    return static_cast<std::int64_t>(0x8A6C000CU);
  }
  cmd[2] = static_cast<std::uint32_t>(address);
  cmd[3] = static_cast<std::uint32_t>(address >> 32U);
  return 0;
}

std::uint64_t agc_cb_wait_reg_mem(std::uint64_t cb_ptr, bool compute, std::uint8_t size,
                                  std::uint8_t compare_fn, std::uint8_t operation,
                                  std::uint8_t cache_policy, std::uint64_t address,
                                  std::uint64_t reference, std::uint64_t mask,
                                  std::uint32_t poll_cycles) noexcept {
  if (cb_ptr == 0ULL || size > 1U) {
    return 0ULL;
  }
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  const std::uint32_t wait_size = (size == 0U) ? 7U : 9U;
  const std::uint32_t tag_flags = compute ? 0U : 4U;
  std::uint32_t* packet = cb_allocate(cb, wait_size + 7U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x79U, 4U) | tag_flags;
  packet[1] = 0x342U;
  packet[2] = ((size == 0U) ? 0xC8010000U : 0xC8020000U) |
              (static_cast<std::uint32_t>(address >> 32U) & 0xFFFFU);
  packet[3] = static_cast<std::uint32_t>(address);
  std::uint32_t* wait = packet + 4U;
  wait[0] = pm4_type3_header(size == 0U ? 0x3CU : 0x93U, wait_size);
  const std::uint32_t op_bits = (size == 0U)
                                    ? (((operation & 3U) << 8U) | ((operation & 0xCU) << 4U))
                                    : (((operation & 1U) << 8U) | ((operation & 6U) << 5U));
  wait[1] = 0x10U | (compare_fn & 7U) | op_bits |
            ((static_cast<std::uint32_t>(cache_policy) & 3U) << 25U);
  wait[2] = static_cast<std::uint32_t>(address) & (size == 0U ? ~0U : ~7U);
  wait[3] = static_cast<std::uint32_t>(address >> 32U);
  wait[4] = static_cast<std::uint32_t>(reference);
  if (size == 0U) {
    wait[5] = static_cast<std::uint32_t>(mask);
  } else {
    wait[5] = static_cast<std::uint32_t>(reference >> 32U);
    wait[6] = static_cast<std::uint32_t>(mask);
    wait[7] = static_cast<std::uint32_t>(mask >> 32U);
  }
  wait[wait_size - 1U] = poll_cycles >> 4U;
  wait[wait_size] = pm4_type3_header(0x79U, 3U) | tag_flags;
  wait[wait_size + 1U] = 0x342U;
  wait[wait_size + 2U] = 0xC8000000U;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::int64_t agc_wait_reg_mem_patch_address(std::uint64_t cmd_ptr,
                                            std::uint64_t address) noexcept {
  if (cmd_ptr == 0ULL) {
    return static_cast<std::int64_t>(0x8A6C0001U);
  }
  auto* cmd = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(cmd_ptr));
  const std::uint32_t tag = cmd[2] & 0xFFFF0000U;
  if (tag != 0xC8010000U && tag != 0xC8020000U) {
    return static_cast<std::int64_t>(0x8A6C000CU);
  }
  auto* wait = cmd + 4U;
  const bool is_32 = ((wait[0] >> 8U) & 0xFFU) == 0x3CU;
  const std::uint32_t low_mask = is_32 ? 3U : 7U;
  cmd[2] = (cmd[2] & 0xFFFF0000U) | (static_cast<std::uint32_t>(address >> 32U) & 0xFFFFU);
  cmd[3] = static_cast<std::uint32_t>(address);
  wait[2] = (static_cast<std::uint32_t>(address) & ~low_mask) | (wait[2] & low_mask);
  wait[3] = (static_cast<std::uint32_t>(address >> 32U) & 0x3FFFFU) | (wait[3] & 0xFFFC0000U);
  return 0;
}

std::uint64_t agc_cb_dma_data(std::uint64_t cb_ptr, bool compute, std::uint8_t dst,
                              std::uint8_t dst_cache_policy, std::uint64_t dst_address,
                              std::uint8_t src, std::uint8_t src_cache_policy,
                              std::uint64_t src_address, std::uint32_t num_bytes,
                              std::uint8_t wait_for_previous,
                              std::uint8_t write_confirm) noexcept {
  if (cb_ptr == 0ULL) {
    return 0ULL;
  }
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 7U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint32_t d = dst & 0xFU;
  const std::uint32_t s = src & 0xFU;
  const std::uint32_t control = ((static_cast<std::uint32_t>(src_cache_policy) & 3U) << 13U) |
                                ((d & 3U) << 20U) |
                                ((static_cast<std::uint32_t>(dst_cache_policy) & 3U) << 25U) |
                                ((s & 3U) << 29U);
  const std::uint32_t command = (num_bytes & 0x3FFFFFFU) |
                                ((s & 4U) << 24U) | ((d & 4U) << 25U) |
                                ((s & 8U) << 25U) | ((d & 8U) << 26U) |
                                ((static_cast<std::uint32_t>(wait_for_previous) & 1U) << 30U) |
                                ((static_cast<std::uint32_t>(write_confirm) & 1U) << 31U);
  (void)compute;
  packet[0] = pm4_type3_header(0x50U, 7U);
  packet[1] = control;
  packet[2] = static_cast<std::uint32_t>(src_address);
  packet[3] = static_cast<std::uint32_t>(src_address >> 32U);
  packet[4] = static_cast<std::uint32_t>(dst_address);
  packet[5] = static_cast<std::uint32_t>(dst_address >> 32U);
  packet[6] = command;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_cb_set_sh_registers_direct(std::uint64_t cb_ptr,
                                             std::uint64_t regs_ptr,
                                             std::uint32_t num_regs) noexcept {
  struct ShaderRegisterPair {
    std::uint32_t offset;
    std::uint32_t value;
  };
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  if (cb == nullptr || num_regs == 0U || regs_ptr == 0ULL) {
    return 0ULL;
  }
  const auto* regs =
      reinterpret_cast<const volatile ShaderRegisterPair*>(static_cast<std::uintptr_t>(regs_ptr));
  std::uint32_t* first_packet = nullptr;
  std::uint32_t idx = 0U;
  while (idx < num_regs) {
    const std::uint32_t base_off = regs[idx].offset & 0xFFFFU;
    std::uint32_t run = 1U;
    while (idx + run < num_regs && (regs[idx + run].offset & 0xFFFFU) == base_off + run &&
           run < 0x3FFDU) {
      ++run;
    }
    std::uint32_t* packet = cb_allocate(cb, run + 2U);
    if (packet == nullptr) {
      return 0ULL;
    }
    if (first_packet == nullptr) {
      first_packet = packet;
    }
    packet[0] = pm4_type3_header(0x76U, run + 2U);
    packet[1] = base_off;
    for (std::uint32_t j = 0U; j < run; ++j) {
      packet[2U + j] = regs[idx + j].value;
    }
    idx += run;
  }
  return reinterpret_cast<std::uintptr_t>(first_packet);
}

std::uint64_t agc_dcb_draw_index_auto(std::uint64_t cb_ptr,
                                      std::uint32_t index_count,
                                      std::uint64_t modifier) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 3U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint32_t initiator = static_cast<std::uint32_t>(modifier >> 32U) | 0x2U;
  packet[0] = pm4_type3_header(0x2DU, 3U);
  packet[1] = index_count;
  packet[2] = initiator;
  return reinterpret_cast<std::uintptr_t>(packet);
}

namespace {

std::uint32_t agc_draw_sgpr_base(std::uint64_t modifier) noexcept {
  const std::uint32_t stage = static_cast<std::uint32_t>(modifier) >> 29U;
  return (stage == 3U || stage == 5U) ? 0x10CU : 0x8CU;
}

std::uint32_t agc_draw_initiator(std::uint64_t modifier, bool indexed) noexcept {
  const std::uint32_t flags =
      (modifier & 0x100000000ULL) != 0ULL ? 0U : static_cast<std::uint32_t>((modifier >> 3U) & 0x20U);
  return flags | (indexed ? 0U : 2U);
}

std::uint64_t agc_draw_patch_offsets(std::uint64_t modifier) noexcept {
  const std::uint32_t base = agc_draw_sgpr_base(modifier);
  const std::uint32_t vertex =
      (modifier & 1ULL) != 0ULL ? base + static_cast<std::uint32_t>((modifier >> 9U) & 0x1FU) : 0x280U;
  const std::uint32_t instance =
      (modifier & 4ULL) != 0ULL ? base + static_cast<std::uint32_t>((modifier >> 19U) & 0x1FU) : 0x280U;
  return static_cast<std::uint64_t>(vertex) | (static_cast<std::uint64_t>(instance) << 32U);
}

std::uint32_t agc_draw_index_location(std::uint64_t modifier) noexcept {
  return (modifier & 8ULL) != 0ULL
             ? agc_draw_sgpr_base(modifier) + static_cast<std::uint32_t>((modifier >> 24U) & 0x1FU)
             : 0x280U;
}

}  // namespace

std::uint64_t agc_dcb_draw_index(std::uint64_t cb_ptr,
                                 std::uint32_t index_count,
                                 std::uint64_t index_addr,
                                 std::uint64_t modifier) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 6U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint32_t initiator = agc_draw_initiator(modifier, true);
  packet[0] = pm4_type3_header(0x27U, 6U);
  packet[1] = index_count;
  packet[2] = static_cast<std::uint32_t>(index_addr);
  packet[3] = static_cast<std::uint32_t>(index_addr >> 32U);
  packet[4] = index_count;
  packet[5] = initiator;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_draw_index_offset(std::uint64_t cb_ptr,
                                        std::uint32_t index_offset,
                                        std::uint32_t index_count,
                                        std::uint64_t modifier) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 5U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x35U, 5U);
  packet[1] = index_count == 0U ? 1U : index_count;
  packet[2] = index_offset;
  packet[3] = index_count;
  packet[4] = agc_draw_initiator(modifier, true);
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_set_index_buffer(std::uint64_t cb_ptr,
                                       std::uint64_t index_addr) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 3U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x26U, 3U);
  packet[1] = static_cast<std::uint32_t>(index_addr) & ~1U;
  packet[2] = static_cast<std::uint32_t>(index_addr >> 32U);
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_set_index_count(std::uint64_t cb_ptr,
                                      std::uint32_t index_count) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 2U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x13U, 2U);
  packet[1] = index_count;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_set_index_size(std::uint64_t cb_ptr,
                                     std::uint8_t index_size,
                                     std::uint8_t cache_policy) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 3U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x7AU, 3U);
  packet[1] = 0x20000243U;
  packet[2] = 0x400U | (static_cast<std::uint32_t>(index_size) & 3U) |
              ((static_cast<std::uint32_t>(cache_policy) & 3U) << 6U);
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_set_base_indirect_args(std::uint64_t cb_ptr,
                                             std::uint32_t shader_type,
                                             std::uint64_t indirect_base_addr) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 4U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x11U, 4U) | ((shader_type & 1U) << 1U);
  packet[1] = 1U;
  packet[2] = static_cast<std::uint32_t>(indirect_base_addr) & ~6U;
  packet[3] = static_cast<std::uint32_t>(indirect_base_addr >> 32U);
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_draw_indirect(std::uint64_t cb_ptr,
                                    std::uint32_t data_offset_bytes,
                                    std::uint64_t modifier) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 5U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint64_t offsets = agc_draw_patch_offsets(modifier);
  packet[0] = pm4_type3_header(0x24U, 5U);
  packet[1] = data_offset_bytes;
  packet[2] = static_cast<std::uint32_t>(offsets);
  packet[3] = static_cast<std::uint32_t>(offsets >> 32U);
  packet[4] = agc_draw_initiator(modifier, false);
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_draw_index_indirect(std::uint64_t cb_ptr,
                                          std::uint32_t data_offset_bytes,
                                          std::uint64_t modifier) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 5U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint64_t offsets = agc_draw_patch_offsets(modifier);
  packet[0] = pm4_type3_header(0x25U, 5U);
  packet[1] = data_offset_bytes;
  packet[2] = static_cast<std::uint32_t>(offsets);
  packet[3] = static_cast<std::uint32_t>(offsets >> 32U);
  packet[4] = agc_draw_initiator(modifier, true);
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_draw_indirect_multi(std::uint64_t cb_ptr,
                                          std::uint32_t data_offset_bytes,
                                          std::uint32_t count_indirect,
                                          std::uint32_t max_count_or_count,
                                          std::uint64_t count_addr,
                                          std::uint32_t stride_bytes,
                                          std::uint64_t modifier) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 16U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint64_t offsets = agc_draw_patch_offsets(modifier);
  const std::uint32_t low = static_cast<std::uint32_t>(modifier);
  const std::uint32_t control = agc_draw_index_location(modifier) | ((low & 0x10U) << 23U) |
                                ((count_indirect & 1U) << 30U) | ((low & 8U) << 28U);
  packet[0] = pm4_type3_header(0x79U, 3U) | 4U;
  packet[1] = 0x342U;
  packet[2] = 0xC6000008U;
  packet[3] = pm4_type3_header(0x2CU, 10U);
  packet[4] = data_offset_bytes;
  packet[5] = static_cast<std::uint32_t>(offsets);
  packet[6] = static_cast<std::uint32_t>(offsets >> 32U);
  packet[7] = control;
  packet[8] = max_count_or_count;
  packet[9] = static_cast<std::uint32_t>(count_addr);
  packet[10] = static_cast<std::uint32_t>(count_addr >> 32U);
  packet[11] = stride_bytes;
  packet[12] = agc_draw_initiator(modifier, false);
  packet[13] = pm4_type3_header(0x79U, 3U) | 4U;
  packet[14] = 0x342U;
  packet[15] = 0xC6000000U;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_draw_index_indirect_multi(std::uint64_t cb_ptr,
                                                std::uint32_t data_offset_bytes,
                                                std::uint32_t count_indirect,
                                                std::uint32_t max_count_or_count,
                                                std::uint64_t count_addr,
                                                std::uint32_t stride_bytes,
                                                std::uint64_t modifier) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 16U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const std::uint64_t offsets = agc_draw_patch_offsets(modifier);
  const std::uint32_t low = static_cast<std::uint32_t>(modifier);
  const std::uint32_t control = agc_draw_index_location(modifier) | ((low & 0x10U) << 23U) |
                                ((count_indirect & 1U) << 30U) | ((low & 8U) << 28U);
  packet[0] = pm4_type3_header(0x79U, 3U) | 4U;
  packet[1] = 0x342U;
  packet[2] = 0xC6000005U;
  packet[3] = pm4_type3_header(0x38U, 10U);
  packet[4] = data_offset_bytes;
  packet[5] = static_cast<std::uint32_t>(offsets);
  packet[6] = static_cast<std::uint32_t>(offsets >> 32U);
  packet[7] = control;
  packet[8] = max_count_or_count;
  packet[9] = static_cast<std::uint32_t>(count_addr);
  packet[10] = static_cast<std::uint32_t>(count_addr >> 32U);
  packet[11] = stride_bytes;
  packet[12] = agc_draw_initiator(modifier, true);
  packet[13] = pm4_type3_header(0x79U, 3U) | 4U;
  packet[14] = 0x342U;
  packet[15] = 0xC6000000U;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_set_num_instances(std::uint64_t cb_ptr,
                                        std::uint32_t num_instances) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 2U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x2FU, 2U);
  packet[1] = num_instances;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_dispatch_indirect(std::uint64_t cb_ptr,
                                          std::uint32_t data_offset_bytes,
                                          std::uint32_t flags) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 3U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x16U, 3U);
  packet[1] = data_offset_bytes;
  packet[2] = flags | 0x41U;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_acb_dispatch_indirect_ptr(std::uint64_t cb_ptr,
                                            std::uint64_t args_ptr,
                                            std::uint32_t flags) noexcept {
  static std::atomic<std::uint32_t> s_logs{0};
  if (s_logs.fetch_add(1U, std::memory_order_relaxed) < 24U) {
    std::fprintf(stderr, "[agc-acb-disp-ind] cb=%#llx args_ptr=%#llx flags=%#x\n",
                 static_cast<unsigned long long>(cb_ptr), static_cast<unsigned long long>(args_ptr), flags);
  }
  if (args_ptr <= 0xFFFFFFFFULL) {
    return agc_dcb_dispatch_indirect(cb_ptr, static_cast<std::uint32_t>(args_ptr), flags);
  }
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 4U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = pm4_type3_header(0x16U, 4U);
  packet[1] = static_cast<std::uint32_t>(args_ptr);
  packet[2] = static_cast<std::uint32_t>(args_ptr >> 32U);
  packet[3] = flags | 0x41U;
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_set_flip(std::uint64_t cb_ptr,
                               std::uint32_t video_out_handle,
                               std::int32_t display_buffer_index,
                               std::uint32_t flip_mode,
                               std::int64_t flip_arg) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 6U);
  if (packet == nullptr) {
    return 0ULL;
  }
  const auto arg_bits = static_cast<std::uint64_t>(flip_arg);
  packet[0] = 0xC004105CU;
  packet[1] = video_out_handle;
  packet[2] = static_cast<std::uint32_t>(display_buffer_index);
  packet[3] = flip_mode;
  packet[4] = static_cast<std::uint32_t>(arg_bits);
  packet[5] = static_cast<std::uint32_t>(arg_bits >> 32U);
  return reinterpret_cast<std::uintptr_t>(packet);
}

std::uint64_t agc_dcb_wait_until_safe_for_rendering(
    std::uint64_t cb_ptr,
    std::uint32_t video_out_handle,
    std::uint32_t display_buffer_index) noexcept {
  auto* cb = reinterpret_cast<AgcCommandBuffer*>(static_cast<std::uintptr_t>(cb_ptr));
  std::uint32_t* packet = cb_allocate(cb, 4U);
  if (packet == nullptr) {
    return 0ULL;
  }
  packet[0] = 0xC0021018U;
  packet[1] = video_out_handle;
  packet[2] = display_buffer_index;
  packet[3] = 0U;
  return reinterpret_cast<std::uintptr_t>(packet);
}

void agc_execute_pm4_dcb(std::uint64_t dcb_addr, std::uint32_t dwords,
                         AgcPm4SubmitSummary* out_summary,
                         bool defer_labels) noexcept {
  if (dcb_addr == 0ULL || dwords == 0U) {
    return;
  }
  const auto* stream = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(dcb_addr));
  const bool late = g_late_armed.load(std::memory_order_relaxed);
  if (late) {
    g_late_submit.fetch_add(1, std::memory_order_relaxed);
    late_push(0x1002U, dcb_addr, dwords, 0, 0, 0);
  }
  std::uint32_t releases = 0U;
  std::uint32_t dispatches = 0U;
  std::uint32_t draws = 0U;
  std::uint32_t waits = 0U;
  for (std::uint32_t i = 0U; i < dwords;) {
    const std::uint32_t header = stream[i];
    if (header == 0U) {
      ++i;
      continue;
    }
    if ((header & 0xC0000000U) != 0xC0000000U) {
      ++i;
      continue;
    }
    const std::uint32_t pkt_len =
        (header == 0xFFFF1000U) ? 1U : (((header >> 16U) & 0x3FFFU) + 2U);
    if (pkt_len == 0U || pkt_len > dwords - i) {
      break;
    }
    if (header == 0xC004105CU && pkt_len == 6U) {
      if (out_summary != nullptr) {
        out_summary->has_flip = true;
        out_summary->flip_handle = static_cast<std::int32_t>(stream[i + 1U]);
        out_summary->flip_buffer_index = stream[i + 2U];
        const std::uint64_t arg_bits =
            static_cast<std::uint64_t>(stream[i + 4U]) |
            (static_cast<std::uint64_t>(stream[i + 5U]) << 32U);
        out_summary->flip_arg = static_cast<std::int64_t>(arg_bits);
      }
      i += pkt_len;
      continue;
    }
    const std::uint32_t opcode = (header >> 8U) & 0xFFU;
    {
      // iter14: PS5_WATCH_ADDR=<lo>-<hi> logs any PM4 packet carrying a 64-bit (V#-style or
      // T#-style) address inside the range. Inert when unset.
      // R285: comma-separated list of ranges (up to 8).
      static std::uint64_t s_wlo8[8] = {}, s_whi8[8] = {};
      static std::size_t s_wn = 0U;
      static const bool s_watch = [] {
        const char* e = std::getenv("PS5_WATCH_ADDR");
        if (e == nullptr) return false;
        const char* p = e;
        while (*p != 0 && s_wn < 8U) {
          char* end = nullptr;
          const std::uint64_t lo = std::strtoull(p, &end, 0);
          if (end == p) break;
          std::uint64_t hi = lo + 0x100000ULL;
          p = end;
          if (*p == '-') { hi = std::strtoull(p + 1, &end, 0); p = end; }
          if (hi > lo) { s_wlo8[s_wn] = lo; s_whi8[s_wn] = hi; ++s_wn; }
          while (*p == ',' || *p == ' ') ++p;
        }
        return s_wn > 0U;
      }();
      auto in_watch = [](std::uint64_t a) noexcept {
        for (std::size_t q = 0; q < s_wn; ++q) if (a >= s_wlo8[q] && a < s_whi8[q]) return true;
        return false;
      };
      if (s_watch) {
        const std::uint32_t plen = ((header >> 16U) & 0x3FFFU) + 2U;
        for (std::uint32_t k = 1; k + 1U < plen && i + k + 1U < dwords; ++k) {
          const std::uint64_t a64 = static_cast<std::uint64_t>(stream[i + k]) |
                                    (static_cast<std::uint64_t>(stream[i + k + 1U]) << 32U);
          const std::uint64_t av = static_cast<std::uint64_t>(stream[i + k]) |
                                   (static_cast<std::uint64_t>(stream[i + k + 1U] & 0xFFFFU) << 32U);
          const std::uint64_t at = (static_cast<std::uint64_t>(stream[i + k]) << 8U) |
                                   (static_cast<std::uint64_t>(stream[i + k + 1U] & 0xFFU) << 40U);
          const char* kind = in_watch(a64) ? "a64"
                           : in_watch(av)  ? "vsharp"
                           : in_watch(at)  ? "tsharp" : nullptr;
          if (kind != nullptr) {
            std::fprintf(stderr, "[watch-pm4] dcb=%#llx pkt@%u op=%#x len=%u dw%u %s addr=%#llx\n",
                         static_cast<unsigned long long>(dcb_addr), i, opcode, plen, k, kind,
                         static_cast<unsigned long long>(kind[0] == 'a' ? a64 : (kind[0] == 'v' ? av : at)));
            break;
          }
        }
      }
    }
    if (late) {
      g_late_ops[opcode].fetch_add(1, std::memory_order_relaxed);
      if (opcode == 0x49U && pkt_len >= 7U) {
        late_push(0x49U, static_cast<std::uint64_t>(stream[i + 3U]) | (static_cast<std::uint64_t>(stream[i + 4U]) << 32U),
                  static_cast<std::uint64_t>(stream[i + 5U]) | (static_cast<std::uint64_t>(stream[i + 6U]) << 32U), 0,
                  stream[i + 1U], stream[i + 2U]);
      } else if (opcode == 0x37U && pkt_len >= 5U) {
        late_push(0x37U, static_cast<std::uint64_t>(stream[i + 2U] & ~3U) | (static_cast<std::uint64_t>(stream[i + 3U]) << 32U),
                  stream[i + 4U], pkt_len, stream[i + 1U], 0);
      } else if (opcode == 0x47U && pkt_len >= 6U) {
        late_push(0x47U, static_cast<std::uint64_t>(stream[i + 2U]) | (static_cast<std::uint64_t>(stream[i + 3U] & 0xFFFFU) << 32U),
                  static_cast<std::uint64_t>(stream[i + 4U]) | (static_cast<std::uint64_t>(stream[i + 5U]) << 32U), 0,
                  stream[i + 1U], stream[i + 3U]);
      } else if (opcode == 0x46U && pkt_len >= 4U) {
        late_push(0x46U, static_cast<std::uint64_t>(stream[i + 2U]) | (static_cast<std::uint64_t>(stream[i + 3U]) << 32U),
                  0, 0, stream[i + 1U], 0);
      } else if (opcode == 0x3CU && pkt_len >= 7U) {  // WAIT_REG_MEM
        const std::uint32_t ctl = stream[i + 1U];
        const std::uint64_t waddr = static_cast<std::uint64_t>(stream[i + 2U] & ~3U) |
                                    (static_cast<std::uint64_t>(stream[i + 3U]) << 32U);
        std::uint32_t cur = 0U;
        bool sat = true;
        if (((ctl >> 4U) & 1U) != 0U && waddr >= 0x10000ULL) {
          cur = __atomic_load_n(reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(waddr)),
                                __ATOMIC_ACQUIRE);
          sat = wait_reg_mem_satisfied(ctl, cur & stream[i + 5U], stream[i + 4U]);
          if (!sat) g_late_unsat_waits.fetch_add(1, std::memory_order_relaxed);
        }
        late_push(sat ? 0x3CU : 0x13CU, waddr, static_cast<std::uint64_t>(stream[i + 4U]) |
                  (static_cast<std::uint64_t>(stream[i + 5U]) << 32U), cur, ctl, sat ? 1U : 0U);
      }
    }
    if (opcode == 0x15U || opcode == 0x16U) {
      ++dispatches;
    } else if (opcode == 0x24U || opcode == 0x25U || opcode == 0x27U || opcode == 0x2DU ||
               opcode == 0x2EU || opcode == 0x2CU || opcode == 0x35U || opcode == 0x38U ||
               opcode == 0x4AU) {
      ++draws;
    } else if (opcode == 0x3CU) {
      ++waits;
    } else if (opcode == 0x49U && pkt_len >= 7U) {  // RELEASE_MEM
      const std::uint32_t data_select = (stream[i + 2U] >> 29U) & 7U;
      const std::uint64_t addr =
          static_cast<std::uint64_t>(stream[i + 3U]) |
          (static_cast<std::uint64_t>(stream[i + 4U]) << 32U);
      const std::uint64_t val =
          static_cast<std::uint64_t>(stream[i + 5U]) |
          (static_cast<std::uint64_t>(stream[i + 6U]) << 32U);
      if (addr >= 0x10000ULL && data_select >= 1U && data_select <= 4U) {
        if (!defer_labels) {
          if (data_select == 1U) {
            const auto v32 = static_cast<std::uint32_t>(val);
            __atomic_store_n(reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(addr)), v32,
                             __ATOMIC_RELEASE);
          } else if (data_select == 2U) {
            __atomic_store_n(reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(addr)), val,
                             __ATOMIC_RELEASE);
          } else {
            // GPU clock / timestamp write (100 MHz ticks matching sceAgcGetGpuTimestampFrequency).
            static std::uint64_t s_last_gpu_tick = 1ULL;
            struct timespec ts {};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            std::uint64_t ticks =
                (static_cast<std::uint64_t>(ts.tv_sec) * 100000000ULL) +
                (static_cast<std::uint64_t>(ts.tv_nsec) / 10ULL);
            if (ticks == 0ULL) {
              ticks = 1ULL;
            }
            std::uint64_t prev = __atomic_load_n(&s_last_gpu_tick, __ATOMIC_RELAXED);
            do {
              if (ticks <= prev) {
                ticks = prev + 1ULL;
              }
            } while (!__atomic_compare_exchange_n(&s_last_gpu_tick, &prev, ticks, true,
                                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED));
            __atomic_store_n(reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(addr)),
                             ticks, __ATOMIC_RELEASE);
          }
        }
        ++releases;
      }
    } else if (opcode == 0x37U && pkt_len >= 5U) {  // WRITE_DATA
      const std::uint32_t dst_sel = (stream[i + 1U] >> 8U) & 0xFU;
      if (dst_sel == 1U || dst_sel == 2U || dst_sel == 5U) {  // memory sync/async/tc_l2
        const std::uint64_t addr =
            static_cast<std::uint64_t>(stream[i + 2U] & ~3U) |
            (static_cast<std::uint64_t>(stream[i + 3U]) << 32U);
        if (addr >= 0x10000ULL) {
          if (!defer_labels) {
            auto* dst = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(addr));
            const bool fixed_address = (stream[i + 1U] & (1U << 16U)) != 0;
            for (std::uint32_t w = 4U; w < pkt_len; ++w) {
              __atomic_store_n(dst + (fixed_address ? 0U : w - 4U), stream[i + w], __ATOMIC_RELEASE);
            }
          }
          ++releases;
        }
      }
    } else if (opcode == 0x47U && pkt_len >= 6U) {  // EVENT_WRITE_EOP
      const std::uint32_t data_select = (stream[i + 3U] >> 29U) & 7U;
      const std::uint64_t addr =
          static_cast<std::uint64_t>(stream[i + 2U]) |
          (static_cast<std::uint64_t>(stream[i + 3U] & 0xFFFFU) << 32U);
      const std::uint64_t val =
          static_cast<std::uint64_t>(stream[i + 4U]) |
          (static_cast<std::uint64_t>(stream[i + 5U]) << 32U);
      if (addr >= 0x10000ULL && (data_select == 1U || data_select == 2U)) {
        if (!defer_labels) {
          if (data_select == 1U) {
            __atomic_store_n(reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(addr)),
                             static_cast<std::uint32_t>(val), __ATOMIC_RELEASE);
          } else {
            __atomic_store_n(reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(addr)),
                             val, __ATOMIC_RELEASE);
          }
        }
        ++releases;
      }
    } else if (opcode == 0x50U && pkt_len >= 7U) {  // DMA_DATA
      const std::uint32_t ctrl = stream[i + 1U];
      const std::uint32_t cmd = stream[i + 6U];
      const std::uint32_t num_bytes = cmd & 0x3FFFFFFU;
      const std::uint32_t src_sel =
          ((ctrl >> 29U) & 3U) | ((cmd >> 24U) & 4U) | ((cmd >> 25U) & 8U);
      const std::uint32_t dst_sel =
          ((ctrl >> 20U) & 3U) | ((cmd >> 25U) & 4U) | ((cmd >> 26U) & 8U);
      const std::uint64_t src_addr =
          static_cast<std::uint64_t>(stream[i + 2U]) |
          (static_cast<std::uint64_t>(stream[i + 3U]) << 32U);
      const std::uint64_t dst_addr =
          static_cast<std::uint64_t>(stream[i + 4U]) |
          (static_cast<std::uint64_t>(stream[i + 5U]) << 32U);
      static const bool r286_l2 = [] { const char* e = std::getenv("PS5_DMA_L2"); return e != nullptr && e[0] == '1'; }();
      if (num_bytes > 0U && dst_addr >= 0x10000ULL && (dst_sel == 0U || dst_sel == 5U || (r286_l2 && dst_sel == 3U))) {
        auto* dst_p = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(dst_addr));
        if (src_sel == 2U) {  // DmaSourceData (32-bit fill)
          const std::uint32_t fill = stream[i + 2U];
          std::uint32_t off = 0U;
          for (; off + 4U <= num_bytes; off += 4U) {
            std::memcpy(dst_p + off, &fill, 4U);
          }
          if (off < num_bytes) {
            std::memcpy(dst_p + off, &fill, num_bytes - off);
          }
          ++releases;
        } else if ((src_sel == 0U || src_sel == 5U || (r286_l2 && src_sel == 3U)) && src_addr >= 0x10000ULL) {
          std::memmove(dst_p,
                       reinterpret_cast<const void*>(static_cast<std::uintptr_t>(src_addr)),
                       num_bytes);
          ++releases;
        }
      }
    } else if (opcode == 0x46U && pkt_len >= 4U && (stream[i + 1U] & 0x100U) != 0U) {
      const std::uint64_t addr =
          static_cast<std::uint64_t>(stream[i + 2U] & ~7U) |
          (static_cast<std::uint64_t>(stream[i + 3U]) << 32U);
      const std::uint32_t ev = stream[i + 1U] & 0x3FU;
      static const bool s_legacy_zpass = std::getenv("PS5_ZPASS_LEGACY") != nullptr;
      if (addr >= 0x10000ULL && !s_legacy_zpass && (ev == 0x39U || ev == 0x15U)) {
        // iter13: PIXEL_PIPE_STAT_DUMP / ZPASS_DONE. Real hardware writes one 64-bit
        // ZPASS counter per render backend at a 16-byte stride (begin dump at base,
        // end dump at base+8) and sets bit 63 when the slot is valid. Wolverine's
        // query readback (m3:0x3f65570) waits until all 32 qwords of the block have
        // bit 63 set, then reports sum(end)-sum(begin). The old single-qword
        // timestamp write never set bit 63, so a blocking occlusion-query wait
        // (m3:0x3f015d0) spun forever. Emit 16 valid slots with a monotonically
        // increasing count so every query resolves as "visible".
        static std::uint64_t s_zpass = 0ULL;
        const std::uint64_t z = __atomic_add_fetch(&s_zpass, 0x1000ULL, __ATOMIC_RELAXED);
        for (std::uint32_t rb = 0; rb < 16U; ++rb) {
          __atomic_store_n(reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(addr + 16ULL * rb)),
                           z | 0x8000000000000000ULL, __ATOMIC_RELEASE);
        }
        g_pipe_stat_dumps.fetch_add(1U, std::memory_order_relaxed);
        ++releases;
      } else if (addr >= 0x10000ULL) {
        static std::uint64_t s_ts = 1ULL;
        const std::uint64_t ts = __atomic_add_fetch(&s_ts, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(addr)), ts,
                         __ATOMIC_RELEASE);
        ++releases;
      }
    }
    i += pkt_len;
  }
  if (out_summary != nullptr) {
    out_summary->draws = draws;
    out_summary->dispatches = dispatches;
    out_summary->releases = releases;
  }
  if (std::getenv("PS5_TRACE_AGC") != nullptr) {
    std::fprintf(stderr,
                 "[agc] submit dcb=%#llx dwords=%u draws=%u dispatches=%u waits=%u releases=%u\n",
                 static_cast<unsigned long long>(dcb_addr), dwords, draws, dispatches, waits,
                 releases);
  }
}

void set_agc_cb_callback_hook(AgcCbCallbackHook hook, void* user_data) noexcept {
  g_agc_cb_callback_user_data.store(user_data, std::memory_order_release);
  g_agc_cb_callback_hook.store(hook, std::memory_order_release);
}

void agc_trace_late_arm() noexcept {
  if (!g_late_armed.exchange(true, std::memory_order_acq_rel)) {
    std::fprintf(stderr, "[trace-late] armed\n");
  }
}
bool agc_trace_late_armed() noexcept { return g_late_armed.load(std::memory_order_relaxed); }
void agc_trace_late_note(std::uint32_t op, std::uint64_t a, std::uint64_t b, std::uint64_t c,
                         std::uint32_t extra) noexcept {
  late_push(op, a, b, c, extra, 0);
}
void agc_trace_late_dump(std::FILE* out) noexcept {
  if (out == nullptr) return;
  const std::uint64_t n = g_late_seq.load(std::memory_order_acquire);
  std::fprintf(out, "=== PS5_TRACE_LATE (armed=%d events=%llu submits=%u unsatisfied_waits_at_submit=%llu) ===\n",
               g_late_armed.load() ? 1 : 0, static_cast<unsigned long long>(n), g_late_submit.load(),
               static_cast<unsigned long long>(g_late_unsat_waits.load()));
  std::fprintf(out, "  DcbEventWrite ev histogram (ev:noaddr/addr last_addr), pipe-stat dumps executed=%llu:",
               static_cast<unsigned long long>(g_pipe_stat_dumps.load()));
  for (int e = 0; e < 64; ++e) {
    const auto n0 = g_evw_hist[e][0].load(std::memory_order_relaxed);
    const auto n1 = g_evw_hist[e][1].load(std::memory_order_relaxed);
    if (n0 + n1 != 0U)
      std::fprintf(out, " %#x:%u/%u@%#llx", e, n0, n1,
                   static_cast<unsigned long long>(g_evw_last_addr[e].load(std::memory_order_relaxed)));
  }
  std::fprintf(out, "\n");
  std::fprintf(out, "  opcode histogram since arm:");
  for (std::size_t i = 0; i < g_late_ops.size(); ++i) {
    const auto c = g_late_ops[i].load(std::memory_order_relaxed);
    if (c != 0U) std::fprintf(out, " %02zx=%u", i, c);
  }
  std::fprintf(out, "\n");
  // Distinct release/write/eop target addresses: last value written vs current memory value.
  struct AddrInfo { std::uint64_t addr, last_val, last_seq, writes; std::uint32_t op; };
  std::vector<AddrInfo> addrs;
  const std::uint64_t start = n > kLateRing ? n - kLateRing : 0;
  for (std::uint64_t k = start; k < n; ++k) {
    const LateEv& e = g_late_ring[k % kLateRing];
    if (e.op != 0x49U && e.op != 0x37U && e.op != 0x47U) continue;
    bool found = false;
    for (auto& a : addrs) {
      if (a.addr == e.addr) { a.last_val = e.val; a.last_seq = e.seq; ++a.writes; found = true; break; }
    }
    if (!found && addrs.size() < 64) addrs.push_back({e.addr, e.val, e.seq, 1, e.op});
  }
  std::fprintf(out, "  -- release targets in window (addr op writes last_val last_seq mem_now64)\n");
  for (const auto& a : addrs) {
    std::uint64_t now = 0;
    if (a.addr >= 0x10000ULL) std::memcpy(&now, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(a.addr)), 8);
    std::fprintf(out, "     %#llx op=%02x writes=%llu last_val=%#llx last_seq=%llu mem_now=%#llx\n",
                 static_cast<unsigned long long>(a.addr), a.op, static_cast<unsigned long long>(a.writes),
                 static_cast<unsigned long long>(a.last_val), static_cast<unsigned long long>(a.last_seq),
                 static_cast<unsigned long long>(now));
  }
  std::fprintf(out, "  -- last events (oldest first; op 49=RELEASE_MEM 37=WRITE_DATA 47=EOP 46=EVENT_WRITE 3c=WAIT ok 13c=WAIT unsatisfied 1000=flip 1001=flip REJECTED 1002=submit)\n");
  const std::uint64_t show = n > 400 ? n - 400 : 0;
  for (std::uint64_t k = std::max(show, start); k < n; ++k) {
    const LateEv& e = g_late_ring[k % kLateRing];
    std::fprintf(out, "     #%llu sub=%u op=%x addr=%#llx val=%#llx cur=%#llx x=%#x y=%#x\n",
                 static_cast<unsigned long long>(e.seq), e.submit, e.op, static_cast<unsigned long long>(e.addr),
                 static_cast<unsigned long long>(e.val), static_cast<unsigned long long>(e.cur), e.extra, e.extra2);
  }
}

}  // namespace ps5::hle_os
