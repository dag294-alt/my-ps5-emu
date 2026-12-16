#include <cstdlib>
#include "ps5/shader_rdna2/compiler.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace ps5::shader_rdna2 {
namespace {

constexpr std::uint16_t kSrcLiteralConst = 0xFFU;

constexpr const char* inline_float_literal(std::uint16_t src) noexcept {
  switch (src) {
    case 240: return "0.5";
    case 241: return "-0.5";
    case 242: return "1.0";
    case 243: return "-1.0";
    case 244: return "2.0";
    case 245: return "-2.0";
    case 246: return "4.0";
    case 247: return "-4.0";
    case 248: return "0.15915494";  // 1 / (2 * PI)
    default: return nullptr;
  }
}

std::string format_vop_src(std::uint16_t src, bool has_lit, std::uint32_t literal) {
  if (src == kSrcLiteralConst && has_lit) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08x", literal);
    return std::string(buf);
  }
  if (src >= 256) {
    return "v" + std::to_string(src - 256);
  }
  if (src >= 128 && src <= 192) {
    return std::to_string(static_cast<int>(src) - 128);
  }
  if (src > 192 && src <= 208) {
    return std::to_string(192 - static_cast<int>(src));
  }
  if (const char* fconst = inline_float_literal(src)) {
    return std::string(fconst);
  }
  return "s" + std::to_string(src);
}

std::string emit_msl_src_u32(std::uint16_t src, bool has_lit, std::uint32_t literal,
                             std::uint32_t reg_mask = 0xFU) {
  if (src == kSrcLiteralConst && has_lit) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08xU", literal);
    return std::string(buf);
  }
  if (src >= 256) {
    return "v[" + std::to_string((src - 256) & reg_mask) + "]";
  }
  if (src >= 128 && src <= 192) {
    return std::to_string(src - 128) + "U";
  }
  if (src > 192 && src <= 208) {
    return "as_type<uint>(int(" + std::to_string(192 - static_cast<int>(src)) + "))";
  }
  if (const char* fconst = inline_float_literal(src)) {
    return std::string("as_type<uint>(") + fconst + "f)";
  }
  if (src == 106 || src == 107) {
    return (reg_mask >= 0x7FU) ? ("s[" + std::to_string(src) + "]") : "(vcc ? 1U : 0U)";
  }
  if (src == 124) {
    return "m0";  // iter28: M0 is tracked (s_mov_b32 m0 / v_movrel*)
  }
  if (src == 125) {
    return "0U";  // NULL
  }
  if (src == 126 || src == 127) {
    // grokie iter19: per-thread lane mask is all-ones/zero everywhere (saveexec, VOPC, vcc).
    // Returning 1 here made s_xor exec, exec, s_saved = 1 ^ ~0 != 0, so waterfall loops never
    // dropped their finished lanes (infinite loop until the CFG cap).
    return "(exec_on ? 0xFFFFFFFFU : 0U)";
  }
  if (src == 251) {
    return (reg_mask >= 0x7FU) ? "(s[106] == 0U ? 1U : 0U)" : "(vcc ? 0U : 1U)";
  }
  if (src == 252) {
    return "(exec_on ? 0U : 1U)";
  }
  if (src == 253) {
    return "(scc ? 1U : 0U)";
  }
  if (src >= 108U) {
    return "0U";
  }
  return "s[" + std::to_string(src & reg_mask) + "]";
}

std::string emit_msl_src_f32(std::uint16_t src, bool has_lit, std::uint32_t literal,
                             std::uint32_t reg_mask = 0xFU) {
  return "as_type<float>(" + emit_msl_src_u32(src, has_lit, literal, reg_mask) + ")";
}

// grokie iter20: 64-bit integer source (v_cmp_*_{i,u}64). VGPR/SGPR pairs are combined; inline
// integer constants are 64-bit sign-extended; a 32-bit literal is zero-extended (LLVM gfx10 rule).
std::string emit_msl_src_u64(std::uint16_t src, bool has_lit, std::uint32_t literal,
                             std::uint32_t reg_mask = 0xFFU) {
  if (src == kSrcLiteralConst && has_lit) {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "ulong(0x%08xU)", literal);
    return std::string(buf);
  }
  if (src >= 256) {
    const std::uint32_t n = (src - 256U) & reg_mask;
    const std::uint32_t n1 = (src - 255U) & reg_mask;
    return "(ulong(v[" + std::to_string(n) + "]) | (ulong(v[" + std::to_string(n1) + "]) << 32UL))";
  }
  if (src >= 128 && src <= 192) return std::to_string(src - 128) + "UL";
  if (src > 192 && src <= 208) return "as_type<ulong>(long(" + std::to_string(192 - static_cast<int>(src)) + "))";
  if (src == 126 || src == 127) return "(exec_on ? 0xFFFFFFFFFFFFFFFFUL : 0UL)";
  if (src < 106 || ((src == 106) && reg_mask >= 0x7FU)) {
    return "(ulong(s[" + std::to_string(src) + "]) | (ulong(s[" + std::to_string(src + 1) + "]) << 32UL))";
  }
  return "ulong(" + emit_msl_src_u32(src, has_lit, literal, reg_mask) + ")";
}

bool vopc_is_int64(std::uint32_t cop) noexcept {
  // 0xA0-0xA7/0xB0-0xB7 i64, 0xE0-0xE7/0xF0-0xF7 u64 (0xA8/0xB8 are v_cmp[x]_class_f64).
  return ((cop >= 0xA0U && cop < 0xC0U) || (cop >= 0xE0U && cop <= 0xFFU)) && (cop & 0x8U) == 0U;
}

std::string wrap_vop3_fmod(std::string expr, bool is_abs, bool is_neg) {
  if (is_abs) expr = "fabs(" + expr + ")";
  if (is_neg) expr = "(-(" + expr + "))";
  return expr;
}

// gemini r246/r251 (Fix 1): fast-math-safe RDNA2 NaN/signed-zero/precise-transcendental rules.
// Default ON; PS5_FAST_MATH_NAN_RULES=0 restores legacy plain min/max/clamp/isnan/guarded-math.
bool fast_math_nan_rules_enabled() noexcept {
  const char* e = std::getenv("PS5_FAST_MATH_NAN_RULES");
  const bool on = (e == nullptr || std::atoi(e) != 0);
  static bool logged = false;
  if (!logged) {
    logged = true;
    std::fprintf(stderr, "[r246-nan-rules] %s source=%s\n",
                 on ? "ON" : "OFF", e == nullptr ? "default" : "env");
  }
  return on;
}

// gemini r271/r272: VOP3P V_FMA_MIX_F32 (0x20), V_FMA_MIXLO_F16 (0x21), V_FMA_MIXHI_F16 (0x22).
// Default ON; PS5_FMA_MIX=0 disables globally; PS5_FMA_MIX_ONLY / PS5_FMA_MIX_SKIP scope by hex shader addr.
bool parse_hex_addr_list_contains(const char* list, std::uint64_t addr, bool* has_any) noexcept {
  if (has_any != nullptr) *has_any = false;
  if (list == nullptr || *list == '\0') return false;
  const char* p = list;
  while (*p != '\0') {
    while (*p == ',' || *p == ' ' || *p == '\t' || *p == ';') ++p;
    if (*p == '\0') break;
    char* endp = nullptr;
    const unsigned long long v = std::strtoull(p, &endp, 16);
    if (endp == p) break;
    if (has_any != nullptr) *has_any = true;
    if (static_cast<std::uint64_t>(v) == addr) return true;
    p = endp;
  }
  return false;
}

bool fma_mix_enabled_for(std::uint64_t shader_addr) noexcept {
  const char* e = std::getenv("PS5_FMA_MIX");
  const bool on = (e == nullptr || std::atoi(e) != 0);
  const char* only_env = std::getenv("PS5_FMA_MIX_ONLY");
  const char* skip_env = std::getenv("PS5_FMA_MIX_SKIP");
  static bool logged = false;
  if (!logged) {
    logged = true;
    std::fprintf(stderr, "[r271-fma-mix] %s source=%s%s%s%s%s\n",
                 on ? "ON" : "OFF", e == nullptr ? "default" : "env",
                 (only_env != nullptr && *only_env != '\0') ? " only=" : "",
                 (only_env != nullptr && *only_env != '\0') ? only_env : "",
                 (skip_env != nullptr && *skip_env != '\0') ? " skip=" : "",
                 (skip_env != nullptr && *skip_env != '\0') ? skip_env : "");
  }
  if (!on) return false;
  bool has_only = false;
  const bool in_only = parse_hex_addr_list_contains(only_env, shader_addr, &has_only);
  if (has_only && !in_only) return false;
  if (parse_hex_addr_list_contains(skip_env, shader_addr, nullptr)) return false;
  return true;
}

// grok r282: PS5_MS_TRACE=0xADDR (default unset = off). Emits a per-instruction value trace into the mesh
// shader for that guest address: after every instruction with a destination, lanes 0..7 of the selected
// threadgroup append {pc, kind|reg|exec, val0..3} into the NggProbe buffer at +4096 (host arms it per draw).
// Diagnostics only; changes nothing unless the env var names this shader.
// Round 284: PS5_VGPR256 (default OFF). The translator historically declared uint v[128] and masked
// every VGPR index with 0x7F, so guest v128..v255 aliased v0..v127 (0x71d1418800: loop index in v129
// clobbered accumulator v1 -> the loop never terminated). When ON, indices keep all 8 bits and a
// shader that touches v>=128 (or uses M0-relative moves) gets uint v[256]; others stay at v[128].
// Read on every call (not cached) so the headless gate can toggle it.
// R287 (grokie): PS5_GDS=1 (default OFF) emulates the 64 KB Global Data Share for compute shaders
// (RDNA2 ISA 2.3.2 / 10.5: M0[31:16] = GDS base, M0[15:0] = size; 12.13 DS_APPEND/DS_CONSUME/
// DS_ORDERED_COUNT/DS_GWS_*). Backed by one 64 KB Metal buffer bound at a free guest buffer slot.
bool r287_gds_enabled() noexcept {
  const char* e = std::getenv("PS5_GDS");
  return e != nullptr && e[0] != '\0' && e[0] != '0';
}

bool r284_vgpr256_enabled() noexcept {
  const char* e = std::getenv("PS5_VGPR256");
  return e != nullptr && e[0] != '\0' && e[0] != '0';
}

std::uint64_t r282_ms_trace_addr() noexcept {
  static const std::uint64_t a = [] {
    const char* e = std::getenv("PS5_MS_TRACE");
    return e != nullptr ? static_cast<std::uint64_t>(std::strtoull(e, nullptr, 16)) : 0ULL;
  }();
  return a;
}
std::uint32_t r282_ms_trace_max() noexcept {
  static const std::uint32_t m = [] {
    const char* e = std::getenv("PS5_MS_TRACE_MAX");
    const long v = e != nullptr ? std::atol(e) : 3072L;
    return static_cast<std::uint32_t>(std::clamp<long>(v, 256L, 16384L));
  }();
  return m;
}

// gemini r274: three separate default-OFF env-gated fixes (Run A = all OFF census, Run B = all ON / bisectable).
bool r274_fix_vopc_16bit_class_enabled() noexcept {
  const char* e = std::getenv("PS5_FIX_VOPC_16BIT_CLASS");
  const bool on = (e != nullptr && std::atoi(e) != 0);
  static bool logged = false;
  if (!logged) {
    logged = true;
    std::fprintf(stderr, "[r274-fix-vopc-16bit-class] %s source=%s\n",
                 on ? "ON" : "OFF", e == nullptr ? "default" : "env");
  }
  return on;
}

bool r274_fix_cvt_sat_enabled() noexcept {
  const char* e = std::getenv("PS5_FIX_CVT_SAT");
  const bool on = (e != nullptr && std::atoi(e) != 0);
  static bool logged = false;
  if (!logged) {
    logged = true;
    std::fprintf(stderr, "[r274-fix-cvt-sat] %s source=%s\n",
                 on ? "ON" : "OFF", e == nullptr ? "default" : "env");
  }
  return on;
}

bool r274_fix_pkrtz_enabled() noexcept {
  const char* e = std::getenv("PS5_FIX_PKRTZ");
  const bool on = (e != nullptr && std::atoi(e) != 0);
  static bool logged = false;
  if (!logged) {
    logged = true;
    std::fprintf(stderr, "[r274-fix-pkrtz] %s source=%s\n",
                 on ? "ON" : "OFF", e == nullptr ? "default" : "env");
  }
  return on;
}

constexpr const char* kR274Helpers =
    "static inline uint g_cvt_i32_f32(float x) {\n"
    "  const uint b = as_type<uint>(x);\n"
    "  if ((b & 0x7FFFFFFFU) > 0x7F800000U) return 0U;\n"
    "  if (b == 0x7F800000U || x >= 2147483648.0f) return 0x7FFFFFFFU;\n"
    "  if (b == 0xFF800000U || x <= -2147483648.0f) return 0x80000000U;\n"
    "  return as_type<uint>(int(x));\n"
    "}\n"
    "static inline uint g_cvt_u32_f32(float x) {\n"
    "  const uint b = as_type<uint>(x);\n"
    "  if ((b & 0x7FFFFFFFU) > 0x7F800000U) return 0U;\n"
    "  if ((b & 0x80000000U) != 0U) return 0U;\n"
    "  if (b == 0x7F800000U || x >= 4294967296.0f) return 0xFFFFFFFFU;\n"
    "  return uint(x);\n"
    "}\n"
    "static inline ushort g_f32_to_f16_rtz(float x) {\n"
    "  const uint b = as_type<uint>(x);\n"
    "  const uint sign = (b >> 16U) & 0x8000U;\n"
    "  const uint exp = (b >> 23U) & 0xFFU;\n"
    "  const uint mant = b & 0x7FFFFFU;\n"
    "  if (exp == 0xFFU) {\n"
    "    if (mant == 0U) return ushort(sign | 0x7C00U);\n"
    "    return ushort(sign | 0x7E00U | ((mant >> 13U) & 0x03FFU));\n"
    "  }\n"
    "  if (exp >= 143U) return ushort(sign | 0x7BFFU);\n"
    "  if (exp > 112U) return ushort(sign | ((exp - 112U) << 10U) | (mant >> 13U));\n"
    "  if (exp >= 103U) return ushort(sign | ((0x800000U | mant) >> (126U - exp)));\n"
    "  return ushort(sign);\n"
    "}\n"
    "static inline bool g_cmp_class_f32(float x, uint mask) {\n"
    "  const uint b = as_type<uint>(x);\n"
    "  const uint sign = b >> 31U;\n"
    "  const uint exp = (b >> 23U) & 0xFFU;\n"
    "  const uint mant = b & 0x7FFFFFU;\n"
    "  uint bit = 0U;\n"
    "  if (exp == 0xFFU) {\n"
    "    if (mant == 0U) bit = (sign != 0U) ? 2U : 9U;\n"
    "    else bit = ((mant & 0x400000U) != 0U) ? 1U : 0U;\n"
    "  } else if (exp == 0U) {\n"
    "    if (mant == 0U) bit = (sign != 0U) ? 5U : 6U;\n"
    "    else bit = (sign != 0U) ? 4U : 7U;\n"
    "  } else {\n"
    "    bit = (sign != 0U) ? 3U : 8U;\n"
    "  }\n"
    "  return ((mask >> bit) & 1U) != 0U;\n"
    "}\n"
    "static inline bool g_cmp_class_f16(uint b16, uint mask) {\n"
    "  const uint b = b16 & 0xFFFFU;\n"
    "  const uint sign = b >> 15U;\n"
    "  const uint exp = (b >> 10U) & 0x1FU;\n"
    "  const uint mant = b & 0x3FFU;\n"
    "  uint bit = 0U;\n"
    "  if (exp == 0x1FU) {\n"
    "    if (mant == 0U) bit = (sign != 0U) ? 2U : 9U;\n"
    "    else bit = ((mant & 0x200U) != 0U) ? 1U : 0U;\n"
    "  } else if (exp == 0U) {\n"
    "    if (mant == 0U) bit = (sign != 0U) ? 5U : 6U;\n"
    "    else bit = (sign != 0U) ? 4U : 7U;\n"
    "  } else {\n"
    "    bit = (sign != 0U) ? 3U : 8U;\n"
    "  }\n"
    "  return ((mask >> bit) & 1U) != 0U;\n"
    "}\n\n";

constexpr bool vopc_is_f64(std::uint32_t op) noexcept {
  return (op >= 0x20U && op <= 0x3FU) || op == 0xA8U || op == 0xB8U;
}
constexpr bool vopc_is_f16(std::uint32_t op) noexcept {
  return (op >= 0xC8U && op <= 0xCFU) || (op >= 0xD8U && op <= 0xDFU) ||
         (op >= 0xE8U && op <= 0xEFU) || (op >= 0xF8U && op <= 0xFFU);
}
constexpr bool vopc_is_i16(std::uint32_t op) noexcept {
  return (op >= 0x89U && op <= 0x8EU) || (op >= 0x99U && op <= 0x9EU);
}
constexpr bool vopc_is_u16(std::uint32_t op) noexcept {
  return (op >= 0xA9U && op <= 0xAEU) || (op >= 0xB9U && op <= 0xBEU);
}
constexpr bool vopc_is_class_f32(std::uint32_t op) noexcept {
  return op == 0x88U || op == 0x98U;
}
constexpr bool vopc_is_class_f16(std::uint32_t op) noexcept {
  return op == 0x8FU || op == 0x9FU;
}

constexpr const char* kFastMathNanHelpers =
    "static inline bool g_isnan(float x) { return (as_type<uint>(x) & 0x7FFFFFFFU) > 0x7F800000U; }\n"
    "static inline bool g_isfinite(float x) { return (as_type<uint>(x) & 0x7FFFFFFFU) < 0x7F800000U; }\n"
    "static inline float g_fmin(float a, float b) {\n"
    "  const uint ua = as_type<uint>(a), ub = as_type<uint>(b);\n"
    "  if ((ua & 0x7FFFFFFFU) > 0x7F800000U) return b;\n"
    "  if ((ub & 0x7FFFFFFFU) > 0x7F800000U) return a;\n"
    "  if ((ua | ub) == 0x80000000U) return as_type<float>(ua | ub);\n"
    "  return (a < b) ? a : b;\n"
    "}\n"
    "static inline float g_fmax(float a, float b) {\n"
    "  const uint ua = as_type<uint>(a), ub = as_type<uint>(b);\n"
    "  if ((ua & 0x7FFFFFFFU) > 0x7F800000U) return b;\n"
    "  if ((ub & 0x7FFFFFFFU) > 0x7F800000U) return a;\n"
    "  if ((ua | ub) == 0x80000000U) return as_type<float>(ua & ub);\n"
    "  return (a > b) ? a : b;\n"
    "}\n"
    "static inline float g_fmin3(float a, float b, float c) { return g_fmin(a, g_fmin(b, c)); }\n"
    "static inline float g_fmax3(float a, float b, float c) { return g_fmax(a, g_fmax(b, c)); }\n"
    "static inline float g_fmed3(float a, float b, float c) {\n"
    "  if (g_isnan(a) || g_isnan(b) || g_isnan(c)) return g_fmin3(a, b, c);\n"
    "  return g_fmax(g_fmin(a, b), g_fmin(g_fmax(a, b), c));\n"
    "}\n"
    "static inline float g_fclamp(float x) {\n"
    "  if (g_isnan(x)) return 0.0f;\n"
    "  return g_fmin(g_fmax(x, 0.0f), 1.0f);\n"
    "}\n"
    "static inline float g_ffract(float x) {\n"
    "  if (!g_isfinite(x)) return as_type<float>(0x7FC00000U);\n"
    "  return precise::fract(x);\n"
    "}\n"
    "static inline bool g_fcmp(uint cc, float a, float b) {\n"
    "  const bool any_nan = g_isnan(a) || g_isnan(b);\n"
    "  switch (cc) {\n"
    "    case 1U: return !any_nan && (a < b);\n"
    "    case 2U: return !any_nan && (a == b);\n"
    "    case 3U: return !any_nan && (a <= b);\n"
    "    case 4U: return !any_nan && (a > b);\n"
    "    case 5U: return !any_nan && (a != b);\n"
    "    case 6U: return !any_nan && (a >= b);\n"
    "    case 7U: return !any_nan;\n"
    "    case 8U: return any_nan;\n"
    "    case 9U: return any_nan || (a < b);\n"
    "    case 10U: return any_nan || (a == b);\n"
    "    case 11U: return any_nan || (a <= b);\n"
    "    case 12U: return any_nan || (a > b);\n"
    "    case 13U: return any_nan || (a != b);\n"
    "    case 14U: return any_nan || (a >= b);\n"
    "    case 15U: return true;\n"
    "    default: return false;\n"
    "  }\n"
    "}\n\n";

std::string wrap_vop3_fout(std::string expr, std::uint32_t omod, bool clamp, bool nan_rules = true) {
  if (omod == 1U) expr = "((" + expr + ") * 2.0f)";
  else if (omod == 2U) expr = "((" + expr + ") * 4.0f)";
  else if (omod == 3U) expr = "((" + expr + ") * 0.5f)";
  if (clamp) {
    expr = nan_rules ? ("g_fclamp(" + expr + ")")
                     : ("select(clamp(" + expr + ", 0.0f, 1.0f), 0.0f, isnan(" + expr + "))");
  }
  return expr;
}

std::string emit_vop1_expr(std::uint32_t vop, const std::string& au, const std::string& af,
                           std::uint32_t omod = 0U, bool clamp = false, bool nan_rules = true,
                           bool cvt_sat = false) {
  auto fout = [&](std::string e) {
    return "as_type<uint>(" + wrap_vop3_fout(std::move(e), omod, clamp, nan_rules) + ")";
  };
  switch (vop) {
    case 1U: return clamp ? fout(af) : au;
    case 5U: return fout("float(as_type<int>(" + au + "))");
    case 6U: return fout("float(" + au + ")");
    case 7U: return cvt_sat ? ("g_cvt_u32_f32(" + af + ")") : ("uint(" + af + ")");
    case 8U: return cvt_sat ? ("g_cvt_i32_f32(" + af + ")") : ("as_type<uint>(int(" + af + "))");
    case 10U: return "uint(as_type<ushort>(half(" + af + ")))";
    case 11U: return fout("float(as_type<half>(ushort(" + au + " & 0xFFFFU)))");
    case 17U: return fout("float((" + au + ") & 0xFFU)");
    case 18U: return fout("float(((" + au + ") >> 8U) & 0xFFU)");
    case 19U: return fout("float(((" + au + ") >> 16U) & 0xFFU)");
    case 20U: return fout("float(((" + au + ") >> 24U) & 0xFFU)");
    case 32U: return fout(nan_rules ? ("g_ffract(" + af + ")") : ("fract(" + af + ")"));
    case 33U: return fout("trunc(" + af + ")");
    case 34U: return fout("ceil(" + af + ")");
    case 35U: return fout("rint(" + af + ")");
    case 36U: return fout("floor(" + af + ")");
    case 37U: return fout("exp2(" + af + ")");
    case 39U: return fout(nan_rules ? ("precise::log2(" + af + ")") : ("log2(max(" + af + ", 1e-30f))"));
    case 42U:
    case 43U: return fout("1.0f / " + af);
    case 46U: return fout(nan_rules ? ("precise::rsqrt(" + af + ")") : ("rsqrt(max(" + af + ", 1e-30f))"));
    case 51U: return fout(nan_rules ? ("precise::sqrt(" + af + ")") : ("sqrt(max(" + af + ", 0.0f))"));
    case 53U: return fout("sin(" + af + " * 6.2831853f)");
    case 54U: return fout("cos(" + af + " * 6.2831853f)");
    case 55U: return "~(" + au + ")";
    case 56U: return "reverse_bits(" + au + ")";
    // iter28: GFX10 VOP1 ops that were silently dropped (destination kept a stale value):
    // v_ffbh_u32 (0x39) left the light-mask loop of 0x71d0395500 spinning to the cap,
    // v_cvt_flr_i32_f32 (0x0D) fed a float as the slice index in 0x71d0373700.
    case 12U: return "as_type<uint>(int(floor(" + af + " + 0.5f)))";
    case 13U: return "as_type<uint>(int(floor(" + af + ")))";
    case 14U: return fout("float(as_type<int>((" + au + ") << 28U) >> 28) * 0.0625f");
    case 57U: return "((" + au + ") == 0U ? 0xFFFFFFFFU : clz(" + au + "))";
    case 58U: return "((" + au + ") == 0U ? 0xFFFFFFFFU : ctz(" + au + "))";
    case 59U: {
      const std::string y = "(as_type<int>(" + au + ") < 0 ? ~(" + au + ") : (" + au + "))";
      return "(" + y + " == 0U ? 0xFFFFFFFFU : clz(" + y + "))";
    }
    case 63U:  // v_frexp_exp_i32_f32 (normals; 0/inf/nan -> 0)
      return "((" + af + ") == 0.0f || !" + std::string(nan_rules ? "g_isfinite" : "isfinite") + "(" + af + ") ? 0U : as_type<uint>(int((as_type<uint>(" + af + ") >> 23U) & 0xFFU) - 126))";
    case 64U:  // v_frexp_mant_f32 (normals; mantissa in [0.5,1))
      return "((" + af + ") == 0.0f || !" + std::string(nan_rules ? "g_isfinite" : "isfinite") + "(" + af + ") ? as_type<uint>(" + af + ") : ((as_type<uint>(" + af + ") & 0x807FFFFFU) | 0x3F000000U))";
    default: return "";
  }
}

std::string emit_vop2_expr(std::uint32_t vop, std::uint32_t d,
                           const std::string& au, const std::string& bu,
                           const std::string& af, const std::string& bf,
                           const std::string& cond_expr,
                           std::uint32_t omod = 0U, bool clamp = false, bool nan_rules = true,
                           bool fix_pkrtz = false) {
  auto fout = [&](std::string e) {
    return "as_type<uint>(" + wrap_vop3_fout(std::move(e), omod, clamp, nan_rules) + ")";
  };
  switch (vop) {
    case 1U: return "(" + cond_expr + " ? " + bu + " : " + au + ")";
    case 3U: return fout(af + " + " + bf);
    case 4U: return fout(af + " - " + bf);
    case 5U: return fout(bf + " - " + af);
    case 6U:  // v_fmac_legacy_f32 (0 * inf/NaN = 0 -> returns v[d])
      return fout("((" + af + " == 0.0f || " + bf + " == 0.0f) ? as_type<float>(v[" + std::to_string(d) + "]) : fma(" + af + ", " + bf + ", as_type<float>(v[" + std::to_string(d) + "])))");
    case 31U:
    case 43U: return fout("fma(" + af + ", " + bf + ", as_type<float>(v[" + std::to_string(d) + "]))");
    case 7U:  // v_mul_legacy_f32 (0 * inf/NaN = 0)
      return fout("((" + af + " == 0.0f || " + bf + " == 0.0f) ? 0.0f : (" + af + " * " + bf + "))");
    case 8U: return fout(af + " * " + bf);
    case 9U: return "as_type<uint>((as_type<int>((" + au + " << 8U)) >> 8U) * (as_type<int>((" + bu + " << 8U)) >> 8U))";
    case 11U: return "((" + au + " & 0xFFFFFFU) * (" + bu + " & 0xFFFFFFU))";
    case 15U: return fout((nan_rules ? "g_fmin(" : "min(") + af + ", " + bf + ")");
    case 16U: return fout((nan_rules ? "g_fmax(" : "max(") + af + ", " + bf + ")");
    case 17U: return "as_type<uint>(min(as_type<int>(" + au + "), as_type<int>(" + bu + ")))";
    case 18U: return "as_type<uint>(max(as_type<int>(" + au + "), as_type<int>(" + bu + ")))";
    case 19U: return "min(" + au + ", " + bu + ")";
    case 20U: return "max(" + au + ", " + bu + ")";
    case 22U: return bu + " >> (" + au + " & 31U)";
    case 24U: return "as_type<uint>(as_type<int>(" + bu + ") >> (" + au + " & 31U))";
    case 26U: return bu + " << (" + au + " & 31U)";
    case 27U: return "(" + au + " & " + bu + ")";
    case 28U: return "(" + au + " | " + bu + ")";
    case 29U: return "(" + au + " ^ " + bu + ")";
    case 30U: return "~(" + au + " ^ " + bu + ")";
    case 37U:
    case 40U: return "(" + au + " + " + bu + ")";
    case 38U:
    case 41U: return "(" + au + " - " + bu + ")";
    case 39U:
    case 42U: return "(" + bu + " - " + au + ")";
    case 47U: return fix_pkrtz
        ? ("((uint(g_f32_to_f16_rtz(" + af + ")) & 0xFFFFU) | (uint(g_f32_to_f16_rtz(" + bf + ")) << 16U))")
        : ("as_type<uint>(half2(half(" + af + "), half(" + bf + ")))");
    case 50U: return "as_type<uint>(half2(as_type<half>(ushort(" + au + " & 0xFFFFU)) + as_type<half>(ushort(" + bu + " & 0xFFFFU)), half(0.0f)))";
    case 51U: return "as_type<uint>(half2(as_type<half>(ushort(" + au + " & 0xFFFFU)) - as_type<half>(ushort(" + bu + " & 0xFFFFU)), half(0.0f)))";
    case 52U: return "as_type<uint>(half2(as_type<half>(ushort(" + bu + " & 0xFFFFU)) - as_type<half>(ushort(" + au + " & 0xFFFFU)), half(0.0f)))";
    case 53U: return "as_type<uint>(half2(as_type<half>(ushort(" + au + " & 0xFFFFU)) * as_type<half>(ushort(" + bu + " & 0xFFFFU)), half(0.0f)))";
    case 57U: return nan_rules
        ? "as_type<uint>(half2(half(g_fmax(float(as_type<half>(ushort(" + au + " & 0xFFFFU))), float(as_type<half>(ushort(" + bu + " & 0xFFFFU))))), half(0.0f)))"
        : "as_type<uint>(half2(max(as_type<half>(ushort(" + au + " & 0xFFFFU)), as_type<half>(ushort(" + bu + " & 0xFFFFU))), half(0.0f)))";
    case 58U: return nan_rules
        ? "as_type<uint>(half2(half(g_fmin(float(as_type<half>(ushort(" + au + " & 0xFFFFU))), float(as_type<half>(ushort(" + bu + " & 0xFFFFU))))), half(0.0f)))"
        : "as_type<uint>(half2(min(as_type<half>(ushort(" + au + " & 0xFFFFU)), as_type<half>(ushort(" + bu + " & 0xFFFFU))), half(0.0f)))";
    default: return "";
  }
}

std::string emit_vcmp_cond(std::uint32_t cc, const std::string& a, const std::string& b, bool is_flt,
                           bool nan_rules = true) {
  if (!is_flt) {
    // 0:F, 1:LT, 2:EQ, 3:LE, 4:GT, 5:LG/NE, 6:GE, 7:T
    switch (cc) {
      case 1U: return "(" + a + " < " + b + ")";
      case 2U: return "(" + a + " == " + b + ")";
      case 3U: return "(" + a + " <= " + b + ")";
      case 4U: return "(" + a + " > " + b + ")";
      case 5U: return "(" + a + " != " + b + ")";
      case 6U: return "(" + a + " >= " + b + ")";
      case 7U: return "true";
      default: return "false";
    }
  }
  if (nan_rules) {
    if (cc == 0U) return "false";
    if (cc == 15U) return "true";
    return "g_fcmp(" + std::to_string(cc) + "U, " + a + ", " + b + ")";
  }
  switch (cc) {
    case 1U: return "(" + a + " < " + b + ")";
    case 2U: return "(" + a + " == " + b + ")";
    case 3U: return "(" + a + " <= " + b + ")";
    case 4U: return "(" + a + " > " + b + ")";
    case 5U: return "(" + a + " != " + b + ")";
    case 6U: return "(" + a + " >= " + b + ")";
    case 7U: return "(!isnan(" + a + ") && !isnan(" + b + "))";
    case 8U: return "(isnan(" + a + ") || isnan(" + b + "))";
    case 9U: return "(!(" + a + " >= " + b + "))";
    case 10U: return "(!(" + a + " != " + b + "))";
    case 11U: return "(!(" + a + " > " + b + "))";
    case 12U: return "(!(" + a + " <= " + b + "))";
    case 13U: return "(!(" + a + " == " + b + "))";
    case 14U: return "(!(" + a + " < " + b + "))";
    case 15U: return "true";
    default: return "false";
  }
}

}  // namespace

std::expected<std::vector<DecodedInstruction>, Rdna2Error>
decode_gfx1013(std::span<const std::uint32_t> words) noexcept {
  if (words.empty()) {
    return std::unexpected(Rdna2Error::EmptyBytecode);
  }

  std::vector<DecodedInstruction> out;
  std::size_t i = 0;

  while (i < words.size()) {
    const std::uint32_t w0 = words[i];
    const std::uint32_t offset = static_cast<std::uint32_t>(i * sizeof(std::uint32_t));
    DecodedInstruction inst;
    inst.byte_offset = offset;
    inst.raw_w0 = w0;

    // 1. SOPP: bits [31:23] == 0x17F (0xBF800000 mask)
    if ((w0 >> 23U) == 0x17FU) {
      const std::uint32_t op = (w0 >> 16U) & 0x7FU;
      const std::uint32_t simm16 = w0 & 0xFFFFU;
      inst.sub_op = static_cast<std::uint16_t>(op);
      inst.literal = simm16;
      if (op == 0 || op == 31) {
        inst.opcode = Rdna2Opcode::S_NOP;
        inst.mnemonic = (op == 31) ? "s_code_end" : ("s_nop " + std::to_string(simm16));
      } else if (op == 1 || op == 27 || op == 30) {
        inst.opcode = Rdna2Opcode::S_ENDPGM;
        inst.mnemonic = (op == 30) ? "s_endpgm_ordered_ps_done" : "s_endpgm";
      } else if (op == 2) {
        inst.opcode = Rdna2Opcode::S_BRANCH;
        inst.mnemonic = "s_branch";
      } else if (op >= 4 && op <= 9) {
        inst.opcode = Rdna2Opcode::S_CBRANCH;
        inst.mnemonic = "s_cbranch";
      } else if (op == 10) {
        inst.opcode = Rdna2Opcode::S_BARRIER;
        inst.mnemonic = "s_barrier";
      } else if (op == 12 || op == 35) {
        inst.opcode = Rdna2Opcode::S_WAITCNT;
        inst.mnemonic = "s_waitcnt";
      } else if (op == 33) {
        inst.opcode = Rdna2Opcode::S_CLAUSE;
        inst.mnemonic = "s_clause " + std::to_string((simm16 & 0x3FU) + 1U);
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }
      out.push_back(std::move(inst));
      i += 1;
      continue;
    }

    // 1.5. SOPC: bits [31:23] == 0x17E
    if ((w0 >> 23U) == 0x17EU) {
      inst.sub_op = static_cast<std::uint16_t>((w0 >> 16U) & 0x7FU);
      inst.src0 = static_cast<std::uint16_t>(w0 & 0xFFU);
      inst.src1 = static_cast<std::uint16_t>((w0 >> 8U) & 0xFFU);
      if (inst.src0 == kSrcLiteralConst || inst.src1 == kSrcLiteralConst) {
        if (i + 1 >= words.size()) {
          return std::unexpected(Rdna2Error::TruncatedInstruction);
        }
        inst.has_literal = true;
        inst.literal = words[i + 1];
        inst.word_count = 2;
      }
      inst.opcode = Rdna2Opcode::S_CMP;
      inst.mnemonic = "s_cmp";
      out.push_back(std::move(inst));
      i += inst.word_count;
      continue;
    }

    // 2. SOP1: bits [31:23] == 0x17D (0xBE800000)
    if ((w0 >> 23U) == 0x17DU) {
      const std::uint32_t op = (w0 >> 8U) & 0xFFU;
      inst.sub_op = static_cast<std::uint16_t>(op);
      inst.dst = static_cast<std::uint16_t>((w0 >> 16U) & 0x7FU);
      inst.src0 = static_cast<std::uint16_t>(w0 & 0xFFU);
      if (inst.src0 == kSrcLiteralConst) {
        if (i + 1 >= words.size()) {
          return std::unexpected(Rdna2Error::TruncatedInstruction);
        }
        inst.has_literal = true;
        inst.literal = words[i + 1];
        inst.word_count = 2;
      }
      if (op == 3) {
        inst.opcode = Rdna2Opcode::S_MOV_B32;
        inst.mnemonic = "s_mov_b32 s" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }
      out.push_back(std::move(inst));
      i += inst.word_count;
      continue;
    }

    // 3. EXP: bits [31:26] == 0x3E (0xF8000000) — always 64-bit (2 dwords)
    if ((w0 >> 26U) == 0x3EU) {
      if (i + 1 >= words.size()) {
        return std::unexpected(Rdna2Error::TruncatedInstruction);
      }
      const std::uint32_t w1 = words[i + 1];
      inst.raw_w1 = w1;
      inst.word_count = 2;
      inst.opcode = Rdna2Opcode::EXP;
      inst.exp_en = static_cast<std::uint8_t>(w0 & 0xFU);
      inst.exp_target = static_cast<std::uint8_t>((w0 >> 4U) & 0x3FU);
      inst.exp_vsrc[0] = static_cast<std::uint8_t>(w1 & 0xFFU);
      inst.exp_vsrc[1] = static_cast<std::uint8_t>((w1 >> 8U) & 0xFFU);
      inst.exp_vsrc[2] = static_cast<std::uint8_t>((w1 >> 16U) & 0xFFU);
      inst.exp_vsrc[3] = static_cast<std::uint8_t>((w1 >> 24U) & 0xFFU);

      std::string target_name = "target" + std::to_string(inst.exp_target);
      if (inst.exp_target < 8) {
        target_name = "mrt" + std::to_string(inst.exp_target);
      } else if (inst.exp_target == 12) {
        target_name = "pos0";
      } else if (inst.exp_target >= 32) {
        target_name = "param" + std::to_string(inst.exp_target - 32);
      }
      inst.mnemonic = "exp " + target_name + ", v" + std::to_string(inst.exp_vsrc[0]) + ", v" +
                      std::to_string(inst.exp_vsrc[1]) + ", v" + std::to_string(inst.exp_vsrc[2]) +
                      ", v" + std::to_string(inst.exp_vsrc[3]);
      out.push_back(std::move(inst));
      i += 2;
      continue;
    }

    // 4. VOP1: bits [31:25] == 0x3F (0x7E000000)
    if ((w0 >> 25U) == 0x3FU) {
      const std::uint32_t op = (w0 >> 9U) & 0xFFU;
      inst.sub_op = static_cast<std::uint16_t>(op);
      inst.dst = static_cast<std::uint16_t>((w0 >> 17U) & 0xFFU);
      inst.src0 = static_cast<std::uint16_t>(w0 & 0x1FFU);
      if (inst.src0 == kSrcLiteralConst) {
        if (i + 1 >= words.size()) {
          return std::unexpected(Rdna2Error::TruncatedInstruction);
        }
        inst.has_literal = true;
        inst.literal = words[i + 1];
        inst.word_count = 2;
      }
      if (op == 0) {
        inst.opcode = Rdna2Opcode::V_NOP;
        inst.mnemonic = "v_nop";
      } else if (op == 1) {
        inst.opcode = Rdna2Opcode::V_MOV_B32;
        inst.mnemonic = "v_mov_b32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else if (op == 5) {
        inst.opcode = Rdna2Opcode::V_CVT_F32_I32;
        inst.mnemonic = "v_cvt_f32_i32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else if (op == 6) {
        inst.opcode = Rdna2Opcode::V_CVT_F32_U32;
        inst.mnemonic = "v_cvt_f32_u32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else if (op == 7) {
        inst.opcode = Rdna2Opcode::V_CVT_U32_F32;
        inst.mnemonic = "v_cvt_u32_f32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else if (op == 8) {
        inst.opcode = Rdna2Opcode::V_CVT_I32_F32;
        inst.mnemonic = "v_cvt_i32_f32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else if (op == 42) {
        inst.opcode = Rdna2Opcode::V_RCP_F32;
        inst.mnemonic = "v_rcp_f32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else if (op == 46) {
        inst.opcode = Rdna2Opcode::V_RSQ_F32;
        inst.mnemonic = "v_rsq_f32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else if (op == 51) {
        inst.opcode = Rdna2Opcode::V_SQRT_F32;
        inst.mnemonic = "v_sqrt_f32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, inst.has_literal, inst.literal);
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }
      out.push_back(std::move(inst));
      i += inst.word_count;
      continue;
    }

    // 4.5. VOPC: bits [31:25] == 0x3E
    if ((w0 >> 25U) == 0x3EU) {
      inst.sub_op = static_cast<std::uint16_t>((w0 >> 17U) & 0xFFU);
      inst.src0 = static_cast<std::uint16_t>(w0 & 0x1FFU);
      inst.src1 = static_cast<std::uint16_t>(256U + ((w0 >> 9U) & 0xFFU));
      if (inst.src0 == kSrcLiteralConst) {
        if (i + 1 >= words.size()) {
          return std::unexpected(Rdna2Error::TruncatedInstruction);
        }
        inst.has_literal = true;
        inst.literal = words[i + 1];
        inst.word_count = 2;
      }
      inst.opcode = Rdna2Opcode::V_CMP;
      inst.mnemonic = "v_cmp";
      out.push_back(std::move(inst));
      i += inst.word_count;
      continue;
    }

    // 5. VOP2: bit 31 == 0
    if ((w0 >> 31U) == 0U) {
      const std::uint32_t op = (w0 >> 25U) & 0x3FU;
      inst.sub_op = static_cast<std::uint16_t>(op);
      inst.dst = static_cast<std::uint16_t>((w0 >> 17U) & 0xFFU);
      inst.src1 = static_cast<std::uint16_t>(256U + ((w0 >> 9U) & 0xFFU));
      inst.src0 = static_cast<std::uint16_t>(w0 & 0x1FFU);
      if (inst.src0 == kSrcLiteralConst || op == 44U || op == 45U) {
        if (i + 1 >= words.size()) {
          return std::unexpected(Rdna2Error::TruncatedInstruction);
        }
        inst.has_literal = true;
        inst.literal = words[i + 1];
        inst.word_count = 2;
      }

      const char* name = nullptr;
      if (op == 1) {
        inst.opcode = Rdna2Opcode::V_CNDMASK_B32;
        name = "v_cndmask_b32";
      } else if (op == 3) {
        inst.opcode = Rdna2Opcode::V_ADD_F32;
        name = "v_add_f32";
      } else if (op == 4) {
        inst.opcode = Rdna2Opcode::V_SUB_F32;
        name = "v_sub_f32";
      } else if (op == 5) {
        inst.opcode = Rdna2Opcode::V_SUBREV_F32;
        name = "v_subrev_f32";
      } else if (op == 8) {
        inst.opcode = Rdna2Opcode::V_MUL_F32;
        name = "v_mul_f32";
      } else if (op == 15) {
        inst.opcode = Rdna2Opcode::V_MIN_F32;
        name = "v_min_f32";
      } else if (op == 16) {
        inst.opcode = Rdna2Opcode::V_MAX_F32;
        name = "v_max_f32";
      } else if (op == 22) {
        inst.opcode = Rdna2Opcode::V_LSHRREV_B32;
        name = "v_lshrrev_b32";
      } else if (op == 24) {
        inst.opcode = Rdna2Opcode::V_ASHRREV_I32;
        name = "v_ashrrev_i32";
      } else if (op == 26) {
        inst.opcode = Rdna2Opcode::V_LSHLREV_B32;
        name = "v_lshlrev_b32";
      } else if (op == 27) {
        inst.opcode = Rdna2Opcode::V_AND_B32;
        name = "v_and_b32";
      } else if (op == 28) {
        inst.opcode = Rdna2Opcode::V_OR_B32;
        name = "v_or_b32";
      } else if (op == 29) {
        inst.opcode = Rdna2Opcode::V_XOR_B32;
        name = "v_xor_b32";
      } else if (op == 37) {
        inst.opcode = Rdna2Opcode::V_ADD_NC_U32;
        name = "v_add_nc_u32";
      } else if (op == 38) {
        inst.opcode = Rdna2Opcode::V_SUB_NC_U32;
        name = "v_sub_nc_u32";
      } else if (op == 43) {
        inst.opcode = Rdna2Opcode::V_FMAC_F32;
        name = "v_fmac_f32";
      } else if (op == 44) {
        inst.opcode = Rdna2Opcode::V_FMAMK_F32;
        name = "v_fmamk_f32";
      } else if (op == 45) {
        inst.opcode = Rdna2Opcode::V_FMAAK_F32;
        name = "v_fmaak_f32";
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }

      inst.mnemonic = std::string(name) + " v" + std::to_string(inst.dst) + ", " +
                      format_vop_src(inst.src0, inst.has_literal, inst.literal) + ", v" +
                      std::to_string(inst.src1 - 256);
      out.push_back(std::move(inst));
      i += inst.word_count;
      continue;
    }

    // 6. VOP3: bits [31:26] == 0x35 (0xD4000000) — 64-bit instruction
    if ((w0 >> 26U) == 0x35U) {
      if (i + 1 >= words.size()) {
        return std::unexpected(Rdna2Error::TruncatedInstruction);
      }
      const std::uint32_t w1 = words[i + 1];
      inst.raw_w1 = w1;
      inst.word_count = 2;
      inst.dst = static_cast<std::uint16_t>(w0 & 0xFFU);
      const std::uint32_t op = (w0 >> 16U) & 0x3FFU;
      inst.sub_op = static_cast<std::uint16_t>(op);
      inst.src0 = static_cast<std::uint16_t>(w1 & 0x1FFU);
      inst.src1 = static_cast<std::uint16_t>((w1 >> 9U) & 0x1FFU);
      inst.src2 = static_cast<std::uint16_t>((w1 >> 18U) & 0x1FFU);

      if (op == 0x16BU) {
        inst.opcode = Rdna2Opcode::V_FMA_F32;
        inst.mnemonic = "v_fma_f32 v" + std::to_string(inst.dst) + ", " +
                        format_vop_src(inst.src0, false, 0) + ", " +
                        format_vop_src(inst.src1, false, 0) + ", " +
                        format_vop_src(inst.src2, false, 0);
      } else if (op == 0x103U) {
        inst.opcode = Rdna2Opcode::V_ADD_F32;
        inst.mnemonic = "v_add_f32_e64 v" + std::to_string(inst.dst);
      } else if (op == 0x108U) {
        inst.opcode = Rdna2Opcode::V_MUL_F32;
        inst.mnemonic = "v_mul_f32_e64 v" + std::to_string(inst.dst);
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }
      out.push_back(std::move(inst));
      i += 2;
      continue;
    }

    // 7. SMEM: bits [31:26] == 0x3D (0xF4000000) — 64-bit instruction
    if ((w0 >> 26U) == 0x3DU) {
      if (i + 1 >= words.size()) {
        return std::unexpected(Rdna2Error::TruncatedInstruction);
      }
      inst.raw_w1 = words[i + 1];
      inst.word_count = 2;
      const std::uint32_t op = (w0 >> 18U) & 0xFFU;
      inst.sub_op = static_cast<std::uint16_t>(op);
      inst.dst = static_cast<std::uint16_t>((w0 >> 6U) & 0x7FU);
      inst.src0 = static_cast<std::uint16_t>((w0 & 0x3FU) * 2U);
      if (op <= 12U) {
        inst.opcode = Rdna2Opcode::S_LOAD_DWORD;
        inst.mnemonic = "s_load_dword s" + std::to_string(inst.dst);
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }
      out.push_back(std::move(inst));
      i += 2;
      continue;
    }

    // 7.5. VINTRP: bits [31:26] == 0x32 (0xC8000000) — v_interp_p1_f32 / p2 / mov
    if ((w0 >> 26U) == 0x32U) {
      const std::uint32_t op = (w0 >> 16U) & 0x3U;
      inst.dst = static_cast<std::uint16_t>((w0 >> 18U) & 0xFFU);
      inst.interp_attr = static_cast<std::uint8_t>((w0 >> 10U) & 0x3FU);
      inst.interp_chan = static_cast<std::uint8_t>((w0 >> 8U) & 0x3U);
      inst.src0 = static_cast<std::uint16_t>(256U + (w0 & 0xFFU));
      static constexpr const char* kChanNames[4] = {"x", "y", "z", "w"};
      const char* ch_name = kChanNames[inst.interp_chan & 3U];
      if (op == 0U) {
        inst.opcode = Rdna2Opcode::V_INTERP_P1_F32;
        inst.mnemonic = "v_interp_p1_f32 v" + std::to_string(inst.dst) + ", v" +
                        std::to_string(inst.src0 - 256U) + ", attr" +
                        std::to_string(inst.interp_attr) + "." + ch_name;
      } else if (op == 1U) {
        inst.opcode = Rdna2Opcode::V_INTERP_P2_F32;
        inst.mnemonic = "v_interp_p2_f32 v" + std::to_string(inst.dst) + ", v" +
                        std::to_string(inst.src0 - 256U) + ", attr" +
                        std::to_string(inst.interp_attr) + "." + ch_name;
      } else if (op == 2U) {
        inst.opcode = Rdna2Opcode::V_INTERP_MOV_F32;
        inst.mnemonic = "v_interp_mov_f32 v" + std::to_string(inst.dst) + ", attr" +
                        std::to_string(inst.interp_attr) + "." + ch_name;
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }
      out.push_back(std::move(inst));
      i += 1;
      continue;
    }

    // 7.5.5. DS (0x36), FLAT (0x37), MUBUF (0x38), MIMG (0x3C)
    if ((w0 >> 26U) == 0x36U || (w0 >> 26U) == 0x37U || (w0 >> 26U) == 0x38U) {
      if (i + 1 >= words.size()) {
        return std::unexpected(Rdna2Error::TruncatedInstruction);
      }
      inst.raw_w1 = words[i + 1];
      inst.word_count = 2;
      const std::uint32_t enc = w0 >> 26U;
      inst.opcode = (enc == 0x36U) ? Rdna2Opcode::DS_OP
                                   : ((enc == 0x37U) ? Rdna2Opcode::FLAT_OP : Rdna2Opcode::MUBUF_OP);
      inst.mnemonic = (enc == 0x36U) ? "ds_op" : ((enc == 0x37U) ? "flat_op" : "mubuf_op");
      out.push_back(std::move(inst));
      i += 2;
      continue;
    }
    if ((w0 >> 26U) == 0x3CU) {
      const std::uint32_t nsa = (w0 >> 1U) & 0x3U;
      const std::size_t total_words = 2U + nsa;
      if (i + total_words > words.size()) {
        return std::unexpected(Rdna2Error::TruncatedInstruction);
      }
      inst.raw_w1 = words[i + 1];
      inst.word_count = static_cast<std::uint8_t>(total_words);
      inst.opcode = Rdna2Opcode::MIMG_OP;
      inst.mnemonic = "mimg_op";
      out.push_back(std::move(inst));
      i += total_words;
      continue;
    }

    // 8. SOPK: bits [31:28] == 0xB (when not SOP1/SOPC/SOPP)
    if ((w0 >> 28U) == 0xBU && (w0 >> 23U) < 0x17CU) {
      const std::uint32_t op = (w0 >> 23U) & 0x1FU;
      inst.sub_op = static_cast<std::uint16_t>(op);
      inst.dst = static_cast<std::uint16_t>((w0 >> 16U) & 0x7FU);
      inst.literal = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(w0 & 0xFFFFU)));
      if (op == 0U) {
        inst.opcode = Rdna2Opcode::S_MOVK_I32;
        inst.mnemonic = "s_movk_i32 s" + std::to_string(inst.dst) + ", " +
                        std::to_string(static_cast<std::int32_t>(inst.literal));
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }
      out.push_back(std::move(inst));
      i += 1;
      continue;
    }

    // 9. SOP2: bits [31:30] == 0b10
    if ((w0 >> 30U) == 0x2U) {
      const std::uint32_t op = (w0 >> 23U) & 0x7FU;
      inst.sub_op = static_cast<std::uint16_t>(op);
      inst.dst = static_cast<std::uint16_t>((w0 >> 16U) & 0x7FU);
      inst.src1 = static_cast<std::uint16_t>((w0 >> 8U) & 0xFFU);
      inst.src0 = static_cast<std::uint16_t>(w0 & 0xFFU);
      if (inst.src0 == kSrcLiteralConst || inst.src1 == kSrcLiteralConst) {
        if (i + 1 >= words.size()) {
          return std::unexpected(Rdna2Error::TruncatedInstruction);
        }
        inst.has_literal = true;
        inst.literal = words[i + 1];
        inst.word_count = 2;
      }

      if (op == 0) {
        inst.opcode = Rdna2Opcode::S_ADD_U32;
        inst.mnemonic = "s_add_u32";
      } else if (op == 1) {
        inst.opcode = Rdna2Opcode::S_SUB_U32;
        inst.mnemonic = "s_sub_u32";
      } else {
        return std::unexpected(Rdna2Error::UnsupportedOpcode);
      }
      out.push_back(std::move(inst));
      i += inst.word_count;
      continue;
    }

    return std::unexpected(Rdna2Error::UnsupportedOpcode);
  }

  return out;
}

std::expected<std::vector<DisassembledInstruction>, Rdna2Error>
disassemble_gfx1013(std::span<const std::uint32_t> words) noexcept {
  auto decoded = decode_gfx1013(words);
  if (!decoded.has_value()) {
    return std::unexpected(decoded.error());
  }

  std::vector<DisassembledInstruction> out;
  out.reserve(decoded->size());
  for (const auto& inst : *decoded) {
    const std::size_t idx = inst.byte_offset / sizeof(std::uint32_t);
    out.push_back(DisassembledInstruction{
        .byte_offset = inst.byte_offset,
        .raw_word = words[idx],
        .mnemonic = inst.mnemonic,
    });
  }
  return out;
}

std::expected<MslTranslationResult, Rdna2Error>
compile_gfx1013_to_msl(std::span<const std::uint32_t> words, ShaderStage stage) noexcept {
  auto decoded = decode_gfx1013(words);
  if (!decoded.has_value()) {
    return std::unexpected(decoded.error());
  }

  bool saw_endpgm = false;
  for (const auto& inst : *decoded) {
    if (inst.opcode == Rdna2Opcode::S_ENDPGM) {
      saw_endpgm = true;
      break;
    }
  }
  if (!saw_endpgm) {
    return std::unexpected(Rdna2Error::MissingEndPgm);
  }

  MslTranslationResult result;
  result.stage = stage;

  const bool nan_rules = fast_math_nan_rules_enabled();
  std::string body;
  if (stage == ShaderStage::Compute) {
    result.entry_point = "main0";
    body += "#include <metal_stdlib>\nusing namespace metal;\n\n";
    if (nan_rules) body += kFastMathNanHelpers;
    body += "kernel void main0(device const float* in_data [[buffer(0)]],\n"
            "                  device float* out_data [[buffer(1)]],\n"
            "                  uint gid [[thread_position_in_grid]]) {\n";
    body += "  uint v[16] = {0};\n";
    body += "  uint m0 = 0U;\n";
    body += "  uint s[16] = {0};\n";
    body += "  bool vcc = false;\n";
    body += "  v[0] = as_type<uint>(in_data[gid]);\n";
  } else if (stage == ShaderStage::Vertex) {
    result.entry_point = "vertex_main";
    body += "#include <metal_stdlib>\nusing namespace metal;\n\n";
    if (nan_rules) body += kFastMathNanHelpers;
    body += "struct VertexOut {\n"
            "  float4 position [[position]];\n"
            "  float4 color;\n"
            "};\n\n";
    body += "vertex VertexOut vertex_main(uint vid [[vertex_id]],\n"
            "                             constant uint* s_regs [[buffer(2)]]) {\n";
    body += "  uint v[16] = {0};\n";
    body += "  uint m0 = 0U;\n";
    body += "  uint s[16] = {0};\n";
    body += "  bool vcc = false;\n";
    body += "  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n";
    body += "  v[0] = vid;\n";
    body += "  VertexOut out;\n";
    body += "  out.position = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
    body += "  out.color = float4(1.0f, 1.0f, 1.0f, 1.0f);\n";
  } else {
    result.entry_point = "fragment_main";
    body += "#include <metal_stdlib>\nusing namespace metal;\n\n";
    if (nan_rules) body += kFastMathNanHelpers;
    body += "struct VertexOut {\n"
            "  float4 position [[position]];\n"
            "  float4 color;\n"
            "};\n\n";
    body += "fragment float4 fragment_main(VertexOut in [[stage_in]],\n"
            "                              constant uint* s_regs [[buffer(2)]]) {\n";
    body += "  uint v[16] = {0};\n";
    body += "  uint m0 = 0U;\n";
    body += "  uint s[16] = {0};\n";
    body += "  bool vcc = false;\n";
    body += "  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n";
    body += "  v[0] = as_type<uint>(in.color.r);\n";
    body += "  v[1] = as_type<uint>(in.color.g);\n";
    body += "  v[2] = as_type<uint>(in.color.b);\n";
    body += "  v[3] = as_type<uint>(in.color.a);\n";
    body += "  float4 mrt0 = in.color;\n";
  }

  for (const auto& inst : *decoded) {
    const std::uint32_t d = inst.dst & 0xFU;
    switch (inst.opcode) {
      case Rdna2Opcode::S_NOP:
      case Rdna2Opcode::S_BARRIER:
      case Rdna2Opcode::S_WAITCNT:
      case Rdna2Opcode::S_CLAUSE:
      case Rdna2Opcode::S_BRANCH:
      case Rdna2Opcode::S_CBRANCH:
      case Rdna2Opcode::S_CMP:
      case Rdna2Opcode::V_NOP:
      case Rdna2Opcode::V_CMP:
      case Rdna2Opcode::DS_OP:
      case Rdna2Opcode::MUBUF_OP:
      case Rdna2Opcode::MIMG_OP:
      case Rdna2Opcode::FLAT_OP:
        break;
      case Rdna2Opcode::S_ENDPGM:
        if (stage == ShaderStage::Compute) {
          body += "  out_data[gid] = as_type<float>(v[0]);\n";
        } else if (stage == ShaderStage::Vertex) {
          body += "  return out;\n";
        } else {
          body += "  return mrt0;\n";
        }
        break;
      case Rdna2Opcode::S_MOV_B32:
        body += "  s[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + ";\n";
        break;
      case Rdna2Opcode::S_MOVK_I32:
        body += "  s[" + std::to_string(d) + "] = " + std::to_string(inst.literal) + "U;\n";
        break;
      case Rdna2Opcode::S_LOAD_DWORD:
        break;
      case Rdna2Opcode::S_ADD_U32:
        body += "  s[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " + " +
                emit_msl_src_u32(inst.src1, false, 0) + ";\n";
        break;
      case Rdna2Opcode::S_SUB_U32:
        body += "  s[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " - " +
                emit_msl_src_u32(inst.src1, false, 0) + ";\n";
        break;
      case Rdna2Opcode::V_MOV_B32:
        body += "  v[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + ";\n";
        break;
      case Rdna2Opcode::V_ADD_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(" +
                emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal) + " + " +
                emit_msl_src_f32(inst.src1, false, 0) + ");\n";
        break;
      case Rdna2Opcode::V_SUB_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(" +
                emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal) + " - " +
                emit_msl_src_f32(inst.src1, false, 0) + ");\n";
        break;
      case Rdna2Opcode::V_MUL_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(" +
                emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal) + " * " +
                emit_msl_src_f32(inst.src1, false, 0) + ");\n";
        break;
      case Rdna2Opcode::V_FMA_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(fma(" +
                emit_msl_src_f32(inst.src0, false, 0) + ", " +
                emit_msl_src_f32(inst.src1, false, 0) + ", " +
                emit_msl_src_f32(inst.src2, false, 0) + "));\n";
        break;
      case Rdna2Opcode::V_FMAC_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(fma(" +
                emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal) + ", " +
                emit_msl_src_f32(inst.src1, false, 0) + ", as_type<float>(v[" +
                std::to_string(d) + "])));\n";
        break;
      case Rdna2Opcode::V_FMAMK_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(fma(" +
                emit_msl_src_f32(inst.src0, false, 0) + ", as_type<float>(" +
                std::to_string(inst.literal) + "U), " +
                emit_msl_src_f32(inst.src1, false, 0) + "));\n";
        break;
      case Rdna2Opcode::V_FMAAK_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(fma(" +
                emit_msl_src_f32(inst.src0, false, 0) + ", " +
                emit_msl_src_f32(inst.src1, false, 0) + ", as_type<float>(" +
                std::to_string(inst.literal) + "U)));\n";
        break;
      case Rdna2Opcode::V_SUBREV_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(" +
                emit_msl_src_f32(inst.src1, false, 0) + " - " +
                emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal) + ");\n";
        break;
      case Rdna2Opcode::V_MIN_F32:
      case Rdna2Opcode::V_MAX_F32: {
        const std::string au = emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal);
        const std::string bu = emit_msl_src_u32(inst.src1, false, 0);
        const std::string af = emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal);
        const std::string bf = emit_msl_src_f32(inst.src1, false, 0);
        const std::uint32_t vop2 = (inst.opcode == Rdna2Opcode::V_MIN_F32) ? 15U : 16U;
        body += "  v[" + std::to_string(d) + "] = " +
                emit_vop2_expr(vop2, d, au, bu, af, bf, "vcc", 0U, false, nan_rules) + ";\n";
        break;
      }
      case Rdna2Opcode::V_CNDMASK_B32:
        body += "  v[" + std::to_string(d) + "] = (vcc ? " +
                emit_msl_src_u32(inst.src1, false, 0) + " : " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + ");\n";
        break;
      case Rdna2Opcode::V_ADD_NC_U32:
        body += "  v[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " + " +
                emit_msl_src_u32(inst.src1, false, 0) + ";\n";
        break;
      case Rdna2Opcode::V_SUB_NC_U32:
        body += "  v[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " - " +
                emit_msl_src_u32(inst.src1, false, 0) + ";\n";
        break;
      case Rdna2Opcode::V_AND_B32:
        body += "  v[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " & " +
                emit_msl_src_u32(inst.src1, false, 0) + ";\n";
        break;
      case Rdna2Opcode::V_OR_B32:
        body += "  v[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " | " +
                emit_msl_src_u32(inst.src1, false, 0) + ";\n";
        break;
      case Rdna2Opcode::V_XOR_B32:
        body += "  v[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " ^ " +
                emit_msl_src_u32(inst.src1, false, 0) + ";\n";
        break;
      case Rdna2Opcode::V_LSHLREV_B32:
        body += "  v[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src1, false, 0) + " << (" +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " & 31U);\n";
        break;
      case Rdna2Opcode::V_LSHRREV_B32:
        body += "  v[" + std::to_string(d) + "] = " +
                emit_msl_src_u32(inst.src1, false, 0) + " >> (" +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " & 31U);\n";
        break;
      case Rdna2Opcode::V_ASHRREV_I32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(as_type<int>(" +
                emit_msl_src_u32(inst.src1, false, 0) + ") >> (" +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + " & 31U));\n";
        break;
      case Rdna2Opcode::V_CVT_F32_I32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(float(as_type<int>(" +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + ")));\n";
        break;
      case Rdna2Opcode::V_CVT_F32_U32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(float(" +
                emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal) + "));\n";
        break;
      case Rdna2Opcode::V_CVT_I32_F32:
        body += "  v[" + std::to_string(d) + "] = as_type<uint>(int(" +
                emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal) + "));\n";
        break;
      case Rdna2Opcode::V_CVT_U32_F32:
        body += "  v[" + std::to_string(d) + "] = uint(" +
                emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal) + ");\n";
        break;
      case Rdna2Opcode::V_RCP_F32:
      case Rdna2Opcode::V_RSQ_F32:
      case Rdna2Opcode::V_SQRT_F32: {
        const std::string au = emit_msl_src_u32(inst.src0, inst.has_literal, inst.literal);
        const std::string af = emit_msl_src_f32(inst.src0, inst.has_literal, inst.literal);
        const std::uint32_t vop1 = (inst.opcode == Rdna2Opcode::V_RCP_F32) ? 42U
                                 : (inst.opcode == Rdna2Opcode::V_RSQ_F32) ? 46U : 51U;
        body += "  v[" + std::to_string(d) + "] = " +
                emit_vop1_expr(vop1, au, af, 0U, false, nan_rules) + ";\n";
        break;
      }
      case Rdna2Opcode::V_INTERP_P1_F32:
        if (stage == ShaderStage::Fragment) {
          body += "  v[" + std::to_string(d) + "] = as_type<uint>(0.0f);\n";
        }
        break;
      case Rdna2Opcode::V_INTERP_P2_F32:
      case Rdna2Opcode::V_INTERP_MOV_F32:
        if (stage == ShaderStage::Fragment) {
          static constexpr const char* kSwiz[4] = {"r", "g", "b", "a"};
          body += "  v[" + std::to_string(d) + "] = as_type<uint>(in.color." +
                  std::string(kSwiz[inst.interp_chan & 3U]) + ");\n";
        }
        break;
      case Rdna2Opcode::EXP: {
        const std::string c0 = "as_type<float>(v[" + std::to_string(inst.exp_vsrc[0] & 0xFU) + "])";
        const std::string c1 = "as_type<float>(v[" + std::to_string(inst.exp_vsrc[1] & 0xFU) + "])";
        const std::string c2 = "as_type<float>(v[" + std::to_string(inst.exp_vsrc[2] & 0xFU) + "])";
        const std::string c3 = "as_type<float>(v[" + std::to_string(inst.exp_vsrc[3] & 0xFU) + "])";
        if (stage == ShaderStage::Vertex && inst.exp_target == 12) {
          body += "  out.position = float4(" + c0 + ", " + c1 + ", " + c2 + ", " + c3 + ");\n";
        } else if (stage == ShaderStage::Vertex && inst.exp_target == 32) {
          body += "  out.color = float4(" + c0 + ", " + c1 + ", " + c2 + ", " + c3 + ");\n";
        } else if (stage == ShaderStage::Fragment && inst.exp_target == 0) {
          body += "  mrt0 = float4(" + c0 + ", " + c1 + ", " + c2 + ", " + c3 + ");\n";
        }
        break;
      }
    }
  }

  body += "}\n";
  result.msl_source = std::move(body);
  return result;
}

std::string emit_mrt_export_expr(std::uint32_t fmt, std::uint8_t kind, std::uint32_t en,
                                 bool compr, const std::uint32_t vsrc[4]) {
  // Build 4 components in a "typed" domain, then convert to the output kind.
  enum Dom { F, U, I };
  std::string c[4];
  Dom dom = F;
  const auto V = [&](int i) { return "v[" + std::to_string(vsrc[i]) + "]"; };
  const bool packed16 = (fmt >= 4U && fmt <= 8U);
  if (packed16 || (compr && fmt == 0U)) {
    const std::string lo = V(0);
    const std::string hi = V(1);
    const std::string srcs[4] = {lo, lo, hi, hi};
    for (int k = 0; k < 4; ++k) {
      const bool on = ((en >> k) & 1U) != 0U;
      const std::string& r = srcs[k];
      const char* sw = (k & 1) ? ".y" : ".x";
      if (!on) { c[k].clear(); continue; }
      switch (fmt) {
        case 5U: c[k] = "unpack_unorm2x16_to_float(" + r + ")" + sw; dom = F; break;
        case 6U: c[k] = "unpack_snorm2x16_to_float(" + r + ")" + sw; dom = F; break;
        case 7U: c[k] = std::string("((") + r + ((k & 1) ? " >> 16U))" : ") & 0xFFFFU)"); dom = U; break;
        case 8U: c[k] = "int(as_type<short2>(" + r + ")" + sw + ")"; dom = I; break;
        default: c[k] = "float(as_type<half2>(" + r + ")" + sw + ")"; dom = F; break;
      }
    }
  } else {
    // 32-bit formats: which source channels feed r,g,b,a.
    bool use[4] = {true, true, true, true};
    if (fmt == 1U) { use[1] = use[2] = use[3] = false; }
    else if (fmt == 2U) { use[2] = use[3] = false; }
    else if (fmt == 3U) { use[1] = use[2] = false; }
    const bool want_raw = (kind != 0U);
    dom = want_raw ? (kind == 2U ? I : U) : F;
    for (int k = 0; k < 4; ++k) {
      if (!use[k] || ((en >> k) & 1U) == 0U) { c[k].clear(); continue; }
      if (dom == F) c[k] = "as_type<float>(" + V(k) + ")";
      else if (dom == U) c[k] = V(k);
      else c[k] = "as_type<int>(" + V(k) + ")";
    }
  }
  const char* ty = kind == 1U ? "uint4" : (kind == 2U ? "int4" : "float4");
  const char* scal = kind == 1U ? "uint" : (kind == 2U ? "int" : "float");
  const Dom out = kind == 1U ? U : (kind == 2U ? I : F);
  std::string e = std::string(ty) + "(";
  for (int k = 0; k < 4; ++k) {
    std::string x = c[k];
    if (x.empty()) {
      x = (k == 3) ? (out == F ? "1.0f" : (out == U ? "1U" : "1")) : (out == F ? "0.0f" : (out == U ? "0U" : "0"));
    } else if (dom != out && out == F && dom == U) {
      x = "(float(" + x + ") * (1.0f / 65535.0f))";  // UINT16 into a float/unorm target: keep the bits
    } else if (dom != out && out == F && dom == I) {
      x = "(float(" + x + ") * (1.0f / 32767.0f))";
    } else if (dom != out) {
      x = std::string(scal) + "(" + x + ")";
    }
    e += x;
    if (k != 3) e += ", ";
  }
  e += ")";
  return e;
}

std::expected<MslTranslationResult, Rdna2Error>
compile_gfx1013_guest_shader(std::span<const std::uint32_t> words, ShaderStage stage,
                             std::uint64_t shader_addr) noexcept {
  return compile_gfx1013_guest_shader(words, stage, nullptr, shader_addr);
}

std::expected<MslTranslationResult, Rdna2Error>
compile_gfx1013_guest_shader(std::span<const std::uint32_t> words, ShaderStage stage,
                             const FragmentOutputDesc* frag,
                             std::uint64_t shader_addr, unsigned trace334) noexcept {
  // Only the backend opts in, so standalone gates and ordinary translations
  // retain their exact buffer ABI. Bits 0 and 1 trace cube samples and ACB stores.
  const bool cube334 = stage == ShaderStage::Compute && (trace334 & 1U);
  const bool stores334 = stage == ShaderStage::Compute && (trace334 & 2U);
  if (words.empty()) {
    return std::unexpected(Rdna2Error::EmptyBytecode);
  }
  const bool mrt_mode = (frag != nullptr && stage == ShaderStage::Fragment && frag->col_format != 0U);
  const bool dbg_cap = mrt_mode && frag->debug_capture;

  // Pass 1: scan raw RDNA2 stream, tracking scalar generations, branch targets, and resource bindings.
  struct RawOp {
    std::uint32_t w0 = 0;
    std::uint32_t w1 = 0;
    std::uint32_t w2 = 0;
    std::uint32_t lit = 0;
    std::uint32_t word_offset = 0;
    std::uint8_t wc = 1;
    bool has_lit = false;
    bool is_nsa = false;
    bool is_bindless_smem = false;
    bool is_bindless_mimg = false;
    std::int8_t bound_slot = -1;
  };
  struct SlotKey {
    std::uint8_t sgpr_base = 0;
    std::uint32_t g0 = 0;
    std::uint32_t g1 = 0;
    bool is_vsharp = true;
    // iter28: descriptor origin (s_load from table pointer s[pbase:pbase+1] @ byte offset off).
    bool by_origin = false;
    std::uint8_t pbase = 0;
    std::uint32_t pg0 = 0;
    std::uint32_t pg1 = 0;
    std::uint32_t off = 0;
    std::array<std::int32_t, 4> quad_defs{};
  };
  struct DescOrigin {
    bool valid = false;
    std::uint8_t pbase = 0;
    std::uint32_t pg0 = 0;
    std::uint32_t pg1 = 0;
    std::uint32_t off = 0;
    std::uint32_t gen = 0;
  };

  std::vector<RawOp> ops;
  ops.reserve(std::min<std::size_t>(words.size(), 1024U));

  MslTranslationResult result;
  result.stage = stage;

  std::array<SlotKey, kGuestBufferSlots> buf_keys{};
  SlotKey uav0_key{};
  std::array<SlotKey, kGuestTextureSlots> tex_keys{};
  std::array<SlotKey, kMaxImgExtraSlots + 1> img_keys{};  // iter26/R322: img0 + up to 8 extra storage images
  std::array<std::uint32_t, 108> reg_gen{};
  std::array<DescOrigin, 108> reg_origin{};
  std::array<std::int8_t, 108> reg_bindless_buf{};
  reg_bindless_buf.fill(-1);
  std::array<bool, 27> sgpr_ever_bindless{};
  std::uint32_t gen_tick = 1U;
  // gemini 30p (Claude Round 12 Spec §2): Metal 3 bindless descriptor tables (2D/2D-array/cube/3D).
  // Enabled by default for Fragment (PS) shaders (off-switch PS5_NO_BINDLESS_TEX=1 or PS5_NO_PS_BINDLESS_TEX=1);
  // Compute (CS) bindless remains opt-in via PS5_BINDLESS_TEX=1.
  // R319: per-compile CS bindless toggle with optional PS5_BINDLESS_TEX_ONLY=<hex,...> scoping (default OFF).
  const bool no_bindless_all = (std::getenv("PS5_NO_BINDLESS_TEX") != nullptr);
  const bool ps_bindless_on = !no_bindless_all && (std::getenv("PS5_NO_PS_BINDLESS_TEX") == nullptr);
  const bool cs_bindless_on = [&]() -> bool {
    if (no_bindless_all) return false;
    const char* on = std::getenv("PS5_BINDLESS_TEX");
    if (on == nullptr || std::atoi(on) == 0) return false;
    bool has_only = false;
    const bool in_only = parse_hex_addr_list_contains(std::getenv("PS5_BINDLESS_TEX_ONLY"), shader_addr, &has_only);
    return !has_only || in_only;
  }();
  const bool allow_bindless_tex = (stage == ShaderStage::Fragment && ps_bindless_on) ||
                                  (stage == ShaderStage::Compute && cs_bindless_on);
  const char* r319_log_env = std::getenv("PS5_R319_LOG");
  const bool r319_bindless_log_on = (stage == ShaderStage::Compute) && (r319_log_env != nullptr && std::atoi(r319_log_env) != 0);
  // R320 (default OFF): diagnostic-only bin RGB injection (PS5_DIAG_BIN_RGB=1 + optional PS5_DIAG_BIN_RGB_ONLY=<hex,...>).
  // On img0 stores where alpha > 0, replaces RGB with 0.5 * alpha (preserving alpha) to bisect downstream upsampler/lighters.
  const bool diag_bin_rgb_on = [&]() -> bool {
    if (stage != ShaderStage::Compute) return false;
    const char* on = std::getenv("PS5_DIAG_BIN_RGB");
    if (on == nullptr || std::atoi(on) == 0) return false;
    bool has_only = false;
    const bool in_only = parse_hex_addr_list_contains(std::getenv("PS5_DIAG_BIN_RGB_ONLY"), shader_addr, &has_only);
    return !has_only || in_only;
  }();
  // Pre-scan for dynamic 8-dword SMEM T# loads so we reserve buffer(28)
  // (kGuestBindlessTexBufferIndex) only when needed, leaving non-bindless shaders untouched.
  bool maybe_bindless_tex = false;
  if (allow_bindless_tex) {
    for (std::size_t pi = 0; pi + 1U < words.size(); ++pi) {
      const std::uint32_t pw0 = words[pi];
      if (pw0 == 0U && words[pi + 1U] == 0U) break;
      if ((pw0 >> 26U) == 0x3DU) {
        const std::uint32_t psop = (pw0 >> 18U) & 0xFFU;
        const std::uint32_t psoff = (words[pi + 1U] >> 25U) & 0x7FU;
        if ((psop == 3U || psop == 11U) && psoff < 108U) {
          maybe_bindless_tex = true;
          break;
        }
        ++pi;
      }
    }
  }
  // gemini 31h (Claude Round 27): gate MUBUF atomics + multi-UAV behind PS5_MUBUF_ATOMICS=1 (default OFF).
  const char* mubuf_at_env = std::getenv("PS5_MUBUF_ATOMICS");
  const bool mubuf_atomics_on = (mubuf_at_env != nullptr && std::atoi(mubuf_at_env) != 0);
  // R311 (default OFF, read per compile): MIMG GET_RESINFO (mop=0x0E) & SAMPLE_C_LZ (mop=0x2F).
  const char* mimg_ri_env = std::getenv("PS5_MIMG_GET_RESINFO");
  const bool mimg_get_resinfo_on = (mimg_ri_env != nullptr && std::atoi(mimg_ri_env) != 0);
  const char* mimg_sclz_env = std::getenv("PS5_MIMG_SAMPLE_C_LZ");
  bool mimg_sample_c_lz_on = (mimg_sclz_env != nullptr && std::atoi(mimg_sclz_env) != 0);
  if (mimg_sample_c_lz_on) {
    const char* mimg_sclz_only = std::getenv("PS5_MIMG_SAMPLE_C_LZ_ONLY");
    bool has_only = false;
    const bool in_only = parse_hex_addr_list_contains(mimg_sclz_only, shader_addr, &has_only);
    if (has_only && !in_only) mimg_sample_c_lz_on = false;
  }
  // R313 (default OFF, read per compile): force SAMPLE_C_LZ result to 1.0f in shaders where SAMPLE_C_LZ is enabled.
  const char* mimg_sclz_force_env = std::getenv("PS5_MIMG_SAMPLE_C_LZ_FORCE");
  const bool mimg_sample_c_lz_force_on =
      mimg_sample_c_lz_on && (mimg_sclz_force_env != nullptr && std::atoi(mimg_sclz_force_env) != 0);
  // R312 (default OFF, read per compile): RDNA2 ISA Table 100 MIMG opcode decode (bit0=op[7], bit25=SLC).
  const char* mimg_opfix_env = std::getenv("PS5_MIMG_OP_DECODE_FIX");
  const bool mimg_op_decode_fix_on = (mimg_opfix_env != nullptr && std::atoi(mimg_opfix_env) != 0);
  // R318 (default OFF, read per compile, shader-VA-scoped):
  //   PS5_CFG_SLOAD_FIX / PS5_CFG_SLOAD_FIX_ONLY: CFG-aware descriptor provenance (definite fixes + runtime CONFLICT resolution).
  //   PS5_SCALAR_MASK_OPS / PS5_SCALAR_MASK_OPS_ONLY: SOP2 S_BFM_B64 (0x25) + SOP1 S_BITREPLICATE_B64_B32 (0x3B).
  //   PS5_MIMG_GATHER_O / PS5_MIMG_GATHER_O_ONLY: MIMG IMAGE_GATHER4_LZ_O (mop=0x57) texel offset.
  auto r318_flag_on = [&](const char* env_flag, const char* env_only) -> bool {
    const char* e = std::getenv(env_flag);
    if (e == nullptr || std::atoi(e) == 0) return false;
    bool has_only = false;
    const bool in_only = parse_hex_addr_list_contains(std::getenv(env_only), shader_addr, &has_only);
    return !has_only || in_only;
  };
  auto r318_flag_mode = [&](const char* env_flag, const char* env_only) -> int {
    const char* e = std::getenv(env_flag);
    if (e == nullptr) return 0;
    const int m = std::atoi(e);
    if (m == 0) return 0;
    bool has_only = false;
    const bool in_only = parse_hex_addr_list_contains(std::getenv(env_only), shader_addr, &has_only);
    return (!has_only || in_only) ? m : 0;
  };
  const bool sdwa_cndmask = r318_flag_on("PS5_SDWA_CNDMASK_FMOD", "PS5_SDWA_CNDMASK_FMOD_ONLY");
  // R335 (default OFF, shader-VA-scoped): range-check SMEM s_buffer_load_* using runtime V# in s[sbase..sbase+3].
  // Mode 1: OOB dwords return 0. Mode 2: OOB dwords leave SDST unchanged. LOG=1: count OOB dwords, results unchanged.
  const int r335_smem_mode = r318_flag_mode("PS5_SMEM_LOAD_RANGE", "PS5_SMEM_LOAD_RANGE_ONLY");
  const bool r335_smem_log = (stage == ShaderStage::Compute) && [&]() -> bool {
    const char* e = std::getenv("PS5_SMEM_LOAD_RANGE_LOG");
    if (e == nullptr || std::atoi(e) == 0) return false;
    const char* only = std::getenv("PS5_SMEM_LOAD_RANGE_LOG_ONLY");
    if (only == nullptr) only = std::getenv("PS5_SMEM_LOAD_RANGE_ONLY");
    bool has_only = false;
    const bool in_only = parse_hex_addr_list_contains(only, shader_addr, &has_only);
    return !has_only || in_only;
  }();
  const bool mimg_d16_on = r318_flag_on("PS5_MIMG_D16", "PS5_MIMG_D16_ONLY");
  const bool mimg_d16_log = []() -> bool {
    const char* e = std::getenv("PS5_MIMG_D16_LOG");
    return e != nullptr && std::atoi(e) != 0;
  }();
  const std::vector<std::uint32_t> r335_log_pcs = [&]() -> std::vector<std::uint32_t> {
    std::vector<std::uint32_t> pcs;
    if (!r335_smem_log) return pcs;
    const char* e = std::getenv("PS5_SMEM_LOAD_RANGE_PCS");
    if (e == nullptr || *e == '\0') return {2483U, 2705U, 3900U};
    const char* p = e;
    while (*p != '\0') {
      while (*p == ',' || *p == ' ' || *p == '\t' || *p == ';') ++p;
      if (*p == '\0') break;
      char* endp = nullptr;
      const unsigned long v = std::strtoul(p, &endp, 0);
      if (endp == p) break;
      pcs.push_back(static_cast<std::uint32_t>(v));
      p = endp;
    }
    if (pcs.empty()) return {2483U, 2705U, 3900U};
    return pcs;
  }();
  // R331: title-specific visual diagnostic. Never change another shader's slot 7.
  const bool diag_ui_alpha0 = stage == ShaderStage::Compute && shader_addr == 0x71d03fe700ULL &&
      r318_flag_on("PS5_DIAG_COMP_UI_ALPHA0", "PS5_DIAG_COMP_UI_ALPHA0_ONLY");
  auto wrap_b32_mod = [](const std::string& e, bool is_abs, bool is_neg) -> std::string {
    std::string r = e;
    if (is_abs) r = "(" + r + " & 0x7FFFFFFFU)";
    if (is_neg) r = "(" + r + " ^ 0x80000000U)";
    return r;
  };
  const bool vsharp_defs = r318_flag_on("PS5_VSHARP_DEFS", "PS5_VSHARP_DEFS_ONLY");
  const bool cfg_sload_fix_on = r318_flag_on("PS5_CFG_SLOAD_FIX", "PS5_CFG_SLOAD_FIX_ONLY");
  const bool overflow_zero = vsharp_defs && r318_flag_on("PS5_VSHARP_OVERFLOW_ZERO", "PS5_VSHARP_OVERFLOW_ZERO_ONLY");
  const bool scalar_mask_ops_on = r318_flag_on("PS5_SCALAR_MASK_OPS", "PS5_SCALAR_MASK_OPS_ONLY");
  const bool mimg_gather_o_on = r318_flag_on("PS5_MIMG_GATHER_O", "PS5_MIMG_GATHER_O_ONLY");
  // R322 (default OFF): dim=5 -> texture2d_array, img_extra cap 3->8, ISA-correct 0.0f alpha fill on dmask stores.
  const bool tex2d_array_on = r318_flag_on("PS5_TEX2D_ARRAY", "PS5_TEX2D_ARRAY_ONLY");
  const bool img_extra_8_on = r318_flag_on("PS5_IMG_EXTRA_8", "PS5_IMG_EXTRA_8_ONLY");
  const bool img_store_zero_fill_on = r318_flag_on("PS5_IMG_STORE_ZERO_FILL", "PS5_IMG_STORE_ZERO_FILL_ONLY");
  // R323 (default OFF, shader-VA-scoped): ISA-correct RDNA2 MIMG atomics (mop 15..31 excl. 19) using Metal texture atomics.
  const bool mimg_atomics_on = r318_flag_on("PS5_MIMG_ATOMICS", "PS5_MIMG_ATOMICS_ONLY");
  // R327 (default OFF, shader-VA-scoped): extract per-lane bit when writing exec_lo/exec from scalar masks
  // instead of collapsing ((val) != 0U) across all 32 lanes.
  const bool exec_lo_lane_on = r318_flag_on("PS5_EXEC_LO_LANE", "PS5_EXEC_LO_LANE_ONLY");
  // R336 (default OFF, shader-VA-scoped): Wave64 64-bit scalar EXEC/SGPR ops (s_mov_b64/s_cmov_b64/s_not_b64,
  // saveexec, and 64-bit SOP2 bitwise ops) select low 32 bits for !wave_hi and high 32 bits for wave_hi.
  const bool exec_mov_b64_on = r318_flag_on("PS5_EXEC_MOV_B64", "PS5_EXEC_MOV_B64_ONLY");
  // R336.2 (default OFF, _ONLY required): PS5_DIAG_VGPR_FORCE=pc:vgpr:value,... writes active-lane
  // VGPR values immediately after the instruction at guest byte PC (op.word_offset * 4).
  struct VgprForceEntry {
    std::uint32_t pc = 0U;
    std::uint32_t vgpr = 0U;
    std::uint32_t value = 0U;
  };
  bool vf_active = false;
  bool vf_parse_err = false;
  std::vector<VgprForceEntry> vf_entries;
  {
    const char* f_env = std::getenv("PS5_DIAG_VGPR_FORCE");
    const char* o_env = std::getenv("PS5_DIAG_VGPR_FORCE_ONLY");
    bool has_only = false;
    const bool in_only = parse_hex_addr_list_contains(o_env, shader_addr, &has_only);
    if (f_env != nullptr && *f_env != '\0' && has_only && in_only) {
      vf_active = true;
      const char* p = f_env;
      const std::uint32_t max_vgpr = r284_vgpr256_enabled() ? 256U : 128U;
      while (*p != '\0') {
        while (*p == ',' || *p == ' ' || *p == '\t' || *p == ';') ++p;
        if (*p == '\0') break;
        const char* seg_end = p;
        while (*seg_end != '\0' && *seg_end != ',' && *seg_end != ';') ++seg_end;
        const std::string item(p, static_cast<std::size_t>(seg_end - p));
        p = seg_end;
        const std::size_t c1 = item.find(':');
        const std::size_t c2 = (c1 == std::string::npos) ? std::string::npos : item.find(':', c1 + 1U);
        if (c1 == std::string::npos || c2 == std::string::npos || item.find(':', c2 + 1U) != std::string::npos) {
          vf_parse_err = true;
          break;
        }
        const std::string s_pc = item.substr(0U, c1);
        std::string s_reg = item.substr(c1 + 1U, c2 - c1 - 1U);
        const std::string s_val = item.substr(c2 + 1U);
        if (s_pc.empty() || s_reg.empty() || s_val.empty()) { vf_parse_err = true; break; }
        if (s_reg[0] == 'v' || s_reg[0] == 'V') s_reg.erase(0U, 1U);
        if (s_reg.empty()) { vf_parse_err = true; break; }
        char* ep1 = nullptr; char* ep2 = nullptr; char* ep3 = nullptr;
        const unsigned long long v_pc = std::strtoull(s_pc.c_str(), &ep1, 0);
        const unsigned long v_reg = std::strtoul(s_reg.c_str(), &ep2, 0);
        std::uint32_t v_val = 0U;
        if (s_val[0] == '-') {
          const long long sv = std::strtoll(s_val.c_str(), &ep3, 0);
          v_val = static_cast<std::uint32_t>(sv);
        } else {
          const unsigned long long uv = std::strtoull(s_val.c_str(), &ep3, 0);
          if (uv > 0xFFFFFFFFULL) { vf_parse_err = true; break; }
          v_val = static_cast<std::uint32_t>(uv);
        }
        if (*ep1 != '\0' || *ep2 != '\0' || *ep3 != '\0' || v_pc > 0xFFFFFFFFULL || v_reg >= max_vgpr) {
          vf_parse_err = true;
          break;
        }
        vf_entries.push_back(VgprForceEntry{
            static_cast<std::uint32_t>(v_pc), static_cast<std::uint32_t>(v_reg), v_val});
      }
      if (vf_entries.empty()) vf_parse_err = true;
    }
  }
  // R329 (default OFF, shader-VA-scoped): apply SDWA src0_abs / src0_neg to v_mov_b32_sdwa (vop=1).
  // RDNA2 ISA Sec 6.8 (p. 49) & Sec 13.3.7 Table 88 (pp. 265-266): SRC0_SEL + SRC0_SEXT extend to 32-bit,
  // then SRC0_ABS (& 0x7FFFFFFFU) and SRC0_NEG (^ 0x80000000U) act on bit 31 of the 32-bit dword before DST_SEL/DST_U.
  const bool sdwa_mov_fmod_on = r318_flag_on("PS5_SDWA_MOV_FMOD", "PS5_SDWA_MOV_FMOD_ONLY");
  // R333 (default OFF, shader-VA-scoped): range-check MUBUF loads & 32-bit atomics using runtime V# in s[srsrc..srsrc+3].
  const bool r333_load_range = r318_flag_on("PS5_MUBUF_LOAD_RANGE", "PS5_MUBUF_LOAD_RANGE_ONLY");
  auto is_mimg_atomic_op = [](std::uint32_t mop) noexcept -> bool {
    return (mop >= 15U && mop <= 31U && mop != 19U);
  };
  const std::uint32_t max_img_extra = img_extra_8_on ? static_cast<std::uint32_t>(kMaxImgExtraSlots) : 3U;
  auto decode_mimg_op = [&](std::uint32_t mw0) -> std::uint32_t {
    return mimg_op_decode_fix_on
        ? (((mw0 & 1U) << 7U) | ((mw0 >> 18U) & 0x7FU))
        : ((mw0 >> 18U) & 0xFFU);
  };
  std::uint32_t r312_mimg_tot = 0U, r312_mimg_b25 = 0U, r312_mimg_b0 = 0U;
  std::array<std::uint32_t, 128> r312_b25_op{}, r312_b0_op{};
  const int max_buf_slots = maybe_bindless_tex ? (kGuestBufferSlots - 1) : kGuestBufferSlots;
  // iter28: big shaders (0x71d02d3b00: 7.7k dwords) reload the same descriptors many times; each
  // reload made a new slot key, so the 26 buffer / 24 texture slots ran out and every later
  // binding silently fell back to slot 0 (wrong buffer -> garbage loop bounds -> loop-cap hits).
  // Descriptors loaded unchanged from the same table address now share one slot.
  // PS5_NO_DESC_DEDUP=1 restores the old per-generation keys.
  static const bool kNoDescDedup = std::getenv("PS5_NO_DESC_DEDUP") != nullptr;
  auto origin_key = [&](std::uint8_t sgpr_base, SlotKey& key) {
    if (kNoDescDedup || sgpr_base + 1U >= 108U) return;
    const DescOrigin& o0 = reg_origin[sgpr_base];
    const DescOrigin& o1 = reg_origin[sgpr_base + 1U];
    if (!o0.valid || !o1.valid || o0.gen != reg_gen[sgpr_base] || o1.gen != reg_gen[sgpr_base + 1U] ||
        o1.pbase != o0.pbase || o1.pg0 != o0.pg0 || o1.off != o0.off + 4U) return;
    key.by_origin = true; key.pbase = o0.pbase; key.pg0 = o0.pg0; key.pg1 = o0.pg1; key.off = o0.off;
  };
  auto same_key = [](const SlotKey& a, const SlotKey& b) {
    if (a.quad_defs != b.quad_defs) return false;
    if (a.by_origin || b.by_origin) {
      return a.by_origin && b.by_origin && a.pbase == b.pbase && a.pg0 == b.pg0 && a.pg1 == b.pg1 && a.off == b.off &&
             a.is_vsharp == b.is_vsharp;
    }
    return a.sgpr_base == b.sgpr_base && a.g0 == b.g0 && a.g1 == b.g1;
  };
  auto touch_s = [&](std::uint32_t sdst, std::uint32_t count) {
    ++gen_tick;
    for (std::uint32_t k = 0; k < count; ++k) {
      if (sdst + k < 108U) {
        reg_gen[sdst + k] = gen_tick;
        reg_bindless_buf[sdst + k] = -1;
      }
    }
  };

  auto bind_buf = [&](std::uint8_t sgpr_base, bool is_write, bool is_vsharp,
                      std::uint32_t word_offset) -> std::int8_t {
    const std::uint32_t g0 = (sgpr_base < 108U) ? reg_gen[sgpr_base] : 0U;
    const std::uint32_t g1 = (sgpr_base + 1U < 108U) ? reg_gen[sgpr_base + 1U] : 0U;
    SlotKey key{sgpr_base, g0, g1, is_vsharp};
    if (is_vsharp) origin_key(sgpr_base, key);
    if (is_write) {
      if (!result.uav0.active) {
        result.uav0 = MslResourceBinding{sgpr_base, true, true, true, word_offset, is_vsharp};
        uav0_key = key;
        return static_cast<std::int8_t>(kGuestBufferSlots);
      }
      if (same_key(uav0_key, key)) {
        return static_cast<std::int8_t>(kGuestBufferSlots);
      }
      if (mubuf_atomics_on) {
        // gemini 31g/31h: multi-UAV support (gated under PS5_MUBUF_ATOMICS=1).
        for (int k = 0; k < kGuestBufferSlots; ++k) {
          if (result.buffers[k].active && same_key(buf_keys[k], key)) {
            result.buffers[k].is_write = true;
            return static_cast<std::int8_t>(k);
          }
        }
        if (result.num_buffers < max_buf_slots) {
          const int k = result.num_buffers++;
          result.buffers[k] = MslResourceBinding{sgpr_base, true, true, true, word_offset, is_vsharp};
          buf_keys[k] = key;
          return static_cast<std::int8_t>(k);
        }
      }
      return static_cast<std::int8_t>(kGuestBufferSlots);
    }
    for (int k = 0; k < kGuestBufferSlots; ++k) {
      if (result.buffers[k].active && same_key(buf_keys[k], key)) {
        return static_cast<std::int8_t>(k);
      }
    }
    if (result.num_buffers < max_buf_slots) {
      const int k = result.num_buffers++;
      result.buffers[k] = MslResourceBinding{sgpr_base, true, false, true, word_offset, is_vsharp};
      buf_keys[k] = key;
      static const bool kTraceSlots = std::getenv("PS5_TRACE_SLOTS") != nullptr;
      if (kTraceSlots) std::fprintf(stderr, "[slot] buf%d pc=%u s%u vsharp=%d origin=%d p=s%u off=%#x\n", k, word_offset, sgpr_base, is_vsharp ? 1 : 0, key.by_origin ? 1 : 0, key.pbase, key.off);
      return static_cast<std::int8_t>(k);
    }
    ++result.slot_overflows;
    // iter28: slots full -> reuse the newest slot bound from the same SGPR base (usually the same
    // dynamically indexed descriptor) instead of slot 0 (an unrelated buffer).
    for (int k = static_cast<int>(result.num_buffers) - 1; k >= 0; --k) {
      if (buf_keys[k].sgpr_base == sgpr_base && buf_keys[k].is_vsharp == is_vsharp) return static_cast<std::int8_t>(k);
    }
    return 0;
  };

  static const bool kTex3dOn = [] {
    const char* e = std::getenv("PS5_TEX3D_ENABLE");
    return e == nullptr || std::atoi(e) != 0;
  }();
  auto bind_tex = [&](std::uint8_t sgpr_base, bool is_write,
                      std::uint32_t word_offset, bool is_3d = false, bool is_2d_array = false,
                      bool is_atomic_img = false) -> std::int8_t {
    const bool use_3d = kTex3dOn && is_3d;
    const bool use_2d_array = (tex2d_array_on || is_atomic_img) && is_2d_array && !use_3d;
    const std::uint32_t g0 = (sgpr_base < 108U) ? reg_gen[sgpr_base] : 0U;
    const std::uint32_t g1 = (sgpr_base + 1U < 108U) ? reg_gen[sgpr_base + 1U] : 0U;
    if (is_write) {
      if (!result.img0.active) {
        result.img0 = MslResourceBinding{sgpr_base, false, true, true, word_offset, true, use_3d, 0U, use_2d_array, is_atomic_img};
        img_keys[0] = SlotKey{sgpr_base, g0, g1, true};
        return 0;
      }
      // iter26/R322: distinct image targets get their own g_imgN (N = 1..max_img_extra).
      for (int n = 0; n <= static_cast<int>(result.num_img_extra); ++n) {
        if (img_keys[n].sgpr_base == sgpr_base && img_keys[n].g0 == g0 && img_keys[n].g1 == g1) {
          MslResourceBinding& dst_b = (n == 0) ? result.img0 : result.img_extra[n - 1];
          if (use_3d) {
            dst_b.is_3d = true;
            dst_b.is_2d_array = false;
          } else if (use_2d_array && !dst_b.is_3d) {
            dst_b.is_2d_array = true;
          }
          if (is_atomic_img) dst_b.is_atomic = true;
          return static_cast<std::int8_t>(n);
        }
      }
      if (result.num_img_extra < max_img_extra) {
        const int n = ++result.num_img_extra;
        result.img_extra[n - 1] = MslResourceBinding{sgpr_base, false, true, true, word_offset, true, use_3d, 0U, use_2d_array, is_atomic_img};
        img_keys[n] = SlotKey{sgpr_base, g0, g1, true};
        return static_cast<std::int8_t>(n);
      }
      ++result.img_extra_overflows;
      return 0;
    }
    SlotKey key{sgpr_base, g0, g1, true};
    origin_key(sgpr_base, key);
    for (int k = 0; k < kGuestTextureSlots; ++k) {
      if (result.textures[k].active && same_key(tex_keys[k], key)) {
        if (use_3d) {
          result.textures[k].is_3d = true;
          result.textures[k].is_2d_array = false;
        } else if (use_2d_array && !result.textures[k].is_3d) {
          result.textures[k].is_2d_array = true;
        }
        return static_cast<std::int8_t>(k);
      }
    }
    if (result.num_textures < kGuestTextureSlots) {
      const int k = result.num_textures++;
      result.textures[k] = MslResourceBinding{sgpr_base, false, false, true, word_offset, true, use_3d, 0U, use_2d_array};
      tex_keys[k] = key;
      static const bool kTraceSlotsT = std::getenv("PS5_TRACE_SLOTS") != nullptr;
      if (kTraceSlotsT) std::fprintf(stderr, "[slot] tex%d pc=%u s%u origin=%d parent=%u off=%#x\n", k, word_offset, sgpr_base, key.by_origin ? 1 : 0, key.pg0, key.off);
      return static_cast<std::int8_t>(k);
    }
    ++result.slot_overflows;
    for (int k = static_cast<int>(result.num_textures) - 1; k >= 0; --k) {
      if (tex_keys[k].sgpr_base == sgpr_base) return static_cast<std::int8_t>(k);
    }
    return 0;
  };

  std::vector<std::uint32_t> branch_targets;
  std::uint32_t max_branch_target = 0U;
  bool has_branches = false;
  bool has_back_edge = false;
  bool has_ds_ops = false;
  bool r287_has_gds = false;
  bool has_exec_ops = false;
  bool has_param_export = false;
  bool has_mrtz_export = false;
  bool has_img_atomic = false;

  std::size_t i = 0;
  while (i < words.size()) {
    const std::uint32_t w0 = words[i];
    if (w0 == 0U && i + 1U < words.size() && words[i + 1U] == 0U) {
      break;
    }
    RawOp op{};
    op.w0 = w0;
    op.word_offset = static_cast<std::uint32_t>(i);
    if ((w0 >> 23U) == 0x17FU) {  // SOPP
      const std::uint32_t sop = (w0 >> 16U) & 0x7FU;
      if (sop == 2U || (sop >= 4U && sop <= 9U)) {
        const std::int32_t simm16 = static_cast<std::int16_t>(w0 & 0xFFFFU);
        const std::int64_t tgt = static_cast<std::int64_t>(i + 1U) + simm16;
        if (tgt >= 0 && tgt < static_cast<std::int64_t>(words.size())) {
          has_branches = true;
          if (tgt <= static_cast<std::int64_t>(i)) has_back_edge = true;
          const std::uint32_t tgt_u = static_cast<std::uint32_t>(tgt);
          branch_targets.push_back(tgt_u);
          branch_targets.push_back(static_cast<std::uint32_t>(i + 1U));
          max_branch_target = std::max(max_branch_target, tgt_u);
        } else {
          ++result.branch_oob_count;
        }
      }
      ops.push_back(op);
      i += 1U;
      if (sop == 1U || sop == 27U || sop == 30U || sop == 31U) {
        result.reached_endpgm = true;
        if (i > max_branch_target) {
          break;
        }
      }
      continue;
    }
    if ((w0 >> 23U) == 0x17EU) {  // SOPC
      const std::uint32_t s0 = w0 & 0xFFU;
      const std::uint32_t s1 = (w0 >> 8U) & 0xFFU;
      const bool lit = (s0 == kSrcLiteralConst || s1 == kSrcLiteralConst);
      op.wc = lit ? 2U : 1U;
      if (i + op.wc > words.size()) break;
      if (lit) { op.has_lit = true; op.lit = words[i + 1U]; }
      ops.push_back(op);
      i += op.wc;
      continue;
    }
    if ((w0 >> 23U) == 0x17DU) {  // SOP1
      const std::uint32_t sop = (w0 >> 8U) & 0xFFU;
      const std::uint32_t s0 = w0 & 0xFFU;
      const std::uint32_t sdst = (w0 >> 16U) & 0x7FU;
      const bool lit = (s0 == kSrcLiteralConst);
      op.wc = lit ? 2U : 1U;
      if (i + op.wc > words.size()) break;
      if (lit) { op.has_lit = true; op.lit = words[i + 1U]; }
      if (sop >= 0x24U && sop <= 0x47U) {
        has_exec_ops = true;
      }
      if (sdst == 126U || sdst == 127U) {
        has_exec_ops = true;
      } else if (sdst < 106U) {
        const bool is64 = (sop == 4U || sop == 6U || sop == 8U || sop == 10U || sop == 0x1FU || sop == 0x21U ||
                           (scalar_mask_ops_on && sop == 0x3BU));
        touch_s(sdst, is64 ? 2U : 1U);
      }
      ops.push_back(op);
      i += op.wc;
      continue;
    }
    if ((w0 >> 26U) == 0x3EU) {  // EXP
      if (i + 2U > words.size()) break;
      op.wc = 2U;
      op.w1 = words[i + 1U];
      const std::uint8_t tgt = static_cast<std::uint8_t>((w0 >> 4U) & 0x3FU);
      const bool is_vtx_or_mesh = (stage == ShaderStage::Vertex || stage == ShaderStage::Mesh);
      if (is_vtx_or_mesh && tgt == 12U) result.has_pos_export = true;
      if (is_vtx_or_mesh && tgt == 20U) result.has_exp_prim = true;
      if (is_vtx_or_mesh && tgt >= 32U && tgt < 40U) has_param_export = true;
      if (stage == ShaderStage::Fragment && tgt == 0U) result.has_mrt0_export = true;
      if (stage == ShaderStage::Fragment && tgt == 8U && (w0 & 1U) != 0U &&
          (frag == nullptr || frag->has_depth_attachment)) {
        has_mrtz_export = true;
      }
      ops.push_back(op);
      i += 2U;
      continue;
    }
    if ((w0 >> 25U) == 0x3FU) {  // VOP1
      const std::uint32_t s0 = w0 & 0x1FFU;
      const bool lit = (s0 == kSrcLiteralConst);
      const bool ext2 = lit || (s0 == 249U || s0 == 250U || s0 == 233U || s0 == 234U);
      op.wc = ext2 ? 2U : 1U;
      if (i + op.wc > words.size()) break;
      if (lit) { op.has_lit = true; op.lit = words[i + 1U]; }
      else if (ext2) { op.w1 = words[i + 1U]; }
      ops.push_back(op);
      i += op.wc;
      continue;
    }
    if ((w0 >> 25U) == 0x3EU) {  // VOPC
      const std::uint32_t s0 = w0 & 0x1FFU;
      const bool lit = (s0 == kSrcLiteralConst);
      const bool is_sdwa = (s0 == 249U);
      const bool ext2 = lit || (is_sdwa || s0 == 250U || s0 == 233U || s0 == 234U);
      op.wc = ext2 ? 2U : 1U;
      if (i + op.wc > words.size()) break;
      if (lit) { op.has_lit = true; op.lit = words[i + 1U]; }
      else if (ext2) { op.w1 = words[i + 1U]; }
      const std::uint32_t cop = (w0 >> 17U) & 0xFFU;
      if ((cop & 0x10U) != 0U) {
        has_exec_ops = true;
      } else if (is_sdwa && ((op.w1 >> 15U) & 1U) != 0U) {
        const std::uint32_t sdst = (op.w1 >> 8U) & 0x7FU;
        if (sdst < 106U) touch_s(sdst, 1U);
      }
      ops.push_back(op);
      i += op.wc;
      continue;
    }
    if ((w0 >> 31U) == 0U) {  // VOP2
      const std::uint32_t vop = (w0 >> 25U) & 0x3FU;
      const std::uint32_t s0 = w0 & 0x1FFU;
      const bool lit = (s0 == kSrcLiteralConst || vop == 32U || vop == 33U ||
                        vop == 44U || vop == 45U || vop == 55U || vop == 56U);
      const bool ext2 = lit || (s0 == 249U || s0 == 250U || s0 == 233U || s0 == 234U);
      op.wc = ext2 ? 2U : 1U;
      if (i + op.wc > words.size()) break;
      if (lit) { op.has_lit = true; op.lit = words[i + 1U]; }
      else if (ext2) { op.w1 = words[i + 1U]; }
      ops.push_back(op);
      i += op.wc;
      continue;
    }
    const std::uint32_t enc6 = w0 >> 26U;
    if (enc6 == 0x35U || enc6 == 0x33U || enc6 == 0x36U || enc6 == 0x37U ||
        enc6 == 0x38U || enc6 == 0x3AU || enc6 == 0x3DU) {
      if (i + 2U > words.size()) break;
      op.w1 = words[i + 1U];
      op.wc = 2U;
      if (enc6 == 0x35U || enc6 == 0x33U) {
        const std::uint32_t s0 = op.w1 & 0x1FFU;
        const std::uint32_t s1 = (op.w1 >> 9U) & 0x1FFU;
        const std::uint32_t s2 = (op.w1 >> 18U) & 0x1FFU;
        if (s0 == kSrcLiteralConst || s1 == kSrcLiteralConst || s2 == kSrcLiteralConst) {
          if (i + 3U > words.size()) break;
          op.wc = 3U;
          op.has_lit = true;
          op.lit = words[i + 2U];
        }
        if (enc6 == 0x35U) {
          const std::uint32_t vop = (w0 >> 16U) & 0x3FFU;
          const std::uint32_t raw_d = w0 & 0xFFU;
          if (vop < 0x100U) {
            if ((vop & 0x10U) != 0U || raw_d == 126U || raw_d == 127U) {
              has_exec_ops = true;
            } else if (raw_d < 106U) {
              touch_s(raw_d, 1U);
            }
          }
        }
      } else if (enc6 == 0x3DU) {  // SMEM
        const std::uint8_t sbase = static_cast<std::uint8_t>((w0 & 0x3FU) * 2U);
        const std::uint32_t sdst = (w0 >> 6U) & 0x7FU;
        const std::uint32_t sop = (w0 >> 18U) & 0xFFU;
        if (sop <= 12U) {
          const bool is_vsharp = (sop >= 8U);
          const std::uint32_t ovf_before = result.slot_overflows;
          op.bound_slot = bind_buf(sbase, false, is_vsharp, op.word_offset);
          const bool overflowed = result.slot_overflows != ovf_before;
          const std::uint32_t cnt = (sop == 0U || sop == 8U) ? 1U :
                                    (sop == 1U || sop == 9U) ? 2U :
                                    (sop == 2U || sop == 10U) ? 4U :
                                    (sop == 3U || sop == 11U) ? 8U : 16U;
          if (sdst < 106U) {
            touch_s(sdst, cnt);
            // iter28: remember where a pointer-loaded descriptor came from (s_load_dwordxN, imm offset).
            const std::uint32_t soff = (op.w1 >> 25U) & 0x7FU;
            const bool imm_only = (soff >= 108U);  // same rule as the SMEM emitter (no soffset SGPR)
            if (imm_only && op.bound_slot >= 0 && op.bound_slot < kGuestBufferSlots) {
              const std::uint32_t end_dw = ((op.w1 & 0x1FFFFFU) >> 2U) + cnt;
              auto& slot_b = result.buffers[static_cast<std::size_t>(op.bound_slot)];
              if (end_dw > slot_b.max_static_smem_dw) slot_b.max_static_smem_dw = end_dw;
            }
            for (std::uint32_t k = 0; k < cnt && sdst + k < 108U; ++k) {
              DescOrigin o{};
              // Parent = the (already deduplicated) slot this SMEM reads from: the descriptor table
              // pointer for s_load, or the constant-buffer V# for s_buffer_load (descriptors stored
              // inside a constant buffer, e.g. 0x71d0359000 reloads s[8:11] from cb+0x9e0 8 times).
              if (imm_only && op.bound_slot >= 0 && !overflowed) {
                o.valid = true; o.pbase = 0; o.pg0 = static_cast<std::uint32_t>(op.bound_slot) + 1U; o.pg1 = is_vsharp ? 1U : 0U;
                o.off = (op.w1 & 0x1FFFFFU) + 4U * k; o.gen = reg_gen[sdst + k];
              }
              reg_origin[sdst + k] = o;
            }
            // Gemini 30r: record ALL dynamic 8-dword SMEM loads as candidate bindless T# tables,
            // then lock result.bindless_tex_buf_slot at the first MIMG that consumes one (prevents
            // earlier non-texture DWORDX8 loads from hijacking bindless_tex_buf_slot).
            if (maybe_bindless_tex && !imm_only && (sop == 3U || sop == 11U) && op.bound_slot >= 0 &&
                !overflowed && (sdst & 3U) == 0U && sdst <= 100U) {
              op.is_bindless_smem = true;
              reg_bindless_buf[sdst] = op.bound_slot;
            }
          }
        }
      } else if (enc6 == 0x36U) {
        if (stage == ShaderStage::Compute && std::getenv("PS5_TRACE_PASSES")) {
          std::fprintf(stderr, "[ds] pc=%zu op=%u off=%u,%u addr=%u data=%u,%u dst=%u\n",
                       i, (w0 >> 18) & 255U, w0 & 255U, (w0 >> 8) & 255U, op.w1 & 255U,
                       (op.w1 >> 8) & 255U, (op.w1 >> 16) & 255U, op.w1 >> 24);
        }
        has_ds_ops |= (w0 & (1U << 17U)) == 0U;  // LDS, not GDS
        r287_has_gds |= (w0 & (1U << 17U)) != 0U;
      } else if (enc6 == 0x37U) {  // FLAT/GLOBAL/SCRATCH
        const std::uint32_t seg = (w0 >> 14U) & 0x3U;
        const std::uint32_t fop = (w0 >> 18U) & 0x7FU;
        if (seg != 1U && ((fop >= 24U && fop <= 31U) || fop >= 50U)) {
          result.writes_memory = true;
        }
      } else if (enc6 == 0x38U) {  // MUBUF
        const std::uint8_t srsrc = static_cast<std::uint8_t>(((op.w1 >> 16U) & 0x1FU) * 4U);
        const std::uint32_t mop = (w0 >> 18U) & 0x7FU;
        const bool is_store = (mop >= 4U && mop <= 7U) || (mop >= 24U && mop <= 31U);
        const bool is_atomic = mubuf_atomics_on && ((mop >= 48U && mop <= 64U) || (mop >= 80U && mop <= 95U));
        if (is_store || is_atomic) result.writes_memory = true;
        op.bound_slot = bind_buf(srsrc, is_store || is_atomic, true, op.word_offset);
      }
      ops.push_back(op);
      i += op.wc;
      continue;
    }
    if (enc6 == 0x3CU) {  // MIMG
      const std::uint32_t nsa = (w0 >> 1U) & 0x3U;
      const std::size_t wc = 2U + nsa;
      if (i + wc > words.size()) break;
      op.w1 = words[i + 1U];
      if (nsa > 0U) {
        op.is_nsa = true;
        op.w2 = words[i + 2U];
      }
      op.wc = static_cast<std::uint8_t>(wc);
      ++r312_mimg_tot;
      const std::uint32_t op7 = (w0 >> 18U) & 0x7FU;
      if (((w0 >> 25U) & 1U) != 0U) { ++r312_mimg_b25; ++r312_b25_op[op7]; }
      if ((w0 & 1U) != 0U) { ++r312_mimg_b0; ++r312_b0_op[op7]; }
      const std::uint32_t mop = decode_mimg_op(w0);
      const std::uint32_t mimg_dim_a = (w0 >> 3U) & 0x7U;
      const bool is_3d_mimg = (mimg_dim_a == 2U);
      const bool is_2d_array_mimg = (mimg_dim_a == 5U);
      const std::uint8_t srsrc = static_cast<std::uint8_t>(((op.w1 >> 16U) & 0x1FU) * 4U);
      const bool is_store = (mop >= 8U && mop <= 11U);
      const bool is_atomic = is_mimg_atomic_op(mop);
      const bool is_atomic_on = mimg_atomics_on && is_atomic;
      const bool is_wr_img = is_store || is_atomic_on;
      if (is_atomic_on) has_img_atomic = true;
      if (is_wr_img) result.writes_memory = true;
      if (!is_wr_img && !is_atomic && maybe_bindless_tex && srsrc < 108U && reg_bindless_buf[srsrc] >= 0) {
        if (result.bindless_tex_buf_slot < 0) {
          result.bindless_tex_buf_slot = reg_bindless_buf[srsrc];
        }
        if (reg_bindless_buf[srsrc] == result.bindless_tex_buf_slot) {
          op.is_bindless_mimg = true;
          result.has_bindless_tex = true;
          sgpr_ever_bindless[srsrc >> 2U] = true;
          op.bound_slot = -1;
        } else {
          op.bound_slot = bind_tex(srsrc, is_wr_img, op.word_offset, is_3d_mimg, is_2d_array_mimg, is_atomic_on);
        }
      } else {
        op.bound_slot = bind_tex(srsrc, is_wr_img, op.word_offset, is_3d_mimg, is_2d_array_mimg, is_atomic_on);
      }
      ops.push_back(op);
      i += wc;
      continue;
    }
    if (enc6 == 0x32U) {  // VINTRP
      ops.push_back(op);
      i += 1U;
      continue;
    }
    if ((w0 >> 28U) == 0xBU && (w0 >> 23U) < 0x17CU) {  // SOPK
      const std::uint32_t kop = (w0 >> 23U) & 0x1FU;
      const std::uint32_t sdst = (w0 >> 16U) & 0x7FU;
      op.wc = (kop == 21U) ? 2U : 1U;
      if (i + op.wc > words.size()) break;
      if (op.wc == 2U) { op.has_lit = true; op.lit = words[i + 1U]; }
      if (sdst < 106U) touch_s(sdst, 1U);
      ops.push_back(op);
      i += op.wc;
      continue;
    }
    if ((w0 >> 30U) == 0x2U) {  // SOP2
      const std::uint32_t sop = (w0 >> 23U) & 0x7FU;
      const std::uint32_t sdst = (w0 >> 16U) & 0x7FU;
      const std::uint32_t s0 = w0 & 0xFFU;
      const std::uint32_t s1 = (w0 >> 8U) & 0xFFU;
      const bool lit = (s0 == kSrcLiteralConst || s1 == kSrcLiteralConst);
      op.wc = lit ? 2U : 1U;
      if (i + op.wc > words.size()) break;
      if (lit) { op.has_lit = true; op.lit = words[i + 1U]; }
      if (sdst == 126U || sdst == 127U) {
        has_exec_ops = true;
      } else if (sdst < 106U) {
        const bool is64 = (sop == 11U || sop == 15U || sop == 17U || sop == 19U ||
                           sop == 21U || sop == 23U || sop == 25U || sop == 27U ||
                           sop == 29U || sop == 31U || sop == 33U || sop == 35U ||
                           (scalar_mask_ops_on && sop == 37U));
        touch_s(sdst, is64 ? 2U : 1U);
      }
      ops.push_back(op);
      i += op.wc;
      continue;
    }
    i += 1U;
  }
  // R312 (log-only): MIMG bit25 (SLC) & bit0 (op[7]) census grouped by low-7-bit opcode.
  if (r312_mimg_tot > 0U && shader_addr != 0ULL && (shader_addr >> 32U) != 0x71deadULL &&
      (r312_mimg_b25 > 0U || r312_mimg_b0 > 0U || shader_addr == 0x71d2f71800ULL)) {
    auto fmt_map = [](const std::array<std::uint32_t, 128>& a) {
      std::string s;
      for (std::uint32_t k = 0; k < 128U; ++k) {
        if (a[k] == 0U) continue;
        char tb[24];
        std::snprintf(tb, sizeof(tb), "%s0x%02x:%u", s.empty() ? "" : ",", k, a[k]);
        s += tb;
      }
      return s;
    };
    const char* st_s = (stage == ShaderStage::Compute) ? "CS" : ((stage == ShaderStage::Vertex) ? "VS" : "PS");
    std::fprintf(stderr, "[r312-mimg-bits] stage=%s sh=%#llx total=%u bit25=%u[%s] bit0=%u[%s]\n",
                 st_s, static_cast<unsigned long long>(shader_addr), r312_mimg_tot,
                 r312_mimg_b25, fmt_map(r312_b25_op).c_str(), r312_mimg_b0, fmt_map(r312_b0_op).c_str());
  }

  std::vector<std::uint32_t> block_starts;
  if (has_branches && !ops.empty()) {
    block_starts.push_back(0U);
    for (const std::uint32_t bt : branch_targets) {
      block_starts.push_back(bt);
    }
    std::sort(block_starts.begin(), block_starts.end());
    block_starts.erase(std::unique(block_starts.begin(), block_starts.end()), block_starts.end());
  }

  // R318 (PS5_CFG_SLOAD_FIX): CFG-aware reaching-definitions descriptor provenance.
  // Replaces linear-scan provenance for definite single-origin mismatches; records multi-path
  // CONFLICT sites on result.cfg_conflicts for runtime resolution without guessing statically.
  if ((vsharp_defs || (cfg_sload_fix_on && has_branches)) && !ops.empty()) {
    const std::size_t nops = ops.size();
    std::unordered_map<std::uint32_t, std::size_t> wo_to_idx;
    wo_to_idx.reserve(nops * 2U);
    for (std::size_t oi = 0; oi < nops; ++oi) wo_to_idx[ops[oi].word_offset] = oi;
    std::vector<std::size_t> leaders;
    leaders.push_back(0U);
    for (std::size_t oi = 0; oi < nops; ++oi) {
      const std::uint32_t w0 = ops[oi].w0;
      if ((w0 >> 23U) == 0x17FU) {
        const std::uint32_t sop = (w0 >> 16U) & 0x7FU;
        if (sop == 2U || (sop >= 4U && sop <= 9U)) {
          const std::int32_t simm16 = static_cast<std::int16_t>(w0 & 0xFFFFU);
          const std::int64_t tgt = static_cast<std::int64_t>(ops[oi].word_offset) + 1 + simm16;
          if (tgt >= 0) {
            if (const auto it = wo_to_idx.find(static_cast<std::uint32_t>(tgt)); it != wo_to_idx.end()) {
              leaders.push_back(it->second);
            }
          }
          if (oi + 1U < nops) leaders.push_back(oi + 1U);
        } else if (sop == 1U || sop == 27U || sop == 30U || sop == 31U) {
          if (oi + 1U < nops) leaders.push_back(oi + 1U);
        }
      }
    }
    std::sort(leaders.begin(), leaders.end());
    leaders.erase(std::unique(leaders.begin(), leaders.end()), leaders.end());
    const std::size_t nb = leaders.size();
    std::vector<std::size_t> op_to_blk(nops, 0U);
    for (std::size_t bi = 0; bi < nb; ++bi) {
      const std::size_t beg = leaders[bi];
      const std::size_t end = (bi + 1U < nb) ? leaders[bi + 1U] : nops;
      for (std::size_t oi = beg; oi < end; ++oi) op_to_blk[oi] = bi;
    }
    std::vector<std::vector<std::size_t>> succs(nb), preds(nb);
    auto add_edge = [&](std::size_t u, std::size_t v) {
      if (std::find(succs[u].begin(), succs[u].end(), v) == succs[u].end()) {
        succs[u].push_back(v);
        preds[v].push_back(u);
      }
    };
    for (std::size_t bi = 0; bi < nb; ++bi) {
      const std::size_t end = (bi + 1U < nb) ? leaders[bi + 1U] : nops;
      const std::size_t last = end - 1U;
      const std::uint32_t w0 = ops[last].w0;
      if ((w0 >> 23U) == 0x17FU) {
        const std::uint32_t sop = (w0 >> 16U) & 0x7FU;
        if (sop == 1U || sop == 27U || sop == 30U || sop == 31U) {
          continue;
        }
        if (sop == 2U || (sop >= 4U && sop <= 9U)) {
          const std::int32_t simm16 = static_cast<std::int16_t>(w0 & 0xFFFFU);
          const std::int64_t tgt = static_cast<std::int64_t>(ops[last].word_offset) + 1 + simm16;
          if (tgt >= 0) {
            if (const auto it = wo_to_idx.find(static_cast<std::uint32_t>(tgt)); it != wo_to_idx.end()) {
              add_edge(bi, op_to_blk[it->second]);
            }
          }
          if (sop != 2U && bi + 1U < nb) add_edge(bi, bi + 1U);
          continue;
        }
      }
      if (bi + 1U < nb) add_edge(bi, bi + 1U);
    }
    std::vector<bool> reachable(nb, false);
    std::vector<std::size_t> bfs{0U};
    reachable[0] = true;
    for (std::size_t qi = 0; qi < bfs.size(); ++qi) {
      for (const std::size_t v : succs[bfs[qi]]) {
        if (!reachable[v]) { reachable[v] = true; bfs.push_back(v); }
      }
    }
    auto op_writes_sgpr = [&](const RawOp& rop, std::uint32_t& out_dst, std::uint32_t& out_cnt) -> bool {
      // R330: SOPP and SOPC share the broad SOP2 prefix. In particular
      // s_waitcnt (bf8c) must never manufacture a new definition of s12.
      if (vsharp_defs && (rop.w0 >> 24U) == 0xBFU) return false;
      const std::uint32_t w0 = rop.w0;
      if ((w0 >> 23U) == 0x17DU) {
        const std::uint32_t sop = (w0 >> 8U) & 0xFFU;
        const std::uint32_t sdst = (w0 >> 16U) & 0x7FU;
        if (sdst < 106U) {
          const bool is64 = (sop == 4U || sop == 6U || sop == 8U || sop == 10U || sop == 0x1FU || sop == 0x21U ||
                             (scalar_mask_ops_on && sop == 0x3BU));
          out_dst = sdst; out_cnt = is64 ? 2U : 1U; return true;
        }
      } else if ((w0 >> 25U) == 0x3EU) {
        const std::uint32_t s0 = w0 & 0x1FFU;
        const std::uint32_t cop = (w0 >> 17U) & 0xFFU;
        if ((cop & 0x10U) == 0U && s0 == 249U && ((rop.w1 >> 15U) & 1U) != 0U) {
          const std::uint32_t sdst = (rop.w1 >> 8U) & 0x7FU;
          if (sdst < 106U) { out_dst = sdst; out_cnt = 1U; return true; }
        }
      } else if ((w0 >> 26U) == 0x35U) {
        const std::uint32_t vop = (w0 >> 16U) & 0x3FFU;
        const std::uint32_t raw_d = w0 & 0xFFU;
        if (vop < 0x100U && (vop & 0x10U) == 0U && raw_d < 106U) {
          out_dst = raw_d; out_cnt = 1U; return true;
        }
      } else if ((w0 >> 26U) == 0x3DU) {
        const std::uint32_t sdst = (w0 >> 6U) & 0x7FU;
        const std::uint32_t sop = (w0 >> 18U) & 0xFFU;
        if (sop <= 12U && sdst < 106U) {
          const std::uint32_t cnt = (sop == 0U || sop == 8U) ? 1U : (sop == 1U || sop == 9U) ? 2U :
                                    (sop == 2U || sop == 10U) ? 4U : (sop == 3U || sop == 11U) ? 8U : 16U;
          out_dst = sdst; out_cnt = cnt; return true;
        }
      } else if ((w0 >> 28U) == 0xBU && (w0 >> 23U) < 0x17CU) {
        const std::uint32_t sdst = (w0 >> 16U) & 0x7FU;
        if (sdst < 106U) { out_dst = sdst; out_cnt = 1U; return true; }
      } else if ((w0 >> 30U) == 0x2U) {
        const std::uint32_t sop = (w0 >> 23U) & 0x7FU;
        const std::uint32_t sdst = (w0 >> 16U) & 0x7FU;
        if (sdst < 106U) {
          const bool is64 = (sop == 11U || sop == 15U || sop == 17U || sop == 19U ||
                             sop == 21U || sop == 23U || sop == 25U || sop == 27U ||
                             sop == 29U || sop == 31U || sop == 33U || sop == 35U ||
                             (scalar_mask_ops_on && sop == 37U));
          out_dst = sdst; out_cnt = is64 ? 2U : 1U; return true;
        }
      }
      return false;
    };
    using DefSet = std::vector<std::int32_t>;
    auto merge_defs = [](DefSet& dst, const DefSet& src) -> bool {
      bool changed = false;
      for (const std::int32_t v : src) {
        if (dst.size() >= 8U) break;
        if (std::find(dst.begin(), dst.end(), v) == dst.end()) {
          dst.push_back(v);
          changed = true;
        }
      }
      return changed;
    };
    using RegState = std::array<DefSet, 108>;
    std::vector<RegState> blk_in(nb), blk_out(nb);
    for (std::size_t r = 0; r < 108U; ++r) blk_in[0][r].push_back(-1);
    bool changed = true;
    for (int iter = 0; changed && iter < 64; ++iter) {
      changed = false;
      for (std::size_t bi = 0; bi < nb; ++bi) {
        if (!reachable[bi]) continue;
        if (bi > 0U) {
          for (const std::size_t p : preds[bi]) {
            if (!reachable[p]) continue;
            for (std::size_t r = 0; r < 108U; ++r) {
              if (merge_defs(blk_in[bi][r], blk_out[p][r])) changed = true;
            }
          }
        }
        RegState cur = blk_in[bi];
        const std::size_t beg = leaders[bi];
        const std::size_t end = (bi + 1U < nb) ? leaders[bi + 1U] : nops;
        for (std::size_t oi = beg; oi < end; ++oi) {
          std::uint32_t sdst = 0U, cnt = 0U;
          if (op_writes_sgpr(ops[oi], sdst, cnt)) {
            for (std::uint32_t k = 0; k < cnt && sdst + k < 108U; ++k) {
              cur[sdst + k].clear();
              cur[sdst + k].push_back(static_cast<std::int32_t>(oi));
            }
          }
        }
        for (std::size_t r = 0; r < 108U; ++r) {
          if (blk_out[bi][r] != cur[r]) { blk_out[bi][r] = std::move(cur[r]); changed = true; }
        }
      }
    }
    // Re-run slot binding with CFG reaching definitions (linear fallback for CONFLICT / unreachable).
    result.buffers = {};
    result.textures = {};
    result.uav0 = {};
    result.img0 = {};
    result.img_extra = {};
    result.num_buffers = 0U;
    result.num_textures = 0U;
    result.num_img_extra = 0U;
    result.img_extra_overflows = 0U;
    result.slot_overflows = 0U;
    result.bindless_tex_buf_slot = -1;
    result.has_bindless_tex = false;
    result.cfg_conflicts.clear();
    result.cfg_definite_fixes = 0U;
    buf_keys = {};
    uav0_key = {};
    tex_keys = {};
    img_keys = {};
    sgpr_ever_bindless = {};
    reg_bindless_buf.fill(-1);
    std::array<std::int32_t, 108> lin_def{};
    lin_def.fill(-1);
    std::vector<bool> op_smem_overflowed(nops, false);
    auto bind_buf_k = [&](std::uint8_t sgpr_base, bool is_write, bool is_vsharp,
                          std::uint32_t word_offset, const SlotKey& key) -> std::int8_t {
      if (is_write) {
        if (!result.uav0.active) {
          result.uav0 = MslResourceBinding{sgpr_base, true, true, true, word_offset, is_vsharp};
          uav0_key = key;
          return static_cast<std::int8_t>(kGuestBufferSlots);
        }
        if (same_key(uav0_key, key)) return static_cast<std::int8_t>(kGuestBufferSlots);
        if (mubuf_atomics_on) {
          for (int k = 0; k < kGuestBufferSlots; ++k) {
            if (result.buffers[k].active && same_key(buf_keys[k], key)) {
              result.buffers[k].is_write = true;
              return static_cast<std::int8_t>(k);
            }
          }
          if (result.num_buffers < max_buf_slots) {
            const int k = result.num_buffers++;
            result.buffers[k] = MslResourceBinding{sgpr_base, true, true, true, word_offset, is_vsharp};
            buf_keys[k] = key;
            return static_cast<std::int8_t>(k);
          }
        }
        return static_cast<std::int8_t>(kGuestBufferSlots);
      }
      for (int k = 0; k < kGuestBufferSlots; ++k) {
        if (result.buffers[k].active && same_key(buf_keys[k], key)) return static_cast<std::int8_t>(k);
      }
      if (result.num_buffers < max_buf_slots) {
        const int k = result.num_buffers++;
        result.buffers[k] = MslResourceBinding{sgpr_base, true, false, true, word_offset, is_vsharp};
        buf_keys[k] = key;
        return static_cast<std::int8_t>(k);
      }
      ++result.slot_overflows;
      for (int k = static_cast<int>(result.num_buffers) - 1; k >= 0; --k) {
        if (buf_keys[k].sgpr_base == sgpr_base && buf_keys[k].is_vsharp == is_vsharp) return static_cast<std::int8_t>(k);
      }
      return 0;
    };
    auto bind_tex_k = [&](std::uint8_t sgpr_base, bool is_write, std::uint32_t word_offset,
                          bool is_3d, bool is_2d_array, const SlotKey& key,
                          bool is_atomic_img = false) -> std::int8_t {
      const bool use_3d = kTex3dOn && is_3d;
      const bool use_2d_array = (tex2d_array_on || is_atomic_img) && is_2d_array && !use_3d;
      if (is_write) {
        if (!result.img0.active) {
          result.img0 = MslResourceBinding{sgpr_base, false, true, true, word_offset, true, use_3d, 0U, use_2d_array, is_atomic_img};
          img_keys[0] = key;
          return 0;
        }
        for (int n = 0; n <= static_cast<int>(result.num_img_extra); ++n) {
          if (img_keys[n].sgpr_base == key.sgpr_base && img_keys[n].g0 == key.g0 && img_keys[n].g1 == key.g1) {
            MslResourceBinding& dst_b = (n == 0) ? result.img0 : result.img_extra[n - 1];
            if (use_3d) {
              dst_b.is_3d = true;
              dst_b.is_2d_array = false;
            } else if (use_2d_array && !dst_b.is_3d) {
              dst_b.is_2d_array = true;
            }
            if (is_atomic_img) dst_b.is_atomic = true;
            return static_cast<std::int8_t>(n);
          }
        }
        if (result.num_img_extra < max_img_extra) {
          const int n = ++result.num_img_extra;
          result.img_extra[n - 1] = MslResourceBinding{sgpr_base, false, true, true, word_offset, true, use_3d, 0U, use_2d_array, is_atomic_img};
          img_keys[n] = key;
          return static_cast<std::int8_t>(n);
        }
        ++result.img_extra_overflows;
        return 0;
      }
      for (int k = 0; k < kGuestTextureSlots; ++k) {
        if (result.textures[k].active && same_key(tex_keys[k], key)) {
          if (use_3d) {
            result.textures[k].is_3d = true;
            result.textures[k].is_2d_array = false;
          } else if (use_2d_array && !result.textures[k].is_3d) {
            result.textures[k].is_2d_array = true;
          }
          return static_cast<std::int8_t>(k);
        }
      }
      if (result.num_textures < kGuestTextureSlots) {
        const int k = result.num_textures++;
        result.textures[k] = MslResourceBinding{sgpr_base, false, false, true, word_offset, true, use_3d, 0U, use_2d_array};
        tex_keys[k] = key;
        return static_cast<std::int8_t>(k);
      }
      ++result.slot_overflows;
      for (int k = static_cast<int>(result.num_textures) - 1; k >= 0; --k) {
        if (tex_keys[k].sgpr_base == sgpr_base) return static_cast<std::int8_t>(k);
      }
      return 0;
    };
    auto make_key_from_defs = [&](std::uint8_t base, bool is_vsharp, std::int32_t d0, std::int32_t d1) -> SlotKey {
      SlotKey key{base, (d0 < 0) ? 0U : static_cast<std::uint32_t>(d0 + 1),
                  (d1 < 0) ? 0U : static_cast<std::uint32_t>(d1 + 1), is_vsharp};
      if (!kNoDescDedup && is_vsharp && d0 >= 0 && d0 == d1 && static_cast<std::size_t>(d0) < nops) {
        const RawOp& dop = ops[static_cast<std::size_t>(d0)];
        if ((dop.w0 >> 26U) == 0x3DU && !op_smem_overflowed[static_cast<std::size_t>(d0)] && dop.bound_slot >= 0) {
          const std::uint32_t dsop = (dop.w0 >> 18U) & 0xFFU;
          const std::uint32_t dsdst = (dop.w0 >> 6U) & 0x7FU;
          const std::uint32_t dsoff = (dop.w1 >> 25U) & 0x7FU;
          if (dsop <= 12U && dsoff >= 108U && base >= dsdst) {
            key.by_origin = true;
            key.pbase = 0;
            key.pg0 = static_cast<std::uint32_t>(dop.bound_slot) + 1U;
            key.pg1 = (dsop >= 8U) ? 1U : 0U;
            key.off = (dop.w1 & 0x1FFFFFU) + 4U * (base - dsdst);
          }
        }
      }
      return key;
    };
    for (std::size_t bi = 0; bi < nb; ++bi) {
      RegState cur = reachable[bi] ? blk_in[bi] : RegState{};
      const std::size_t beg = leaders[bi];
      const std::size_t end = (bi + 1U < nb) ? leaders[bi + 1U] : nops;
      for (std::size_t oi = beg; oi < end; ++oi) {
        RawOp& rop = ops[oi];
        rop.is_bindless_smem = false;
        rop.is_bindless_mimg = false;
        const std::uint32_t w0 = rop.w0;
        const std::uint32_t enc6 = w0 >> 26U;
        auto resolve_use = [&](std::uint8_t base, std::uint32_t nregs, bool is_buffer, bool is_vsharp,
                               bool is_write, bool is_3d, std::int8_t& out_slot, bool& out_ovf,
                               bool is_2d_array = false, bool is_atomic_img = false) {
          const std::uint32_t ovf_before = result.slot_overflows;
          bool is_conflict = false;
          bool any_diff = false;
          bool all_entry = true;
          std::uint32_t max_def_after = 0U;
          if (reachable[bi]) {
            for (std::uint32_t k = 0; k < nregs && base + k < 108U; ++k) {
              const auto& ds = cur[base + k];
              if (ds.size() > 1U) { is_conflict = true; break; }
              const std::int32_t d = ds.empty() ? -1 : ds[0];
              if (d != lin_def[base + k]) any_diff = true;
              if (d >= 0) {
                all_entry = false;
                const std::uint32_t after = ops[static_cast<std::size_t>(d)].word_offset + ops[static_cast<std::size_t>(d)].wc;
                if (after > max_def_after) max_def_after = after;
              }
            }
          }
          const std::int32_t ld0 = (base < 108U) ? lin_def[base] : -1;
          const std::int32_t ld1 = (base + 1U < 108U) ? lin_def[base + 1U] : -1;
          SlotKey key{};
          std::uint32_t bind_wo = rop.word_offset;
          if (!reachable[bi] || is_conflict) {
            key = make_key_from_defs(base, is_vsharp, ld0, ld1);
          } else {
            const std::int32_t cd0 = (base < 108U && !cur[base].empty()) ? cur[base][0] : -1;
            const std::int32_t cd1 = (base + 1U < 108U && !cur[base + 1U].empty()) ? cur[base + 1U][0] : -1;
            key = make_key_from_defs(base, is_vsharp, cd0, cd1);
            if (any_diff) {
              bind_wo = all_entry ? 0U : max_def_after;
              ++result.cfg_definite_fixes;
            }
          }
          // R330: snapshot a definite V# immediately after its producer.
          // Keep equivalent constant-table reloads folded to fit Metal's slot
          // budget. Indexed reads must retain their own producer even when
          // a different path previously loaded the same table offset.
          if (vsharp_defs && is_buffer && is_vsharp && !is_write && reachable[bi] &&
              !is_conflict && base <= 104U) {
            std::array<std::int32_t, 4> defs{};
            for (unsigned j = 0; j < 4; ++j)
              defs[j] = cur[base + j].empty() ? -1 : cur[base + j].front();
            const bool whole = defs[0] >= 0 && defs[0] == defs[1] &&
                               defs[0] == defs[2] && defs[0] == defs[3];
            const bool indexed = enc6 == 0x38U || (rop.w1 >> 25U) < 108U;
            if (!whole || indexed || !key.by_origin) {
              key.by_origin = false;
              for (unsigned j = 0; j < 4; ++j) key.quad_defs[j] = defs[j] + 2;
            }
            if (whole && max_def_after <= rop.word_offset) bind_wo = max_def_after;
          }
          out_slot = is_buffer ? bind_buf_k(base, is_write, is_vsharp, bind_wo, key)
                               : bind_tex_k(base, is_write, bind_wo, is_3d, is_2d_array, key, is_atomic_img);
          out_ovf = (result.slot_overflows != ovf_before);
          // R332: discard the fallback before conflict patching or bindless
          // propagation. Negative slots never name a real Metal resource.
          if (overflow_zero && out_ovf && is_buffer) {
            out_slot = -2;
            std::string origins;
            for (unsigned j = 0; j < nregs && base + j < 108U; ++j) {
              origins += "[";
              for (auto d : cur[base + j])
                origins += (d < 0 ? "entry" : std::to_string(ops[d].word_offset)) + ",";
              origins += "]";
            }
            std::fprintf(stderr, "[r332-overflow] sh=%#llx pc=%u s=%u defs=%s count=%u action=%s\n",
                         static_cast<unsigned long long>(shader_addr), rop.word_offset, unsigned(base),
                         origins.c_str(), result.slot_overflows, is_write ? "drop" : "zero");
            return;
          }
          if (reachable[bi] && is_conflict) {
            MslTranslationResult::CfgConflictSite cs{};
            cs.use_word_offset = rop.word_offset;
            cs.sgpr_base = base;
            cs.is_buffer = is_buffer;
            cs.is_vsharp = is_vsharp;
            cs.is_write = is_write;
            if (is_buffer) {
              if (out_slot == static_cast<std::int8_t>(kGuestBufferSlots)) { cs.slot_kind = 2U; cs.slot_idx = 0U; }
              else { cs.slot_kind = 0U; cs.slot_idx = static_cast<std::uint8_t>(std::max<int>(0, out_slot)); }
            } else {
              if (is_write) {
                if (out_slot == 0) { cs.slot_kind = 3U; cs.slot_idx = 0U; }
                else { cs.slot_kind = 4U; cs.slot_idx = static_cast<std::uint8_t>(out_slot - 1); }
              } else {
                cs.slot_kind = 1U; cs.slot_idx = static_cast<std::uint8_t>(std::max<int>(0, out_slot));
              }
            }
            std::vector<std::int32_t> uniq_defs;
            if (base < 108U && cur[base].size() > 1U) {
              uniq_defs = cur[base];
            } else {
              for (std::uint32_t k = 0; k < nregs && base + k < 108U; ++k) {
                if (cur[base + k].size() > 1U) {
                  for (const std::int32_t d : cur[base + k]) {
                    if (std::find(uniq_defs.begin(), uniq_defs.end(), d) == uniq_defs.end()) uniq_defs.push_back(d);
                  }
                }
              }
            }
            for (const std::int32_t d : uniq_defs) {
              MslTranslationResult::CfgConflictCandidate cand{};
              cand.sgpr_base = base;
              if (d < 0) {
                cand.is_entry = true; cand.def_word_offset = 0U; cand.snap_word_offset = 0U;
              } else {
                cand.is_entry = false;
                cand.def_word_offset = ops[static_cast<std::size_t>(d)].word_offset;
                cand.snap_word_offset = ops[static_cast<std::size_t>(d)].word_offset + ops[static_cast<std::size_t>(d)].wc;
              }
              cs.candidates.push_back(cand);
            }
            if (cs.candidates.size() > 1U) result.cfg_conflicts.push_back(std::move(cs));
          }
        };
        if (enc6 == 0x3DU) {
          const std::uint8_t sbase = static_cast<std::uint8_t>((w0 & 0x3FU) * 2U);
          const std::uint32_t sdst = (w0 >> 6U) & 0x7FU;
          const std::uint32_t sop = (w0 >> 18U) & 0xFFU;
          if (sop <= 12U) {
            const bool is_vsharp = (sop >= 8U);
            bool ovf = false;
            resolve_use(sbase, is_vsharp ? 4U : 2U, true, is_vsharp, false, false, rop.bound_slot, ovf);
            op_smem_overflowed[oi] = ovf;
            const std::uint32_t cnt = (sop == 0U || sop == 8U) ? 1U : (sop == 1U || sop == 9U) ? 2U :
                                      (sop == 2U || sop == 10U) ? 4U : (sop == 3U || sop == 11U) ? 8U : 16U;
            if (sdst < 106U) {
              const std::uint32_t soff = (rop.w1 >> 25U) & 0x7FU;
              const bool imm_only = (soff >= 108U);
              if (imm_only && rop.bound_slot >= 0 && rop.bound_slot < kGuestBufferSlots) {
                const std::uint32_t end_dw = ((rop.w1 & 0x1FFFFFU) >> 2U) + cnt;
                auto& slot_b = result.buffers[static_cast<std::size_t>(rop.bound_slot)];
                if (end_dw > slot_b.max_static_smem_dw) slot_b.max_static_smem_dw = end_dw;
              }
              for (std::uint32_t k = 0; k < cnt && sdst + k < 108U; ++k) reg_bindless_buf[sdst + k] = -1;
              if (maybe_bindless_tex && !imm_only && (sop == 3U || sop == 11U) && rop.bound_slot >= 0 &&
                  !ovf && (sdst & 3U) == 0U && sdst <= 100U) {
                rop.is_bindless_smem = true;
                reg_bindless_buf[sdst] = rop.bound_slot;
              }
            }
          }
        } else if (enc6 == 0x38U) {
          const std::uint8_t srsrc = static_cast<std::uint8_t>(((rop.w1 >> 16U) & 0x1FU) * 4U);
          const std::uint32_t mop = (w0 >> 18U) & 0x7FU;
          const bool is_store = (mop >= 4U && mop <= 7U) || (mop >= 24U && mop <= 31U);
          const bool is_atomic = mubuf_atomics_on && ((mop >= 48U && mop <= 64U) || (mop >= 80U && mop <= 95U));
          bool ovf = false;
          resolve_use(srsrc, 4U, true, true, is_store || is_atomic, false, rop.bound_slot, ovf);
        } else if (enc6 == 0x3CU) {
          const std::uint32_t mop = decode_mimg_op(w0);
          const std::uint32_t mimg_dim_c = (w0 >> 3U) & 0x7U;
          const bool is_3d_mimg = (mimg_dim_c == 2U);
          const bool is_2d_array_mimg = (mimg_dim_c == 5U);
          const std::uint8_t srsrc = static_cast<std::uint8_t>(((rop.w1 >> 16U) & 0x1FU) * 4U);
          const bool is_store = (mop >= 8U && mop <= 11U);
          const bool is_atomic = is_mimg_atomic_op(mop);
          const bool is_atomic_on = mimg_atomics_on && is_atomic;
          const bool is_wr_img = is_store || is_atomic_on;
          if (!is_wr_img && !is_atomic && maybe_bindless_tex && srsrc < 108U && reg_bindless_buf[srsrc] >= 0) {
            if (result.bindless_tex_buf_slot < 0) result.bindless_tex_buf_slot = reg_bindless_buf[srsrc];
            if (reg_bindless_buf[srsrc] == result.bindless_tex_buf_slot) {
              rop.is_bindless_mimg = true;
              result.has_bindless_tex = true;
              sgpr_ever_bindless[srsrc >> 2U] = true;
              rop.bound_slot = -1;
            } else {
              bool ovf = false;
              resolve_use(srsrc, 8U, false, true, is_wr_img, is_3d_mimg, rop.bound_slot, ovf, is_2d_array_mimg, is_atomic_on);
            }
          } else {
            bool ovf = false;
            resolve_use(srsrc, 8U, false, true, is_wr_img, is_3d_mimg, rop.bound_slot, ovf, is_2d_array_mimg, is_atomic_on);
          }
        }
        std::uint32_t sdst = 0U, cnt = 0U;
        if (op_writes_sgpr(rop, sdst, cnt)) {
          for (std::uint32_t k = 0; k < cnt && sdst + k < 108U; ++k) {
            lin_def[sdst + k] = static_cast<std::int32_t>(oi);
            if (reachable[bi]) {
              cur[sdst + k].clear();
              cur[sdst + k].push_back(static_cast<std::int32_t>(oi));
            }
            if (enc6 != 0x3DU) reg_bindless_buf[sdst + k] = -1;
          }
        }
      }
    }
  }

  if (result.img_extra_overflows > 0U) {
    static std::unordered_set<std::uint64_t> s_r322_ovf_logged;
    static std::mutex s_r322_ovf_mu;
    std::lock_guard<std::mutex> lk(s_r322_ovf_mu);
    if (s_r322_ovf_logged.insert(shader_addr).second) {
      std::fprintf(stderr,
                   "[r322-img-extra-overflow] sh=0x%llx stage=%d num_img_extra=%u cap=%u overflows=%u\n",
                   static_cast<unsigned long long>(shader_addr), static_cast<int>(stage),
                   static_cast<unsigned>(result.num_img_extra), static_cast<unsigned>(max_img_extra),
                   static_cast<unsigned>(result.img_extra_overflows));
    }
  }
  result.translated_dwords = static_cast<std::uint32_t>(i);

  // Pass 2: emit native Metal Shading Language (MSL) with 64 VGPRs, 64 SGPRs, and bound resources.
  const bool r284_v256 = r284_vgpr256_enabled();
  const std::uint32_t kMask = r284_v256 ? 0xFFU : 0x7FU;
  constexpr std::uint32_t kSMask = 0x7FU;  // R285: scalar s[] index mask, independent of PS5_VGPR256
  const std::uint32_t kVN = kMask + 1U;  // Round 284: VGPR index bound (128, or 256 when PS5_VGPR256=1)
  const std::string kVNs = std::to_string(kVN) + "U";
  bool r284_movrel_used = false;
  std::vector<std::uint32_t> r285_sites;
  const bool nan_rules = fast_math_nan_rules_enabled();
  const bool fix_vopc_16bit_class = r274_fix_vopc_16bit_class_enabled();
  const bool fix_cvt_sat = r274_fix_cvt_sat_enabled();
  const bool fix_pkrtz = r274_fix_pkrtz_enabled();
  std::string body;
  body.reserve(6144U);
  body += "#include <metal_stdlib>\nusing namespace metal;\n\n";
  if (nan_rules) body += kFastMathNanHelpers;
  if (fix_vopc_16bit_class || fix_cvt_sat || fix_pkrtz) body += kR274Helpers;
  // iter27: typed buffer loads (buffer_load_format_*) convert by the V# FORMAT field (word3[18:12],
  // GFX10 unified BUF_FMT). Before, every format was read as raw dwords, so packed vertex data
  // (8_8_8_8 / 16_16 / ...) came out as garbage (UI VS mode/index bytes, positions).
  body += "static inline uint mbf_rd8(device const uint* b, uint n, uint byte_a) { uint dw = byte_a >> 2U; uint w = (dw < n) ? b[dw] : 0U; return (w >> ((byte_a & 3U) * 8U)) & 0xFFU; }\n"
          "static inline uint mbf_rd16(device const uint* b, uint n, uint byte_a) { return mbf_rd8(b, n, byte_a) | (mbf_rd8(b, n, byte_a + 1U) << 8U); }\n"
          "static inline bool mb_fmt_ok(uint f) { return (f >= 1U && f <= 19U) || (f >= 23U && f <= 29U) || (f >= 44U && f <= 49U) || (f >= 56U && f <= 61U) || (f >= 65U && f <= 71U); }\n"
          "static inline uint mbf_cvt(uint raw, uint bits, uint kind) {\n"
          "  const uint sh = 32U - bits; const int sv = as_type<int>(raw << sh) >> sh;\n"
          "  const float umax = float((1U << bits) - 1U); const float smax = float((1U << (bits - 1U)) - 1U);\n"
          "  switch (kind) {\n"
          "    case 0U: return as_type<uint>(float(raw) / umax);\n"
          "    case 1U: return as_type<uint>(max(float(sv) / smax, -1.0f));\n"
          "    case 2U: return as_type<uint>(float(raw));\n"
          "    case 3U: return as_type<uint>(float(sv));\n"
          "    case 4U: return raw;\n"
          "    case 5U: return as_type<uint>(sv);\n"
          "    default: return (bits == 16U) ? as_type<uint>(float(as_type<half>(ushort(raw)))) : raw;\n"
          "  }\n"
          "}\n"
          "static inline uint4 mb_fetch_fmt(device const uint* b, uint n, uint byte_a, uint f) {\n"
          "  uint nc = 0U, bits = 8U, kind = 0U;\n"
          "  if (f >= 1U && f <= 6U) { nc = 1U; bits = 8U; kind = f - 1U; }\n"
          "  else if (f >= 7U && f <= 13U) { nc = 1U; bits = 16U; kind = f - 7U; }\n"
          "  else if (f >= 14U && f <= 19U) { nc = 2U; bits = 8U; kind = f - 14U; }\n"
          "  else if (f >= 23U && f <= 29U) { nc = 2U; bits = 16U; kind = f - 23U; }\n"
          "  else if (f >= 56U && f <= 61U) { nc = 4U; bits = 8U; kind = f - 56U; }\n"
          "  else if (f >= 65U && f <= 71U) { nc = 4U; bits = 16U; kind = f - 65U; }\n"
          "  const bool is_int = (f >= 44U && f <= 49U) ? (f >= 48U) : (kind == 4U || kind == 5U);\n"
          "  uint4 r = uint4(0U, 0U, 0U, is_int ? 1U : 0x3f800000U);\n"
          "  if (f >= 44U && f <= 49U) {\n"
          "    const uint w = mbf_rd8(b, n, byte_a) | (mbf_rd8(b, n, byte_a + 1U) << 8U) | (mbf_rd8(b, n, byte_a + 2U) << 16U) | (mbf_rd8(b, n, byte_a + 3U) << 24U);\n"
          "    const uint k2 = f - 44U;\n"
          "    r.x = mbf_cvt(w & 0x3FFU, 10U, k2); r.y = mbf_cvt((w >> 10U) & 0x3FFU, 10U, k2);\n"
          "    r.z = mbf_cvt((w >> 20U) & 0x3FFU, 10U, k2); r.w = mbf_cvt(w >> 30U, 2U, k2);\n"
          "    return r;\n"
          "  }\n"
          "  for (uint c = 0U; c < nc; ++c) {\n"
          "    const uint raw = (bits == 8U) ? mbf_rd8(b, n, byte_a + c) : mbf_rd16(b, n, byte_a + 2U * c);\n"
          "    r[c] = mbf_cvt(raw, bits, kind);\n"
          "  }\n"
          "  return r;\n"
          "}\n"
          "static inline bool mb_fmt_is_int(uint f) {\n"
          "  return f == 5U || f == 6U || f == 11U || f == 12U || f == 18U || f == 19U ||\n"
          "         f == 27U || f == 28U || f == 31U || f == 32U || f == 48U || f == 49U ||\n"
          "         f == 50U || f == 51U || f == 60U || f == 61U || f == 69U || f == 70U ||\n"
          "         f == 72U || f == 73U || f == 75U || f == 76U;\n"
          "}\n\n";

  if (result.has_bindless_tex) {
    body += "struct GuestBindlessTex {\n"
            "  texture2d<float, access::sample> tex2d;\n"
            "  texture2d_array<float, access::sample> tex2d_arr;\n"
            "  texturecube<float, access::sample> texcube;\n"
            "  texture3d<float, access::sample> tex3d;\n"
            "};\n\n";
  }
  auto emit_resource_params = [&](std::string& dst) {
    dst += "constant uint* s_regs [[buffer(2)]]";
    for (int k = 0; k < kGuestBufferSlots; ++k) {
      if (result.buffers[k].active) {
        dst += std::string(",\n  device ") + (result.buffers[k].is_write ? "uint* g_buf" : "const uint* g_buf") +
               std::to_string(k) + " [[buffer(" + std::to_string(3 + k) + ")]]";
      }
    }
    if (result.has_bindless_tex) {
      dst += ",\n  device const GuestBindlessTex* g_bindless_tex [[buffer(" +
             std::to_string(kGuestBindlessTexBufferIndex) + ")]]";
    }
    if (result.uav0.active) {
      dst += ",\n  device uint* g_uav0 [[buffer(" + std::to_string(kGuestUavBufferIndex) + ")]]";
    }
    if (result.num_buffers > 0U || result.uav0.active || result.has_bindless_tex) {
      dst += std::string((cube334 || stores334) ? ",\n  device uint* " : ",\n  constant uint* ") +
             "g_buf_dw [[buffer(" + std::to_string(kGuestBufferLengthsIndex) + ")]]";
    }
    for (int k = 0; k < kGuestTextureSlots; ++k) {
      if (result.textures[k].active) {
        const char* ttype = result.textures[k].is_3d ? "texture3d"
                                                     : (result.textures[k].is_2d_array ? "texture2d_array" : "texture2d");
        dst += std::string(",\n  ") + ttype + "<float, access::sample> g_tex" + std::to_string(k) +
               " [[texture(" + std::to_string(k) + ")]]";
      }
    }
    if (result.img0.active) {
      const char* it0 = result.img0.is_3d ? "texture3d"
                                          : (result.img0.is_2d_array ? "texture2d_array" : "texture2d");
      const char* fmt0 = result.img0.is_atomic ? "<uint, access::read_write>" : "<float, access::write>";
      dst += std::string(",\n  ") + it0 + fmt0 + " g_img0 [[texture(" + std::to_string(kGuestTextureSlots) + ")]]";
      for (int n = 1; n <= static_cast<int>(result.num_img_extra); ++n) {
        const auto& xb = result.img_extra[n - 1];
        const char* itn = xb.is_3d ? "texture3d"
                                   : (xb.is_2d_array ? "texture2d_array" : "texture2d");
        const char* fmtn = xb.is_atomic ? "<uint, access::read_write>" : "<float, access::write>";
        dst += std::string(",\n  ") + itn + fmtn + " g_img" + std::to_string(n) + " [[texture(" +
               std::to_string(kGuestTextureSlots + n) + ")]]";
      }
    }
  };

  const bool is_mesh = (stage == ShaderStage::Mesh);
  const bool use_simd = (stage == ShaderStage::Compute || stage == ShaderStage::Fragment || is_mesh);
  // grokie iter20: wave64 detection. wave32 code uses *_b32 exec ops; any b64 exec write
  // (s_mov_b64 exec, s_*_saveexec_b64, s_and/or/..._b64 exec, s_bfm_b64 exec) means wave64.
  bool is_wave64 = false;
  for (const auto& dop : ops) {
    const std::uint32_t dw = dop.w0;
    if ((dw >> 23U) == 0x17DU) {
      const std::uint32_t sop = (dw >> 8U) & 0xFFU;
      const std::uint32_t d = (dw >> 16U) & 0x7FU;
      if ((sop >= 0x24U && sop <= 0x2BU) || (sop >= 0x37U && sop <= 0x3AU) ||
          ((sop == 4U || sop == 6U || sop == 8U) && d == 126U)) { is_wave64 = true; break; }
    } else if ((dw >> 30U) == 0x2U && (dw >> 23U) < 0x17DU) {
      const std::uint32_t sop = (dw >> 23U) & 0x7FU;
      const std::uint32_t d = (dw >> 16U) & 0x7FU;
      if (d == 126U && ((sop >= 14U && sop <= 29U && (sop & 1U) != 0U) || sop == 0x25U || sop == 11U)) {
        is_wave64 = true; break;
      }
    }
  }
  result.is_wave64 = is_wave64;
  if (is_mesh || stage == ShaderStage::Vertex) {
    // gemini 33h (Claude Rounds 124 & 129): cross-lane / EXEC / DS_APPEND / readlane census.
    std::uint32_t c_ds_app = 0, c_ds_con = 0, c_ds_ord = 0, c_ds_swz = 0, c_ds_prm = 0, c_ds_bprm = 0;
    std::uint32_t c_rfl = 0, c_rl = 0, c_rl_hi = 0, c_rl_dyn = 0, c_wl = 0, c_wl_hi = 0, c_wl_dyn = 0;
    std::uint32_t c_mbcnt = 0, c_pl16 = 0, c_dpp = 0, c_exec64 = 0, c_alloc = 0, c_leg_mul = 0;
    std::uint32_t max_rl = 0, max_wl = 0;
    for (const auto& dop : ops) {
      const std::uint32_t dw = dop.w0;
      if ((dw >> 26U) == 0x36U) {
        const std::uint32_t dsop = (dw >> 18U) & 0xFFU;
        if (dsop == 0x58U) ++c_ds_app;
        else if (dsop == 0x59U) ++c_ds_con;
        else if (dsop == 0x5BU) ++c_ds_ord;
        else if (dsop == 0x3DU) ++c_ds_swz;
        else if (dsop == 0xB6U) ++c_ds_prm;
        else if (dsop == 0xB7U) ++c_ds_bprm;
      } else if ((dw >> 25U) == 0x3FU) {
        const std::uint32_t vop1 = (dw >> 9U) & 0xFFU;
        const std::uint32_t src0 = dw & 0x1FFU;
        if (vop1 == 0x02U) ++c_rfl;
        if (src0 == 0xFAU || src0 == 0xE9U || src0 == 0xEAU) ++c_dpp;
      } else if ((dw >> 31U) == 0U) {
        const std::uint32_t vop2 = (dw >> 25U) & 0x3FU;
        const std::uint32_t src0 = dw & 0x1FFU;
        if (vop2 == 6U || vop2 == 7U) ++c_leg_mul;
        if (src0 == 0xFAU || src0 == 0xE9U || src0 == 0xEAU) ++c_dpp;
      } else if ((dw >> 26U) == 0x35U) {
        const std::uint32_t vop3 = (dw >> 16U) & 0x3FFU;
        const std::uint32_t s1 = (dop.w1 >> 9U) & 0x1FFU;
        if (vop3 == 0x106U || vop3 == 0x107U || vop3 == 0x140U) ++c_leg_mul;
        if (vop3 == 0x360U) {
          ++c_rl;
          if (s1 >= 128U && s1 <= 192U) { const std::uint32_t ln = s1 - 128U; if (ln > max_rl) max_rl = ln; if (ln >= 32U) ++c_rl_hi; }
          else if (s1 < 108U) ++c_rl_dyn;
        } else if (vop3 == 0x361U) {
          ++c_wl;
          if (s1 >= 128U && s1 <= 192U) { const std::uint32_t ln = s1 - 128U; if (ln > max_wl) max_wl = ln; if (ln >= 32U) ++c_wl_hi; }
          else if (s1 < 108U) ++c_wl_dyn;
        } else if (vop3 == 0x366U || vop3 == 0x367U) {
          ++c_mbcnt;
        } else if (vop3 == 0x377U || vop3 == 0x378U) {
          ++c_pl16;
        }
      } else if ((dw >> 23U) == 0x17DU) {
        const std::uint32_t sop1 = (dw >> 8U) & 0xFFU;
        if (sop1 == 0x24U || sop1 == 0x0BU || sop1 == 0x0FU) ++c_exec64;
      } else if ((dw >> 23U) == 0x17FU) {
        const std::uint32_t sopp = (dw >> 16U) & 0x7FU;
        if (sopp == 16U && (dw & 0xFU) == 10U) ++c_alloc;
      }
    }
    char lbuf[320];
    std::snprintf(lbuf, sizeof(lbuf),
                  "w64=%d ds(app=%u con=%u ord=%u swz=%u prm=%u bprm=%u) rfl=%u rl=%u(hi=%u,dyn=%u,max=%u) wl=%u(hi=%u,dyn=%u,max=%u) mbcnt=%u pl16=%u dpp=%u exec64=%u alloc_msg=%u leg_mul=%u",
                  is_wave64 ? 1 : 0, c_ds_app, c_ds_con, c_ds_ord, c_ds_swz, c_ds_prm, c_ds_bprm,
                  c_rfl, c_rl, c_rl_hi, c_rl_dyn, max_rl, c_wl, c_wl_hi, c_wl_dyn, max_wl,
                  c_mbcnt, c_pl16, c_dpp, c_exec64, c_alloc, c_leg_mul);
    result.lane_ops_summary = lbuf;
  }
  if (stage == ShaderStage::Compute) {
    result.entry_point = "guest_cs_main";
    body += "kernel void guest_cs_main(\n  ";
    emit_resource_params(body);
    // R287: GDS buffer at the highest free guest buffer slot (slot 25 = bindless index, skipped).
    if (r287_has_gds && r287_gds_enabled() && use_simd) {
      for (int k = kGuestBufferSlots - 2; k >= 0; --k) {
        if (!result.buffers[k].active) { result.gds_buffer_index = static_cast<std::int8_t>(3 + k); break; }
      }
      if (result.gds_buffer_index >= 0) {
        body += ",\n  device atomic_uint* g_gds [[buffer(" + std::to_string(result.gds_buffer_index) + ")]]";
      }
    }
    if (has_branches) {
      // grokie iter18: loop-cap hit counters (per pipeline slot s_regs[20]); see the CFG loop below.
      body += ",\n  constant uint* g_dispcap [[buffer(0)]]";
      body += ",\n  device atomic_uint* g_loopcap [[buffer(1)]]";
    } else if ((r319_bindless_log_on && result.has_bindless_tex) || r335_smem_log) {
      body += ",\n  device atomic_uint* g_loopcap [[buffer(1)]]";
    }
    body += ",\n  uint3 tid [[thread_position_in_threadgroup]],\n"
            "  uint3 tgid [[threadgroup_position_in_grid]],\n"
            "  uint3 gtid [[thread_position_in_grid]],\n"
            "  uint lane_id [[thread_index_in_simdgroup]],\n"
            "  uint sg_idx [[simdgroup_index_in_threadgroup]]) {\n";
    if (has_ds_ops) body += "  threadgroup uint lds[8192];\n";
    // grokie iter20: wave64 programs run as two 32-lane simdgroups. wave_hi marks the upper
    // half (wave lanes 32..63) so ballots / v_mbcnt / 64-bit lane-mask shifts use wave lanes.
    body += std::string("  const bool wave_hi = ") + (is_wave64 ? "((sg_idx & 1U) != 0U)" : "false") + ";\n";
    body += "  const uint wlane = lane_id + (wave_hi ? 32U : 0U);\n";
    body += "  (void)wave_hi; (void)wlane; (void)sg_idx;\n";
    body += "  uint v[128] = {0};\n";
    body += "  uint s[108] = {0};\n";
    body += "  bool scc = false;\n";
    body += "  uint m0 = 0U;\n";
    body += "  bool exec_on = true;\n";
    // grokie iter19: s_memrealtime = host 100 MHz time at dispatch encode (s_regs[21..22]) and
    // advances 4096 ticks per read, so GPU spin-waits on realtime (e.g. 0x71d0288100) finish
    // in a few iterations and stay monotonic across dispatches (was: 1,2,3... per thread).
    body += "  ulong shader_clk = (ulong(s_regs[22]) << 32UL) | ulong(s_regs[21]);\n";
    body += "  (void)scc; (void)exec_on; (void)gtid; (void)lane_id; (void)shader_clk;\n";
    body += "  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n";
    body += "  uint tgid_base = (s_regs[16] > 0U && s_regs[16] <= 16U) ? s_regs[16] : 16U;\n";
    body += "  uint tgid_mask = (s_regs[16] > 0U) ? s_regs[17] : 7U;\n";
    body += "  uint cur_s = tgid_base;\n";
    // R295 (default OFF, PS5_BIN0_CHUNK=1) & R309 (default OFF, PS5_CHUNK_SH=<hex,...>): s_regs[23] = base group offset of a
    // chunked 1-D dispatch, so a chunk sees the true workgroup id (0 for every unchunked dispatch).
    // Scoped strictly to matching shader_addr (bin-0 key for PS5_BIN0_CHUNK=1; listed addresses for PS5_CHUNK_SH) so all
    // other compute shaders keep untouched default MSL and cache hashes.
    bool emit_chunk_off = false;
    if (std::getenv("PS5_BIN0_CHUNK") != nullptr && std::getenv("PS5_BIN0_CHUNK")[0] == '1') {
      const char* bk = std::getenv("PS5_BIN0_UNCAP_SH");
      const std::uint64_t bin0_key = (bk != nullptr && bk[0] != '\0') ? std::strtoull(bk, nullptr, 16) : 0x71d0323c00ULL;
      if (shader_addr == bin0_key) emit_chunk_off = true;
    }
    if (!emit_chunk_off && shader_addr != 0ULL) {
      const char* r309_chunk_sh = std::getenv("PS5_CHUNK_SH");
      if (r309_chunk_sh != nullptr && r309_chunk_sh[0] != '\0') {
        const char* p = r309_chunk_sh;
        while (*p != '\0') {
          char* ep = nullptr;
          const std::uint64_t a = std::strtoull(p, &ep, 16);
          if (ep == p) { ++p; continue; }
          if (a != 0ULL && a == shader_addr) { emit_chunk_off = true; break; }
          p = ep;
        }
      }
    }
    if (emit_chunk_off)
      body += "  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x + s_regs[23]; }\n";
    else
      body += "  if ((tgid_mask & 1U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.x; }\n";
    body += "  if ((tgid_mask & 2U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.y; }\n";
    body += "  if ((tgid_mask & 4U) != 0U && cur_s < 106U) { s[cur_s++] = tgid.z; }\n";
    body += "  v[0] = tid.x; v[1] = tid.y; v[2] = tid.z;\n";
  } else if (is_mesh) {
    result.entry_point = "guest_mesh_main";
    body += "struct GuestVertexOut {\n"
            "  float4 position [[position]];\n"
            "  float4 p0;\n  float4 p1;\n  float4 p2;\n  float4 p3;\n"
            "  uint4 f0 [[flat]];\n  uint4 f1 [[flat]];\n  uint4 f2 [[flat]];\n  uint4 f3 [[flat]];\n"
            "  float4 p4;\n  float4 p5;\n  float4 p6;\n  float4 p7;\n"
            "  uint4 f4 [[flat]];\n  uint4 f5 [[flat]];\n  uint4 f6 [[flat]];\n  uint4 f7 [[flat]];\n"
            "};\n"
            "struct NggPayload {\n"
            "  uint first_subgroup;\n  uint vertex_count;\n  uint start_vertex;\n  uint instance_count;\n"
            "  uint instance_id;\n  uint base_vertex;\n  uint start_instance;\n  uint prim_type;\n  uint flags;\n"
            "};\n"
            "struct NggProbe {\n"
            "  atomic_uint count;\n"
            "  uint probe_enable;\n"
            "  atomic_uint pass_count;\n"
            "  uint pad1;\n"
            "  uint4 rec[64];\n"
            "  atomic_uint vtx_total;\n"
            "  atomic_uint vtx_nan;\n"
            "  atomic_uint vtx_oob;\n"
            "  atomic_int min_x_q;\n"
            "  atomic_int max_x_q;\n"
            "  atomic_int min_y_q;\n"
            "  atomic_int max_y_q;\n"
            "  atomic_int min_z_q;\n"
            "  atomic_int max_z_q;\n"
            "  atomic_uint vtx_exact_zero;\n"
            "  atomic_uint vtx_poisoned;\n"
            "  atomic_uint prim_total;\n"
            "  atomic_uint prim_idx_ge64;\n"
            "  atomic_uint prim_unwritten_ref;\n"
            "  atomic_uint alloc_calls;\n"
            "  atomic_uint alloc_vtx_sum;\n"
            "  atomic_uint alloc_prim_sum;\n"
            "  atomic_uint alloc_vtx_max;\n"
            "  atomic_uint alloc_prim_max;\n"
            "  atomic_uint tg_count;\n"
            "  atomic_uint tg_nan_all;\n"
            "  atomic_uint tg_nan_partial;\n"
            "  atomic_uint tg_nan_none;\n"
            "  atomic_uint unw_slot_hist[64];\n"
            "  atomic_uint nan_b1_ff82;\n"
            "  atomic_uint nan_b2_ffc2;\n"
            "  atomic_uint nan_b3_canon;\n"
            "  atomic_uint nan_b4_other;\n"
            "  atomic_uint nan_vtx_all4;\n"
            "  atomic_uint nan_vtx_part;\n"
            "  atomic_uint nan_sample_x;\n"
            "  atomic_uint nan_sample_w;\n"
            "  atomic_uint prim_nan_culled;\n"
            "  atomic_uint vtx_inf;\n"
            "  atomic_uint vtx_nan_exact;\n"
            "  atomic_uint vtx_w_small;\n"
            "  atomic_uint clip_min_x;\n"
            "  atomic_uint clip_max_x;\n"
            "  atomic_uint clip_min_y;\n"
            "  atomic_uint clip_max_y;\n"
            "  atomic_uint clip_min_z;\n"
            "  atomic_uint clip_max_z;\n"
            "  atomic_uint clip_min_w;\n"
            "  atomic_uint clip_max_w;\n"
            "};\n"
            "using GuestNggMesh = metal::mesh<GuestVertexOut, void, 64, 64, metal::topology::triangle>;\n\n"
            "[[object]] void guest_object_main(\n"
            "  object_data NggPayload& payload [[payload]],\n"
            "  mesh_grid_properties grid,\n"
            "  device const uint* guest_args [[buffer(0)]],\n"
            "  constant uint4& dispatch_cfg [[buffer(1)]],\n"
            "  device NggProbe* g_ind_cap_log [[buffer(2)]],\n"
            "  uint3 og3 [[threadgroup_position_in_grid]],\n"
            "  uint lane [[thread_index_in_threadgroup]]) {\n"
            "  if (lane != 0U) return;\n"
            "  const uint og = og3.x;\n"
            "  const uint oy = og3.y;\n"
            "  const uint a_x = guest_args[0];\n"
            "  const uint a_y = guest_args[1];\n"
            "  const uint a_z = guest_args[2];\n"
            "  const uint a_w = guest_args[3];\n"
            "  const uint ind_cap = dispatch_cfg.w & 0xFFFFFFU;\n"
            "  const uint prim_type = (dispatch_cfg.w >> 24U) & 0xFU;\n"
            "  const uint flags = (dispatch_cfg.w >> 28U) & 0xFU;\n"
            + std::string((std::getenv("PS5_MESH_INSTANCES") != nullptr && std::getenv("PS5_MESH_INSTANCES")[0] == '1')
                  // R292 (default OFF): no instance-count drop; the host bounds the object grid's instance rows.
                  ? "  if (ind_cap > 0U && a_x > ind_cap) {\n"
                  : "  if (ind_cap > 0U && (a_x > ind_cap || a_y > 1024U)) {\n") +
            "    if (og == 0U && oy == 0U) {\n"
            "      const uint ci = atomic_fetch_add_explicit(&g_ind_cap_log->count, 1U, memory_order_relaxed);\n"
            "      if (ci < 64U) { g_ind_cap_log->rec[ci] = uint4(dispatch_cfg.x, a_x, a_y, a_z); }\n"
            "    }\n"
            "    payload.first_subgroup = 0U; payload.vertex_count = 0U; payload.start_vertex = 0U; payload.instance_count = 0U;\n"
            "    payload.instance_id = 0U; payload.base_vertex = 0U; payload.start_instance = 0U; payload.prim_type = prim_type; payload.flags = flags;\n"
            "    grid.set_threadgroups_per_grid(uint3(0U, 1U, 1U));\n"
            "    return;\n"
            "  }\n"
            "  const bool is_idx = (flags & 1U) != 0U;\n"
            "  const uint vcnt = (prim_type == 4U || prim_type == 6U || prim_type == 7U) ? min(a_x, 1048576U) : min(a_x, 65536U);\n"
            "  uint total_groups = 0U;\n"
            "  if (prim_type == 6U) {\n"
            "    total_groups = (vcnt <= 2U) ? 0U : ((vcnt - 2U + 61U) / 62U);\n"
            "  } else if (prim_type == 4U || prim_type == 7U) {\n"
            "    total_groups = (vcnt + 62U) / 63U;\n"
            "  } else {\n"
            "    const uint per = max(dispatch_cfg.y, 1U);\n"
            "    total_groups = (vcnt + per - 1U) / per;\n"
            "  }\n"
            "  const uint max_per_og = max(dispatch_cfg.z, 1U);\n"
            "  const uint first = og * max_per_og;\n"
            "  const uint here = (a_y == 0U || oy >= a_y || first >= total_groups) ? 0U : min(max_per_og, total_groups - first);\n"
            "  payload.first_subgroup = first;\n"
            "  payload.vertex_count = vcnt;\n"
            "  payload.start_vertex = a_z;\n"
            "  payload.instance_count = a_y;\n"
            "  payload.instance_id = oy;\n"
            "  payload.base_vertex = is_idx ? a_w : 0U;\n"
            "  payload.start_instance = is_idx ? guest_args[4] : a_w;\n"
            "  payload.prim_type = prim_type;\n"
            "  payload.flags = flags;\n"
            "  grid.set_threadgroups_per_grid(uint3(here, 1U, 1U));\n"
            "}\n\n";
    body += "[[mesh]] void guest_mesh_main(\n"
            "  GuestNggMesh out_mesh,\n"
            "  object_data const NggPayload& payload [[payload]],\n"
            "  device const uint* g_ngg_idx [[buffer(0)]],\n"
            "  device NggProbe* g_ngg_probe [[buffer(1)]],\n"
            "  uint tid [[thread_index_in_threadgroup]],\n"
            "  uint tg [[threadgroup_position_in_grid]],\n"
            "  uint lane_id [[thread_index_in_simdgroup]],\n"
            "  uint sg_idx [[simdgroup_index_in_threadgroup]],\n  ";
    emit_resource_params(body);
    body += ") {\n";
    static const bool kMeshPoison = [] {
      const char* e = std::getenv("PS5_MESH_POISON_SLOTS");
      return e != nullptr && std::atoi(e) != 0;
    }();
    body += "  threadgroup atomic_uint tg_prim_count;\n"
            "  threadgroup atomic_uint tg_vtx_mask[2];\n"
            "  threadgroup atomic_uint tg_vtx_nan_mask[2];\n"
            "  threadgroup atomic_uint tg_vtx_exp_cnt;\n"
            "  threadgroup atomic_uint tg_vtx_nan_cnt;\n"
            "  threadgroup uint tg_prims[64];\n"
            "  if (tid == 0U) {\n"
            "    atomic_store_explicit(&tg_prim_count, 0U, memory_order_relaxed);\n"
            "    atomic_store_explicit(&tg_vtx_mask[0], 0U, memory_order_relaxed);\n"
            "    atomic_store_explicit(&tg_vtx_mask[1], 0U, memory_order_relaxed);\n"
            "    atomic_store_explicit(&tg_vtx_nan_mask[0], 0U, memory_order_relaxed);\n"
            "    atomic_store_explicit(&tg_vtx_nan_mask[1], 0U, memory_order_relaxed);\n"
            "    atomic_store_explicit(&tg_vtx_exp_cnt, 0U, memory_order_relaxed);\n"
            "    atomic_store_explicit(&tg_vtx_nan_cnt, 0U, memory_order_relaxed);\n"
            "    if (g_ngg_probe->probe_enable != 0U) { atomic_fetch_add_explicit(&g_ngg_probe->tg_count, 1U, memory_order_relaxed); }\n"
            "  }\n"
            "  threadgroup_barrier(mem_flags::mem_threadgroup);\n";
    if (has_ds_ops) body += "  threadgroup uint lds[4096];\n";
    // gemini 31d/31e: wave32 NGG shaders have two independent 32-lane simdgroups per 64-thread TG.
    body += std::string("  const bool wave_hi = ") + (is_wave64 ? "((sg_idx & 1U) != 0U)" : "false") + ";\n"
            "  const uint wlane = lane_id + (wave_hi ? 32U : 0U);\n"
            "  const uint subgroup = payload.first_subgroup + tg;\n"
            "  const uint first_vtx = payload.start_vertex + subgroup;\n"
            "  uint trap_hit = 0U;\n"
            "  (void)wave_hi; (void)wlane; (void)sg_idx; (void)subgroup; (void)trap_hit;\n"
            "  uint v[128] = {0};\n  uint s[108] = {0};\n  bool scc = false;\n"
            "  uint m0 = 0U;\n  bool exec_on = true;\n  uint shader_clk = 1U;\n"
            "  (void)scc; (void)exec_on; (void)lane_id; (void)shader_clk;\n"
            "  for (uint k = 0; k < 40; ++k) { s[k] = s_regs[k]; }\n";
    if (shader_addr != 0ULL && shader_addr == r282_ms_trace_addr()) {
      const std::string mx = std::to_string(r282_ms_trace_max()) + "U";
      body += "  device uint* r282_g = (device uint*)((device uchar*)g_ngg_probe + 4096);\n"
              "  const bool r282_on = (r282_g[0] == 0x52323832U) && (tg == r282_g[1]) && (tid < 8U);\n"
              "  device uint* r282_e = r282_g + 64U + tid * (" + mx + " * 6U);\n"
              "  uint r282_n = 0U;\n"
              "#define R282T(PC,K,A,B,C,D) if (r282_on) { if (r282_n < " + mx + ") { device uint* e_ = r282_e + r282_n * 6U; "
              "e_[0] = (PC); e_[1] = (K) | (exec_on ? 0x8000U : 0U); e_[2] = (A); e_[3] = (B); e_[4] = (C); e_[5] = (D); } "
              "r282_n++; r282_g[16U + tid] = r282_n; }\n";
    }
    body +=
            "  if (payload.prim_type == 4U || payload.prim_type == 6U || payload.prim_type == 7U) {\n"
            "    const uint step = (payload.prim_type == 6U) ? 62U : 63U;\n"
            "    const uint max_v = (payload.prim_type == 6U) ? 64U : 63U;\n"
            "    const uint first_v = subgroup * step;\n"
            "    const uint rem_v = (first_v < payload.vertex_count) ? (payload.vertex_count - first_v) : 0U;\n"
            "    const uint grp_v = min(rem_v, max_v);\n"
            "    const uint grp_p = (payload.prim_type == 6U) ? ((grp_v >= 3U) ? (grp_v - 2U) : 0U) : (grp_v / 3U);\n"
            "    s[2] = (grp_v << 12U) | (grp_p << 22U);\n" +
            std::string(is_wave64
                ? "    s[3] = (s[3] & 0xF0FF0000U) | ((sg_idx & 0xFU) << 24U) | (grp_p << 8U) | grp_v;\n"
                : "    const uint w_base = (sg_idx & 1U) * 32U;\n"
                  "    const uint w_v = (grp_v > w_base) ? min(grp_v - w_base, 32U) : 0U;\n"
                  "    const uint w_p = (grp_p > w_base) ? min(grp_p - w_base, 32U) : 0U;\n"
                  "    s[3] = (s[3] & 0xF0FF0000U) | ((sg_idx & 0xFU) << 24U) | (w_p << 8U) | w_v;\n") +
            "    uint es_vidx = payload.start_vertex + first_v + tid;\n"
            "    if ((payload.flags & 1U) != 0U) {\n"
            "      uint fetched = 0U;\n"
            "      const uint idx_bytes = s_regs[4];\n"
            "      if ((payload.flags & 2U) != 0U) {\n"
            "        if (es_vidx * 4U + 3U < idx_bytes) { fetched = g_ngg_idx[es_vidx]; }\n"
            "      } else {\n"
            "        const uint byte_off = es_vidx * 2U;\n"
            "        if (byte_off + 1U < idx_bytes) { fetched = (g_ngg_idx[byte_off >> 2U] >> ((byte_off & 2U) * 8U)) & 0xFFFFU; }\n"
            "      }\n"
            "      es_vidx = payload.base_vertex + fetched;\n"
            "    }\n"
            "    uint gi0 = tid * 3U, gi1 = tid * 3U + 1U, gi2 = tid * 3U + 2U;\n"
            "    if (payload.prim_type == 6U) {\n"
            "      const uint par = tid & 1U; gi0 = tid + par; gi1 = tid + 1U - par; gi2 = tid + 2U;\n"
            "    }\n" +
            std::string(has_ds_ops
                ? "    v[0] = (gi0 & 0xFFFFU) | ((gi1 & 0xFFFFU) << 16U);\n"
                  "    v[1] = gi2 & 0xFFFFU;\n"
                : "    v[0] = (gi0 & 0x3FFU) | ((gi1 & 0x3FFU) << 10U) | ((gi2 & 0x3FFU) << 20U);\n"
                  "    v[1] = 0U;\n") +
            "    v[2] = subgroup * ((payload.prim_type == 6U) ? 62U : 21U) + tid;\n"
            "    v[3] = 0U;\n"
            "    v[5] = es_vidx;\n"
            "    v[8] = payload.start_instance + payload.instance_id;\n"
            "  } else {\n"
            "    s[3] = (s[3] & 0xF0FF0000U) | ((sg_idx & 0xFU) << 24U) | (32U << 8U) | 32U;\n"
            "    v[0] = tid; v[3] = 0U; v[5] = first_vtx; v[8] = payload.start_instance + payload.instance_id;\n"
            "  }\n"
            "  GuestVertexOut out;\n" +
            std::string(kMeshPoison ? "  out.position = float4(as_type<float>(0x7fc0deadU));\n" : "  out.position = float4(0.0f, 0.0f, 0.0f, 1.0f);\n") +
            "  out.p0 = float4(0.0f); out.p1 = float4(1.0f); out.p2 = float4(0.0f); out.p3 = float4(0.0f);\n"
            "  out.f0 = uint4(0U); out.f1 = uint4(0U); out.f2 = uint4(0U); out.f3 = uint4(0U);\n"
            "  out.p4 = float4(0.0f); out.p5 = float4(0.0f); out.p6 = float4(0.0f); out.p7 = float4(0.0f);\n"
            "  out.f4 = uint4(0U); out.f5 = uint4(0U); out.f6 = uint4(0U); out.f7 = uint4(0U);\n"
            "  bool vtx_exported = false;\n";
  } else if (stage == ShaderStage::Vertex) {
    result.entry_point = "guest_vs_main";
    // gemini 32a/32b (Claude Round 67): general position invariance ON by default (PS5_POS_INVARIANT=0 disables)
    // so depth-prepass and depth-EQUAL color passes agree bit-for-bit on clip-space depth.
    static const bool kPosInvariant = [] {
      const char* e = std::getenv("PS5_POS_INVARIANT");
      return e == nullptr || std::atoi(e) != 0;
    }();
    body += "struct GuestVertexOut {\n";
    body += kPosInvariant ? "  float4 position [[position]] [[invariant]];\n"
                          : "  float4 position [[position]];\n";
    body += "  float4 p0;\n"
            "  float4 p1;\n"
            "  float4 p2;\n"
            "  float4 p3;\n"
            // iter26: flat (provoking-vertex) raw-bit copies of every param for v_interp_mov_f32.
            // UI über-shaders pass integer mode/flags through params; interpolating their bit
            // patterns as floats (denormals) zeroed them and sent UI clears down the wrong path.
            "  uint4 f0 [[flat]];\n"
            "  uint4 f1 [[flat]];\n"
            "  uint4 f2 [[flat]];\n"
            "  uint4 f3 [[flat]];\n"
            // iter27: 8 params (UI VS exports param0..4; param4 was dropped before).
            "  float4 p4;\n  float4 p5;\n  float4 p6;\n  float4 p7;\n"
            "  uint4 f4 [[flat]];\n  uint4 f5 [[flat]];\n  uint4 f6 [[flat]];\n  uint4 f7 [[flat]];\n"
            "  float point_size [[point_size]];\n"
            "};\n\n";
    body += "vertex GuestVertexOut guest_vs_main(\n  uint vid [[vertex_id]],\n"
            "  uint iid [[instance_id]],\n  ";
    emit_resource_params(body);
    body += ") {\n";
    body += "  uint v[128] = {0};\n";
    body += "  uint s[108] = {0};\n";
    body += "  bool scc = false;\n";
    body += "  uint m0 = 0U;\n";
    body += "  bool exec_on = true;\n";
    body += "  uint lane_id = 0U;\n";
    // iter26: vertex programs using wave-lane ops (v_mbcnt, ballots, per-lane stores) reference
    // wlane / wave_hi too; they were undeclared here and the whole VS failed to compile.
    body += "  const bool wave_hi = false; const uint wlane = lane_id; (void)wave_hi; (void)wlane;\n";
    body += "  uint shader_clk = 1U;\n";
    body += "  (void)scc; (void)exec_on; (void)lane_id; (void)shader_clk;\n";
    body += "  for (uint k = 0; k < 40; ++k) { s[k] = s_regs[k]; }\n";
    body += "  v[0] = vid; v[3] = iid; v[5] = vid; v[8] = iid;\n";
    body += "  GuestVertexOut out;\n";
    body += "  constexpr float2 fs_pos[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };\n";
    body += "  constexpr float2 fs_uv[3]  = { float2(0.0f, 1.0f), float2(2.0f, 1.0f), float2(0.0f, -1.0f) };\n";
    body += "  out.position = float4(fs_pos[vid % 3U], 0.0f, 1.0f);\n"
            "  out.point_size = 1.0f;\n";
    body += "  out.p0 = float4(fs_uv[vid % 3U], 0.0f, 1.0f);\n";
    body += "  out.p1 = float4(1.0f, 1.0f, 1.0f, 1.0f);\n";
    body += "  out.p2 = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
    body += "  out.p3 = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
    body += "  out.f0 = as_type<uint4>(out.p0); out.f1 = as_type<uint4>(out.p1);\n";
    body += "  out.f2 = as_type<uint4>(out.p2); out.f3 = as_type<uint4>(out.p3);\n";
    body += "  out.p4 = float4(0.0f); out.p5 = float4(0.0f); out.p6 = float4(0.0f); out.p7 = float4(0.0f);\n";
    body += "  out.f4 = uint4(0U); out.f5 = uint4(0U); out.f6 = uint4(0U); out.f7 = uint4(0U);\n";
  } else {
    result.entry_point = "guest_fs_main";
    body += "struct GuestVertexOut {\n"
            "  float4 position [[position]];\n"
            "  float4 p0;\n"
            "  float4 p1;\n"
            "  float4 p2;\n"
            "  float4 p3;\n"
            // iter26: flat (provoking-vertex) raw-bit copies of every param for v_interp_mov_f32.
            // UI über-shaders pass integer mode/flags through params; interpolating their bit
            // patterns as floats (denormals) zeroed them and sent UI clears down the wrong path.
            "  uint4 f0 [[flat]];\n"
            "  uint4 f1 [[flat]];\n"
            "  uint4 f2 [[flat]];\n"
            "  uint4 f3 [[flat]];\n"
            // iter27: 8 params (UI VS exports param0..4; param4 was dropped before).
            "  float4 p4;\n  float4 p5;\n  float4 p6;\n  float4 p7;\n"
            "  uint4 f4 [[flat]];\n  uint4 f5 [[flat]];\n  uint4 f6 [[flat]];\n  uint4 f7 [[flat]];\n"
            "};\n\n";
    if (mrt_mode || has_mrtz_export) {
      body += "struct GuestFragOut {\n";
      if (mrt_mode) {
        for (int n = 0; n < 8; ++n) {
          if (((frag->col_format >> (4 * n)) & 0xFU) == 0U) continue;
          const std::uint8_t kd = frag->kind[n];
          body += std::string("  ") + (kd == 1U ? "uint4" : (kd == 2U ? "int4" : "float4")) + " c" + std::to_string(n) +
                  " [[color(" + std::to_string(n) + ")]];\n";
        }
      } else {
        body += "  float4 c0 [[color(0)]];\n";
      }
      if (has_mrtz_export) {
        const char* zq = (frag != nullptr && frag->conservative_z == 1U) ? "less"
                       : (frag != nullptr && frag->conservative_z == 2U) ? "greater"
                       : "any";
        body += std::string("  float depth [[depth(") + zq + ")]];\n";
      }
      body += "};\n\n";
      body += "fragment GuestFragOut guest_fs_main(\n  GuestVertexOut in [[stage_in]],\n  ";
      if (dbg_cap) body += "device uint* g_dbg [[buffer(1)]],\n  ";
      else if (frag != nullptr && frag->cfg_probe) body += "device atomic_uint* g_cfg_probe [[buffer(1)]],\n  ";
      else if (frag != nullptr && frag->depth_probe) body += "device float4* g_z_probe [[buffer(1)]],\n  ";
    } else {
      body += "fragment float4 guest_fs_main(\n  GuestVertexOut in [[stage_in]],\n  ";
      if (frag != nullptr && frag->cfg_probe) body += "device atomic_uint* g_cfg_probe [[buffer(1)]],\n  ";
    }
    emit_resource_params(body);
    body += ",\n  bool front_facing [[front_facing]],\n  uint lane_id [[thread_index_in_simdgroup]]) {\n";
    body += "  (void)front_facing;\n";
    body += "  const bool wave_hi = false; const uint wlane = lane_id; (void)wave_hi; (void)wlane;\n";
    if (!dbg_cap && frag != nullptr && frag->cfg_probe) {
      body += "  const bool cfg_p_on = (atomic_load_explicit(&g_cfg_probe[7], memory_order_relaxed) != 0U);\n"
              "  uint cfg_p_iter = 0U;\n"
              "  uint cfg_bs[16] = {0U,0U,0U,0U,0U,0U,0U,0U,0U,0U,0U,0U,0U,0U,0U,0U};\n";  // R285 per-back-edge-site counts
    }
    body += "  uint v[128] = {0};\n";
    body += "  uint s[108] = {0};\n";
    body += "  bool scc = false;\n";
    body += "  uint m0 = 0U;\n";
    body += "  bool exec_on = true;\n";
    body += "  uint shader_clk = 1U;\n";
    body += "  (void)scc; (void)exec_on; (void)lane_id; (void)shader_clk;\n";
    body += "  for (uint k = 0; k < 32; ++k) { s[k] = s_regs[k]; }\n";
    // gemini 33z: Pack PS input VGPRs from guest SPI_PS_INPUT_ENA / SPI_PS_INPUT_ADDR (RDNA2 §3.5).
    // Previously hardcoded only v[0..3] (leaving POS_Z_FLOAT v[4] and POS_W_FLOAT v[5] at 0.0f,
    // which collapsed EXP_MRTZ depth on ps 0x71d1e02b00 & 0x71d3198b00 to -0.0f).
    const std::uint32_t ps_in_addr = (frag != nullptr) ? (frag->ps_input_addr | frag->ps_input_ena) : 0U;
    const std::uint32_t ps_in_ena = (frag != nullptr && frag->ps_input_ena != 0U) ? frag->ps_input_ena : ps_in_addr;
    if (ps_in_addr != 0U) {
      std::uint32_t vg = 0U;
      auto emit_pair = [&](int bit) {
        if ((ps_in_addr & (1U << bit)) == 0U) return;
        if ((ps_in_ena & (1U << bit)) != 0U && vg + 1U < 128U) {
          body += "  v[" + std::to_string(vg) + "] = as_type<uint>(in.p0.x);\n";
          body += "  v[" + std::to_string(vg + 1U) + "] = as_type<uint>(in.p0.y);\n";
        }
        vg += 2U;
      };
      emit_pair(0);  // PERSP_SAMPLE (I, J)
      emit_pair(1);  // PERSP_CENTER (I, J)
      emit_pair(2);  // PERSP_CENTROID (I, J)
      if ((ps_in_addr & (1U << 3)) != 0U) {  // PERSP_PULL_MODEL (I/W, J/W, 1/W)
        if ((ps_in_ena & (1U << 3)) != 0U && vg + 2U < 128U) {
          body += "  v[" + std::to_string(vg) + "] = as_type<uint>(in.p0.x * in.position.w);\n";
          body += "  v[" + std::to_string(vg + 1U) + "] = as_type<uint>(in.p0.y * in.position.w);\n";
          body += "  v[" + std::to_string(vg + 2U) + "] = as_type<uint>(in.position.w);\n";
        }
        vg += 3U;
      }
      emit_pair(4);  // LINEAR_SAMPLE (I, J)
      emit_pair(5);  // LINEAR_CENTER (I, J)
      emit_pair(6);  // LINEAR_CENTROID (I, J)
      if ((ps_in_addr & (1U << 7)) != 0U) { vg += 1U; }  // LINE_STIPPLE_TEX
      if ((ps_in_addr & (1U << 8)) != 0U) {  // POS_X_FLOAT
        if ((ps_in_ena & (1U << 8)) != 0U && vg < 128U) body += "  v[" + std::to_string(vg) + "] = as_type<uint>(in.position.x);\n";
        vg += 1U;
      }
      if ((ps_in_addr & (1U << 9)) != 0U) {  // POS_Y_FLOAT
        if ((ps_in_ena & (1U << 9)) != 0U && vg < 128U) body += "  v[" + std::to_string(vg) + "] = as_type<uint>(in.position.y);\n";
        vg += 1U;
      }
      if ((ps_in_addr & (1U << 10)) != 0U) {  // POS_Z_FLOAT
        if ((ps_in_ena & (1U << 10)) != 0U && vg < 128U) body += "  v[" + std::to_string(vg) + "] = as_type<uint>(in.position.z);\n";
        vg += 1U;
      }
      if ((ps_in_addr & (1U << 11)) != 0U) {  // POS_W_FLOAT (linear W = 1/in.position.w in MSL)
        if ((ps_in_ena & (1U << 11)) != 0U && vg < 128U) {
          body += "  v[" + std::to_string(vg) + "] = as_type<uint>((in.position.w != 0.0f) ? (1.0f / in.position.w) : 1.0f);\n";
        }
        vg += 1U;
      }
      if ((ps_in_addr & (1U << 12)) != 0U) {  // FRONT_FACE
        if ((ps_in_ena & (1U << 12)) != 0U && vg < 128U) body += "  v[" + std::to_string(vg) + "] = front_facing ? 1U : 0U;\n";
        vg += 1U;
      }
      if ((ps_in_addr & (1U << 13)) != 0U) { vg += 1U; }  // ANCILLARY
      if ((ps_in_addr & (1U << 14)) != 0U) {  // SAMPLE_COVERAGE
        if ((ps_in_ena & (1U << 14)) != 0U && vg < 128U) body += "  v[" + std::to_string(vg) + "] = 1U;\n";
        vg += 1U;
      }
      if ((ps_in_addr & (1U << 15)) != 0U) {  // POS_FIXED_PT
        if ((ps_in_ena & (1U << 15)) != 0U && vg < 128U) {
          body += "  v[" + std::to_string(vg) + "] = ((uint(in.position.y) & 0xFFFFU) << 16U) | (uint(in.position.x) & 0xFFFFU);\n";
        }
        vg += 1U;
      }
    } else {
      body += "  v[0] = as_type<uint>(in.p0.x);\n";
      body += "  v[1] = as_type<uint>(in.p0.y);\n";
      body += "  v[2] = as_type<uint>(in.position.x);\n";
      body += "  v[3] = as_type<uint>(in.position.y);\n";
    }
    body += "  float4 mrt0 = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
    if (mrt_mode || has_mrtz_export) {
      body += "  GuestFragOut fout;\n";
      // iter28: PS5_PS_DEBUG_PX=x,y picks the captured pixel (default 1920,1080).
      static const std::pair<std::string, std::string> kDbgPx = [] {
        const char* e = std::getenv("PS5_PS_DEBUG_PX");
        unsigned x = 1920U, y = 1080U;
        if (e != nullptr) std::sscanf(e, "%u,%u", &x, &y);
        return std::make_pair(std::to_string(x), std::to_string(y));
      }();
      const std::string& dbg_px_x = kDbgPx.first;
      const std::string& dbg_px_y = kDbgPx.second;
      if (dbg_cap) body += "  uint dbg_trail[48] = {0}; uint dbg_n = 0U; const bool dbg_px = (uint(in.position.x) == " + dbg_px_x + "U && uint(in.position.y) == " + dbg_px_y + "U);\n";
      if (mrt_mode) {
        for (int n = 0; n < 8; ++n) {
          if (((frag->col_format >> (4 * n)) & 0xFU) == 0U) continue;
          const std::uint8_t kd = frag->kind[n];
          body += "  fout.c" + std::to_string(n) + " = " +
                  (kd == 1U ? "uint4(0U, 0U, 0U, 1U)" : (kd == 2U ? "int4(0, 0, 0, 1)" : "float4(0.0f, 0.0f, 0.0f, 1.0f)")) + ";\n";
        }
      } else {
        body += "  fout.c0 = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
      }
      if (has_mrtz_export) {
        body += "  fout.depth = in.position.z;\n";
      }
      body += "  (void)mrt0;\n";
    }
    if (result.num_textures > 0U || result.has_bindless_tex) {
      body += "  constexpr sampler g_samp(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n";
    }
  }
  // iter25: vertex shaders that sample (VS texture fetch) also need the sampler; without it the
  // whole VS failed MSL compile ("undeclared identifier 'g_samp'") and those draws were skipped.
  if ((stage == ShaderStage::Compute || stage == ShaderStage::Vertex || is_mesh) &&
      (result.num_textures > 0U || result.has_bindless_tex)) {
    body += "  constexpr sampler g_samp(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n";
  }
  if (cube334) body += "  uint r334_idx[27]; for (uint i=0;i<27;i++) r334_idx[i]=0xffffffffU;\n";
  if (result.has_bindless_tex) {
    body += "  uint btex_idx[27];\n"
            "  for (uint bk = 0U; bk < 27U; ++bk) { btex_idx[bk] = 0xFFFFFFFFU; }\n"
            "  const uint g_bindless_cnt = g_buf_dw[" + std::to_string(kGuestBufferSlots + 1) + "];\n";
  }

  const bool cfg_probe_on = (stage == ShaderStage::Fragment && !dbg_cap && frag != nullptr && frag->cfg_probe);
  const bool use_frag_struct = mrt_mode || has_mrtz_export;
  const bool depth_probe_on = (stage == ShaderStage::Fragment && !dbg_cap && !cfg_probe_on && use_frag_struct && frag != nullptr && frag->depth_probe && has_mrtz_export);
  const std::string cfg_p_flush = cfg_probe_on
      ? (std::string("if (cfg_p_on) { const uint sg_px = simd_sum(1U); const uint sg_it = simd_sum(cfg_p_iter); const uint sg_mx = simd_max(cfg_p_iter); ") +
         (has_branches ? "const uint sg_bk = simd_max(cfg_back); " : "const uint sg_bk = 0U; ") +
         "if (simd_is_first()) { atomic_fetch_add_explicit(&g_cfg_probe[0], sg_px, memory_order_relaxed); atomic_fetch_add_explicit(&g_cfg_probe[1], sg_it, memory_order_relaxed); atomic_fetch_max_explicit(&g_cfg_probe[2], sg_mx, memory_order_relaxed); atomic_fetch_max_explicit(&g_cfg_probe[6], sg_bk, memory_order_relaxed); } "
         "for (uint bk = 0U; bk < 16U; ++bk) { const uint bs_s = simd_sum(cfg_bs[bk]); const uint bs_m = simd_max(cfg_bs[bk]); "
         "if (simd_is_first() && bs_s != 0U) { atomic_fetch_add_explicit(&g_cfg_probe[16U + bk], bs_s, memory_order_relaxed); "
         "atomic_fetch_max_explicit(&g_cfg_probe[32U + bk], bs_m, memory_order_relaxed); } } } ")
      : (depth_probe_on
         ? "if (g_z_probe[64].x != 0.0f) { const uint zsl = ((uint(in.position.x) >> 5U) & 7U) * 8U + ((uint(in.position.y) >> 5U) & 7U); g_z_probe[zsl] = float4(in.position.z, fout.depth, in.position.x, in.position.y); } "
         : "");
  const std::string fs_ret = !use_frag_struct
      ? (cfg_probe_on ? (std::string("{ ") + cfg_p_flush + "return mrt0; }\n") : "return mrt0;\n")
      : (!dbg_cap ? ((cfg_probe_on || depth_probe_on) ? (std::string("{ ") + cfg_p_flush + "return fout; }\n") : "return fout;\n") :
      "{ if (dbg_px) { g_dbg[0] = 0xDB6DB6DBU; g_dbg[1] = dbg_n; for (uint q = 0U; q < 48U; ++q) g_dbg[2U + q] = dbg_trail[q]; "
      "for (uint q = 0U; q < 128U; ++q) g_dbg[50U + q] = v[q]; for (uint q = 0U; q < 108U; ++q) g_dbg[178U + q] = s[q]; "
      "g_dbg[286] = exec_on ? 1U : 0U; g_dbg[287] = as_type<uint>(fout.c0.x); g_dbg[288] = as_type<uint>(fout.c0.y); "
      "g_dbg[289] = as_type<uint>(fout.c0.z); g_dbg[290] = as_type<uint>(fout.c0.w); "
      "g_dbg[291] = as_type<uint>(in.p0.x); g_dbg[292] = as_type<uint>(in.p0.y); g_dbg[293] = as_type<uint>(in.p0.z); g_dbg[294] = as_type<uint>(in.p0.w); "
      "g_dbg[295] = as_type<uint>(in.p1.x); g_dbg[296] = as_type<uint>(in.p1.y); g_dbg[297] = as_type<uint>(in.p1.z); g_dbg[298] = as_type<uint>(in.p1.w); "
      "g_dbg[299] = in.f1.x; g_dbg[300] = in.f1.y; g_dbg[301] = in.f1.z; g_dbg[302] = in.f1.w; } return fout; }\n");

  auto u32 = [&](std::uint16_t src, bool hl, std::uint32_t lit) {
    return emit_msl_src_u32(src, hl, lit, kMask);
  };
  auto u64_hi = [&](std::uint32_t s_raw, bool hl, std::uint32_t lit) -> std::string {
    if (s_raw < 107U) return "s[" + std::to_string(s_raw + 1U) + "]";
    if (s_raw == 126U || s_raw == 127U) return u32(static_cast<std::uint16_t>(s_raw), false, 0U);
    if (s_raw >= 193U && s_raw <= 208U) return "0xFFFFFFFFU";
    if (s_raw == 255U && hl) return (lit & 0x80000000U) ? "0xFFFFFFFFU" : "0U";
    return "0U";
  };
  auto f32 = [&](std::uint16_t src, bool hl, std::uint32_t lit) {
    return emit_msl_src_f32(src, hl, lit, kMask);
  };

  const std::string ind = has_branches ? "      " : "  ";
  bool cs_dbg = false;  // iter28: PS5_CS_DEBUG capture (compute + branches only)
  std::size_t next_block_idx = 0U;
  bool block_open = false;
  bool dag_ended = false;
  const bool dag_req = [] {
    const char* e = std::getenv("PS5_DAG_UNROLL");
    return e != nullptr && std::atoi(e) != 0;
  }();
  static const bool kCsDbg = std::getenv("PS5_CS_DEBUG") != nullptr;
  cs_dbg = has_branches && kCsDbg && stage == ShaderStage::Compute;
  const bool use_dag = dag_req && has_branches && !has_back_edge && !cs_dbg && !dbg_cap;
  result.has_branches = has_branches;
  result.has_back_edge = has_back_edge;
  result.dag_unrolled = use_dag;
  if (use_dag) {
    // gemini 33t (Claude Round 198): pure forward DAG (0 back-edges) emitted as ascending
    // if (pc == B) blocks with no loop and no switch(pc) state machine.
    body += "  uint pc = 0U;\n";
  } else if (has_branches) {
    // grokie iter18: every backward branch/loop runs inside this CFG dispatcher, so one counter
    // bounds all loops of the shader. Cap = PS5_SHADER_LOOP_CAP block steps per invocation
    // (default 4096, the old fixed bound). Compute shaders additionally take a per-dispatch cap
    // from g_dispcap[3] (the backend / GPU args validator scales it down for huge grids so one
    // dispatch's total work is bounded) and count cap hits in g_loopcap[s_regs[20]].
    static const std::uint32_t kLoopCap = [] {
      const char* e = std::getenv("PS5_SHADER_LOOP_CAP");
      const unsigned long v = e != nullptr ? std::strtoul(e, nullptr, 0) : 4096UL;
      return static_cast<std::uint32_t>(std::clamp<unsigned long>(v, 16UL, 1UL << 24));
    }();
    const std::string cap_s = std::to_string(kLoopCap) + "U";
    body += "  uint pc = 0U;\n";
    body += "  bool cfg_run = true;\n";
    body += "  uint cfg_back = 0U;\n";
    if (stage == ShaderStage::Compute) {
      body += "  const uint cfg_cap = (g_dispcap[3] != 0U) ? min(g_dispcap[3], " + cap_s + ") : " + cap_s + ";\n";
    } else {
      // grokie iter23: graphics stages have no per-draw budget, so a looping pixel shader over a
      // 4K target could run 4096 back-edges per pixel for tens of seconds. Separate, lower cap:
      // PS5_SHADER_LOOP_CAP_GFX (default 256, clamp 16..PS5_SHADER_LOOP_CAP).
      static const std::uint32_t kGfxCap = [] {
        const char* e = std::getenv("PS5_SHADER_LOOP_CAP_GFX");
        const unsigned long v = e != nullptr ? std::strtoul(e, nullptr, 0) : 256UL;
        return static_cast<std::uint32_t>(std::clamp<unsigned long>(v, 16UL, kLoopCap));
      }();
      body += "  const uint cfg_cap = " + std::to_string(kGfxCap) + "U;\n";
    }
    // iter28: PS5_CS_DEBUG=1 -> every compute shader records a 16-entry pc trail and the last
    // back-edge source; the first thread of each loop-cap slot that hits the cap dumps
    // pc/trail/exec/scc/s0..107/v0..127 into g_loopcap[8192 + slot*512 ...] (see metal_backend).
    if (cs_dbg) body += "  uint dbg_lb = 0xFFFFFFFFU; uint dbg_tr[16] = {0}; uint dbg_tn = 0U;\n";
    body += "  for (uint cfg_step = 0U; cfg_run; ++cfg_step) {\n";
    const bool loopcap64 = [] {
      const char* e = std::getenv("PS5_LOOPCAP64");
      return e != nullptr && std::atoi(e) != 0;
    }();
    if (cs_dbg) {
      body += "    if (cfg_back >= cfg_cap || cfg_step >= 1048576U) {\n"
              "      const uint dsl = min(s_regs[20], 4095U);\n";
      if (loopcap64) {
        body += "      if (atomic_fetch_add_explicit(&g_loopcap[dsl], 1U, memory_order_relaxed) == 0xFFFFFFFFU) atomic_fetch_add_explicit(&g_loopcap[8192U + dsl * 512U + 272U], 1U, memory_order_relaxed);\n";
      } else {
        body += "      atomic_fetch_add_explicit(&g_loopcap[dsl], 1U, memory_order_relaxed);\n";
      }
      body += "      atomic_store_explicit(&g_loopcap[4096U + dsl], dbg_lb, memory_order_relaxed);\n"
              "      device atomic_uint* dd = g_loopcap + 8192U + dsl * 512U;\n"
              "      atomic_fetch_add_explicit(&dd[300U + (dbg_lb % 200U)], 1U, memory_order_relaxed);\n"
              "      if (atomic_exchange_explicit(&dd[0], 0xDB6DB6DBU, memory_order_relaxed) == 0U) {\n"
              "        atomic_store_explicit(&dd[1], cfg_back, memory_order_relaxed); atomic_store_explicit(&dd[2], cfg_step, memory_order_relaxed);\n"
              "        atomic_store_explicit(&dd[3], pc, memory_order_relaxed); atomic_store_explicit(&dd[4], dbg_lb, memory_order_relaxed);\n"
              "        atomic_store_explicit(&dd[5], exec_on ? 1U : 0U, memory_order_relaxed); atomic_store_explicit(&dd[6], scc ? 1U : 0U, memory_order_relaxed);\n"
              "        atomic_store_explicit(&dd[7], gtid.x | (gtid.y << 16U), memory_order_relaxed); atomic_store_explicit(&dd[8], dbg_tn, memory_order_relaxed);\n"
              "        for (uint k = 0U; k < 16U; ++k) atomic_store_explicit(&dd[9U + k], dbg_tr[(dbg_tn + k) & 15U], memory_order_relaxed);\n"
              "        for (uint k = 0U; k < 108U; ++k) atomic_store_explicit(&dd[32U + k], s[k], memory_order_relaxed);\n"
              "        for (uint k = 0U; k < 128U; ++k) atomic_store_explicit(&dd[140U + k], v[k], memory_order_relaxed);\n"
              "        atomic_store_explicit(&dd[268U], cfg_cap, memory_order_relaxed);\n"
              "      }\n"
              "      break;\n"
              "    }\n";
      body += "    dbg_tr[dbg_tn & 15U] = pc; ++dbg_tn;\n";
    } else if (stage == ShaderStage::Compute) {
      // grokie iter19: the cap now counts loop back-edges (cfg_back), not every block step, so
      // long straight-line shaders with many blocks are no longer cut off (false cap hits).
      // cfg_step keeps an absolute safety bound of 1M block steps.
      // gemini 31n (Claude Round 38): also record capped loop PC into g_loopcap[4096 + dsl].
      if (loopcap64) {
        body += "    if (cfg_back >= cfg_cap || cfg_step >= 1048576U) { const uint dsl = min(s_regs[20], 4095U); if (atomic_fetch_add_explicit(&g_loopcap[dsl], 1U, memory_order_relaxed) == 0xFFFFFFFFU) atomic_fetch_add_explicit(&g_loopcap[8192U + dsl * 512U + 272U], 1U, memory_order_relaxed); atomic_store_explicit(&g_loopcap[4096U + dsl], pc, memory_order_relaxed); break; }\n";
      } else {
        body += "    if (cfg_back >= cfg_cap || cfg_step >= 1048576U) { const uint dsl = min(s_regs[20], 4095U); atomic_fetch_add_explicit(&g_loopcap[dsl], 1U, memory_order_relaxed); atomic_store_explicit(&g_loopcap[4096U + dsl], pc, memory_order_relaxed); break; }\n";
      }
    } else {
      if (cfg_probe_on) {
        // grok r283: also record the capped loop PC (g_cfg_probe[8]) and capped lane count (g_cfg_probe[9]) so
        // PS5_PS_LOOP_PROBE can report cap_pc/hits per guest PS (probe builds only; default off).
        body += "    if (cfg_back >= cfg_cap || cfg_step >= 1048576U) { if (cfg_p_on) { const uint cl_n = simd_sum(1U); if (simd_is_first()) { atomic_fetch_add_explicit(&g_cfg_probe[5], 1U, memory_order_relaxed); atomic_fetch_add_explicit(&g_cfg_probe[9], cl_n, memory_order_relaxed); atomic_store_explicit(&g_cfg_probe[8], pc, memory_order_relaxed); } } break; }\n";
      } else {
        body += "    if (cfg_back >= cfg_cap || cfg_step >= 1048576U) { break; }\n";
      }
    }
    if (dbg_cap) body += "    if (dbg_px && dbg_n < 48U) { dbg_trail[dbg_n] = pc; } ++dbg_n;\n";
    if (cfg_probe_on) {
      body += "    if (cfg_p_on) { ++cfg_p_iter; const uint pc_lo = simd_min(pc); const uint pc_hi = simd_max(pc); if (simd_is_first()) { atomic_fetch_add_explicit(&g_cfg_probe[3], 1U, memory_order_relaxed); if (pc_lo != pc_hi) atomic_fetch_add_explicit(&g_cfg_probe[4], 1U, memory_order_relaxed); } }\n";
    }
    body += "    switch (pc) {\n";
  }

  // grokie iter19: DPP16 / DPP8 source swizzles (row_shr/row_shl/row_ror/quad_perm/mirror/
  // row_share/row_xmask, DPP8 lane selects). Previously ignored (the source lane was the
  // thread itself), which broke wave reductions such as the light-mask OR in 0x71d02d3b00.
  // Returns the prefix that defines dpp_t (swizzled src0) and dpp_ok (lane writes).
  auto emit_dpp_prefix = [&](std::uint16_t raw_s0, std::uint32_t dw1) -> std::string {
    const std::string vx = "v[" + std::to_string((dw1 & 0xFFU) & kMask) + "]";
    std::string src = "lane_id", valid = "true", ok = "true";
    if (raw_s0 == 250U) {
      const std::uint32_t ctrl = (dw1 >> 8U) & 0x1FFU;
      const bool bound = ((dw1 >> 19U) & 1U) != 0U;
      const std::uint32_t bank_mask = (dw1 >> 24U) & 0xFU;
      const std::uint32_t row_mask = (dw1 >> 28U) & 0xFU;
      const std::string n = std::to_string(ctrl & 0xFU) + "U";
      if (ctrl <= 0xFFU) {
        src = "((lane_id & ~3U) | ((" + std::to_string(ctrl) + "U >> (2U * (lane_id & 3U))) & 3U))";
      } else if (ctrl >= 0x101U && ctrl <= 0x10FU) {  // row_shl
        src = "(lane_id + " + n + ")"; valid = "(((lane_id & 15U) + " + n + ") < 16U)";
      } else if (ctrl >= 0x111U && ctrl <= 0x11FU) {  // row_shr
        src = "(lane_id - " + n + ")"; valid = "((lane_id & 15U) >= " + n + ")";
      } else if (ctrl >= 0x121U && ctrl <= 0x12FU) {  // row_ror
        src = "((lane_id & ~15U) | (((lane_id & 15U) - " + n + ") & 15U))";
      } else if (ctrl == 0x140U) {
        src = "((lane_id & ~15U) | (15U - (lane_id & 15U)))";
      } else if (ctrl == 0x141U) {
        src = "((lane_id & ~7U) | (7U - (lane_id & 7U)))";
      } else if (ctrl >= 0x150U && ctrl <= 0x15FU) {  // row_share
        src = "((lane_id & ~15U) | " + n + ")";
      } else if (ctrl >= 0x160U && ctrl <= 0x16FU) {  // row_xmask
        src = "((lane_id & ~15U) | ((lane_id & 15U) ^ " + n + "))";
      }
      std::string mask = "";
      if (row_mask != 0xFU) mask += " && (((" + std::to_string(row_mask) + "U >> (lane_id >> 4U)) & 1U) != 0U)";
      if (bank_mask != 0xFU) mask += " && (((" + std::to_string(bank_mask) + "U >> ((lane_id >> 2U) & 3U)) & 1U) != 0U)";
      ok = std::string(bound ? "true" : "dpp_v") + mask;
    } else {  // DPP8
      src = "((lane_id & ~7U) | ((" + std::to_string(dw1) + "U >> (8U + 3U * (lane_id & 7U))) & 7U))";
    }
    return ind + "{ uint dpp_l = " + src + "; bool dpp_v = " + valid + "; uint dpp_t = simd_shuffle(" + vx +
           ", ushort(dpp_l & 31U)); if (!dpp_v) dpp_t = 0U; bool dpp_ok = " + ok + "; (void)dpp_ok;\n";
  };
  auto dpp_subst = [&](std::string e, std::uint32_t dw1) {
    const std::string vx = "v[" + std::to_string((dw1 & 0xFFU) & kMask) + "]";
    for (std::size_t pos = e.find(vx); pos != std::string::npos; pos = e.find(vx, pos + 5U)) e.replace(pos, vx.size(), "dpp_t");
    return e;
  };
  // grokie iter19: v_readfirstlane must read the first lane with EXEC set, not the first
  // Metal-active thread (exec-off threads still execute the translated code).
  auto emit_readfirstlane = [&](std::uint32_t sdst, const std::string& src) -> std::string {
    if (!use_simd) return ind + "s[" + std::to_string(sdst) + "] = " + src + ";\n";
    if (!has_exec_ops) return ind + "s[" + std::to_string(sdst) + "] = simd_broadcast_first(" + src + ");\n";
    return ind + "{ uint rfl_v = " + src + "; uint rfl_l = simd_min(exec_on ? uint(lane_id) : 0xFFFFFFFFU); s[" +
           std::to_string(sdst) + "] = (rfl_l < 32U) ? simd_shuffle(rfl_v, ushort(rfl_l)) : simd_broadcast_first(rfl_v); }\n";
  };
  // grokie iter20: lane masks are per-thread bools (exec_on, s[x] = ~0/0). When a VALU op reads
  // vcc/exec as *data* (v_lshrrev_b64 v, n, vcc; v_mov v, exec_lo; v_mbcnt with a mask) the real
  // wave-wide ballot is rebuilt with simd_ballot. wave64 = two simdgroups: each half only sees its
  // own 32 bits (other half reads 0). vcc_mask tracks whether vcc was last written by a VOPC/mask op.
  bool vcc_mask = false;
  auto ballot_of = [&](const std::string& cond) {
    return "uint(static_cast<simd_vote::vote_t>(simd_ballot(" + cond + ")))";
  };
  auto mask_src = [&](std::uint16_t src) -> std::string {
    if (!use_simd) return std::string();
    const bool lo = (src == 106U || src == 126U);
    const bool hi = (src == 107U || src == 127U);
    if (!lo && !hi) return std::string();
    const bool is_exec = (src >= 126U);
    if (!is_exec && !vcc_mask) return std::string();
    if (hi && !is_wave64) return std::string();
    const std::string b = ballot_of(is_exec ? std::string("exec_on") : std::string("(s[106] != 0U)"));
    if (!is_wave64) return b;
    return lo ? ("(wave_hi ? 0U : " + b + ")") : ("(wave_hi ? " + b + " : 0U)");
  };
  auto vdata = [&](std::uint16_t src, bool hl, std::uint32_t lit) -> std::string {
    std::string m = mask_src(src);
    return m.empty() ? u32(src, hl, lit) : m;
  };
  auto vdata64 = [&](std::uint16_t src, bool hl, std::uint32_t lit) -> std::string {
    if (src == 106U || src == 126U) {
      std::string lo = mask_src(src);
      std::string hi = mask_src(static_cast<std::uint16_t>(src + 1U));
      if (!lo.empty()) {
        if (hi.empty()) hi = (src == 106U) ? std::string("s[107]") : std::string("0U");
        return "(ulong(" + lo + ") | (ulong(" + hi + ") << 32UL))";
      }
    }
    return emit_msl_src_u64(src, hl, lit, kMask);
  };
  auto update_vcc_mask = [&](const RawOp& mop) {
    const std::uint32_t mw = mop.w0;
    auto touches_vcc = [](std::uint32_t d, std::uint32_t n) { return d <= 107U && d + n > 106U; };
    if ((mw >> 23U) == 0x17DU) {  // SOP1
      const std::uint32_t sop = (mw >> 8U) & 0xFFU, d = (mw >> 16U) & 0x7FU, s0r = mw & 0xFFU;
      if (!touches_vcc(d, 2U)) return;
      const bool saveexec = (sop >= 0x24U && sop <= 0x2BU) || (sop >= 0x37U && sop <= 0x3AU) ||
                            (sop >= 0x3CU && sop <= 0x4BU);
      const bool mov_mask = (sop == 3U || sop == 4U) && (s0r == 126U || s0r == 127U ||
                                                           ((s0r == 106U || s0r == 107U) && vcc_mask));
      vcc_mask = saveexec || mov_mask;
    } else if ((mw >> 30U) == 0x2U && (mw >> 23U) < 0x17DU) {  // SOP2
      const std::uint32_t sop = (mw >> 23U) & 0x7FU, d = (mw >> 16U) & 0x7FU;
      const std::uint32_t a = mw & 0xFFU, b = (mw >> 8U) & 0xFFU;
      if (!touches_vcc(d, 2U)) return;
      auto is_m = [&](std::uint32_t r) { return r == 126U || r == 127U || ((r == 106U || r == 107U) && vcc_mask); };
      vcc_mask = (sop >= 14U && sop <= 29U) && (is_m(a) || is_m(b));
    } else if ((mw >> 28U) == 0xBU && (mw >> 23U) < 0x17CU) {  // SOPK
      const std::uint32_t kop = (mw >> 23U) & 0x1FU, d = (mw >> 16U) & 0x7FU;
      if ((kop == 0U || kop == 2U || kop == 15U || kop == 16U || kop == 19U) && touches_vcc(d, 1U)) vcc_mask = false;
    } else if ((mw >> 26U) == 0x3DU) {  // SMEM
      const std::uint32_t d = (mw >> 6U) & 0x7FU;
      if (touches_vcc(d, 16U)) vcc_mask = false;
    } else if ((mw >> 25U) == 0x3EU) {  // VOPC e32 -> vcc unless v_cmpx (writes exec only) or SDWAB sdst != vcc
      const std::uint32_t cop = (mw >> 17U) & 0xFFU;
      if ((cop & 0x10U) == 0U) {
        const bool is_sdwa = ((mw & 0x1FFU) == 249U);
        const std::uint32_t sdst =
            (is_sdwa && (((mop.w1 >> 15U) & 1U) != 0U)) ? ((mop.w1 >> 8U) & 0x7FU) : 106U;
        if (touches_vcc(sdst, 2U)) vcc_mask = true;
      }
    } else if ((mw >> 26U) == 0x35U) {  // VOP3
      const std::uint32_t vop = (mw >> 16U) & 0x3FFU, d = mw & 0xFFU;
      if (vop < 0x100U) { if (touches_vcc(d, 2U)) vcc_mask = true; }
      else if ((vop == 0x182U || vop == 0x360U) && touches_vcc(d, 1U)) vcc_mask = false;
      else if ((vop == 0x30FU || vop == 0x310U || vop == 0x319U || vop == 0x328U || vop == 0x329U ||
                vop == 0x176U || vop == 0x177U) && touches_vcc((mw >> 8U) & 0x7FU, 1U)) {
        vcc_mask = false;  // VOP3b carry-out sdst (v_add_co/v_sub_co/...) — carry, not a compare mask
      }
    } else if ((mw >> 25U) == 0x3FU) {  // VOP1 v_readfirstlane_b32 sdst
      if (((mw >> 9U) & 0xFFU) == 2U && touches_vcc((mw >> 17U) & 0x7FU, 1U)) vcc_mask = false;
    }
  };

  // gemini 33k / r275: record unique unhandled & mistranslated opcodes per shader with exact counts.
  std::vector<std::pair<std::uint32_t, std::uint32_t>> unhandled_seen;
  auto note_unhandled = [&](std::uint32_t enc_tag, std::uint32_t op_num) {
    const std::uint32_t key = (enc_tag << 16U) | (op_num & 0xFFFFU);
    for (auto& kv : unhandled_seen) { if (kv.first == key) { ++kv.second; return; } }
    unhandled_seen.emplace_back(key, 1U);
  };
  auto emit_vopc_r274 = [&](std::uint32_t cop,
                            std::uint16_t s0, std::uint16_t s1,
                            const std::string& u0, const std::string& u1,
                            const std::string& f0_mod,
                            bool s0_abs, bool s0_neg, bool s1_abs, bool s1_neg,
                            bool s0_hi, bool s1_hi,
                            std::string& cond_out) -> bool {
    if (vopc_is_f64(cop)) {
      note_unhandled(18U, cop);
      return false;
    }
    const bool is_cls32 = vopc_is_class_f32(cop);
    const bool is_cls16 = vopc_is_class_f16(cop);
    const bool is_f16 = vopc_is_f16(cop);
    const bool is_i16 = vopc_is_i16(cop);
    const bool is_u16 = vopc_is_u16(cop);
    if (!is_cls32 && !is_cls16 && !is_f16 && !is_i16 && !is_u16) return false;
    if (!fix_vopc_16bit_class) {
      note_unhandled(18U, cop);
      return false;
    }
    auto ext16 = [](const std::string& u, bool hi) -> std::string {
      return hi ? ("((" + u + ") >> 16U)") : ("((" + u + ") & 0xFFFFU)");
    };
    auto ext_f16_bits = [&](std::uint16_t src, const std::string& u, bool hi, bool do_abs, bool do_neg) -> std::string {
      std::string b16 = (src >= 240U && src <= 248U)
          ? ("uint(as_type<ushort>(half(" + f32(src, false, 0) + ")))")
          : ext16(u, hi);
      if (do_abs) b16 = "(" + b16 + " & 0x7FFFU)";
      if (do_neg) b16 = "(" + b16 + " ^ 0x8000U)";
      return b16;
    };
    if (is_cls32) {
      cond_out = "g_cmp_class_f32(" + f0_mod + ", " + u1 + ")";
      return true;
    }
    if (is_cls16) {
      cond_out = "g_cmp_class_f16(" + ext_f16_bits(s0, u0, s0_hi, s0_abs, s0_neg) + ", " + u1 + ")";
      return true;
    }
    if (is_f16) {
      const std::uint32_t cc16 = (((cop & 0x20U) != 0U) ? 8U : 0U) | (cop & 0x7U);
      const std::string a16 = "float(as_type<half>(ushort(" + ext_f16_bits(s0, u0, s0_hi, s0_abs, s0_neg) + ")))";
      const std::string b16 = "float(as_type<half>(ushort(" + ext_f16_bits(s1, u1, s1_hi, s1_abs, s1_neg) + ")))";
      cond_out = emit_vcmp_cond(cc16, a16, b16, true, nan_rules);
      return true;
    }
    const std::uint32_t cc_int = cop & 0x7U;
    if (is_i16) {
      const std::string a16 = "int(as_type<short>(ushort(" + ext16(u0, s0_hi) + ")))";
      const std::string b16 = "int(as_type<short>(ushort(" + ext16(u1, s1_hi) + ")))";
      cond_out = emit_vcmp_cond(cc_int, a16, b16, false, nan_rules);
      return true;
    }
    cond_out = emit_vcmp_cond(cc_int, ext16(u0, s0_hi), ext16(u1, s1_hi), false, nan_rules);
    return true;
  };
  const RawOp* prev_mask_op = nullptr;
  std::uint32_t trap_site_idx = 0U;
  const bool r282_tr = is_mesh && shader_addr != 0ULL && shader_addr == r282_ms_trace_addr();
  bool r282_first = true;
  auto r282_line = [&](const RawOp& t) -> std::string {
    const std::uint32_t a = t.w0, b = t.w1;
    int kind = -1; std::uint32_t reg = 0U, cnt = 1U;
    if ((a >> 23U) == 0x17FU || (a >> 23U) == 0x17EU) return "";
    if ((a >> 23U) == 0x17DU) { kind = 0; reg = (a >> 16U) & 0x7FU; cnt = 2U; }
    else if ((a >> 28U) == 0xBU) { kind = 0; reg = (a >> 16U) & 0x7FU; }
    else if ((a >> 30U) == 2U) { kind = 0; reg = (a >> 16U) & 0x7FU; cnt = 2U; }
    else if ((a >> 26U) == 0x3DU) { kind = 0; reg = (a >> 6U) & 0x7FU; cnt = 4U; }
    else if ((a >> 26U) == 0x35U) { const std::uint32_t o = (a >> 16U) & 0x3FFU;
      if (o < 0x100U || o == 0x182U || o == 0x360U) { kind = 0; reg = a & 0xFFU; } else { kind = 1; reg = a & 0xFFU; cnt = 2U; } }
    else if ((a >> 26U) == 0x33U) { kind = 1; reg = a & 0xFFU; }
    else if ((a >> 26U) == 0x36U) { kind = 1; reg = b >> 24U; cnt = 4U; }
    else if ((a >> 26U) == 0x38U || (a >> 26U) == 0x3AU || (a >> 26U) == 0x3CU) { kind = 1; reg = (b >> 8U) & 0xFFU; cnt = 4U; }
    else if ((a >> 26U) == 0x3EU) { kind = 2; }
    else if ((a >> 25U) == 0x3FU) { const std::uint32_t o = (a >> 9U) & 0xFFU; kind = (o == 2U) ? 0 : 1; reg = (a >> 17U) & 0xFFU; }
    else if ((a >> 25U) == 0x3EU) { kind = 0; reg = 106U; }
    else if ((a >> 31U) == 0U) { kind = 1; reg = (a >> 17U) & 0xFFU; }
    if (kind < 0) return "";
    std::string vals[4] = {"0U", "0U", "0U", "0U"};
    for (std::uint32_t i = 0U; i < 4U; ++i) {
      if (kind == 2) { const std::uint32_t r = (b >> (8U * i)) & 0xFFU; vals[i] = "v[" + std::to_string(r & kMask) + "]"; continue; }
      if (i >= cnt) break;
      const std::uint32_t r = reg + i;
      if (kind == 1 && r < kVN) vals[i] = "v[" + std::to_string(r) + "]";
      else if (kind == 0 && r < 108U) vals[i] = "s[" + std::to_string(r) + "]";
      else if (kind == 0 && r == 124U) vals[i] = "m0";
    }
    if (kind == 2) reg = (a >> 4U) & 0x3FU;
    return "R282T(" + std::to_string(t.word_offset * 4U) + "U, " + std::to_string((static_cast<std::uint32_t>(kind) << 16U) | reg) +
           "U, " + vals[0] + ", " + vals[1] + ", " + vals[2] + ", " + vals[3] + ");\n";
  };
  std::vector<std::uint32_t> vf_matched(vf_entries.size(), 0U);
  std::vector<std::pair<std::size_t, std::size_t>> vf_edits;
  std::size_t vf_sites = 0U;
  for (const auto& op : ops) {
    if (r282_tr) {
      if (r282_first) {
        // snapshot emitted after the block label below
      } else if (prev_mask_op != nullptr) {
        const std::string tl = r282_line(*prev_mask_op);
        if (!tl.empty()) body += (has_branches ? std::string("      ") : std::string("  ")) + tl;
      }
    }
    if (prev_mask_op != nullptr) update_vcc_mask(*prev_mask_op);
    prev_mask_op = &op;
    if (has_branches && next_block_idx < block_starts.size() &&
        op.word_offset >= block_starts[next_block_idx]) {
      while (next_block_idx + 1U < block_starts.size() &&
             block_starts[next_block_idx + 1U] <= op.word_offset) {
        ++next_block_idx;
      }
      const std::uint32_t blk_wo = block_starts[next_block_idx];
      if (blk_wo == op.word_offset) {
        if (use_dag) {
          if (block_open) {
            if (!dag_ended) body += "      pc = " + std::to_string(blk_wo) + "U;\n";
            body += "    }\n";
          }
          body += "    if (pc == " + std::to_string(blk_wo) + "U) {\n";
          block_open = true;
          dag_ended = false;
        } else {
          if (block_open) {
            body += "      pc = " + std::to_string(blk_wo) + "U; break;\n";
            body += "    }\n";
          }
          body += "    case " + std::to_string(blk_wo) + "U: {\n";
          block_open = true;
        }
        ++next_block_idx;
      }
    }

    if (r282_tr && r282_first) {
      r282_first = false;
        for (std::uint32_t k = 0U; k < 108U; k += 4U) {
          body += "  R282T(" + std::to_string(0xFFFF0000U | k) + "U, 196608U, s[" + std::to_string(k) + "], s[" + std::to_string(k + 1U) +
                  "], s[" + std::to_string(k + 2U) + "], s[" + std::to_string(k + 3U) + "]);\n";
        }
        for (std::uint32_t k = 0U; k < 64U; k += 4U) {
          body += "  R282T(" + std::to_string(0xFFFE0000U | k) + "U, 262144U, v[" + std::to_string(k) + "], v[" + std::to_string(k + 1U) +
                  "], v[" + std::to_string(k + 2U) + "], v[" + std::to_string(k + 3U) + "]);\n";
        }
        body += "  R282T(0xFFFD0000U, 327680U, m0, tg, tid, lane_id);\n";
    }
    const bool vf_prev_dag_ended = dag_ended;
    do {
    const std::uint32_t w0 = op.w0;
    const std::uint32_t w1 = op.w1;
    if ((w0 >> 23U) == 0x17FU) {  // SOPP
      const std::uint32_t sop = (w0 >> 16U) & 0x7FU;
      if (sop == 10U && (stage == ShaderStage::Compute || is_mesh)) {
        body += ind + "threadgroup_barrier(mem_flags::mem_threadgroup);\n";
        continue;
      }
      if (sop == 18U && is_mesh) {
        const std::uint32_t tbit = std::min<std::uint32_t>(trap_site_idx++, 3U);
        body += ind + "if (exec_on) { trap_hit |= (1U << " + std::to_string(tbit) + "U); }\n";
        continue;
      }
      if (sop == 16U && is_mesh && (w0 & 0xFU) == 10U) {
        // gemini 33h (Claude Rounds 124/125): S_SENDMSG(MSG_GS_ALLOC_REQ) dynamic vertex/prim counts in M0.
        body += ind + "if (g_ngg_probe->probe_enable != 0U && tid == 0U) { "
                      "const uint av = m0 & 0x3FFU; const uint ap = (m0 >> 12U) & 0x7FFU; "
                      "atomic_fetch_add_explicit(&g_ngg_probe->alloc_calls, 1U, memory_order_relaxed); "
                      "atomic_fetch_add_explicit(&g_ngg_probe->alloc_vtx_sum, av, memory_order_relaxed); "
                      "atomic_fetch_add_explicit(&g_ngg_probe->alloc_prim_sum, ap, memory_order_relaxed); "
                      "atomic_fetch_max_explicit(&g_ngg_probe->alloc_vtx_max, av, memory_order_relaxed); "
                      "atomic_fetch_max_explicit(&g_ngg_probe->alloc_prim_max, ap, memory_order_relaxed); }\n";
        continue;
      }
      if (sop == 1U || sop == 27U || sop == 30U || sop == 31U) {
        if (stage == ShaderStage::Vertex) { body += ind + "return out;\n"; dag_ended = true; }
        else if (stage == ShaderStage::Fragment) { body += ind + fs_ret; dag_ended = true; }
        else if (is_mesh) {
          if (use_dag) { body += ind + "pc = 0xFFFFFFFFU;\n"; dag_ended = true; }
          else if (has_branches) body += ind + "cfg_run = false; break;\n";
        }
        else {
          // R300 (PS5_R300_BACKEDGE_HIST=1, default off): s_endpgm returns from inside the CFG switch, so the post-loop
          // stats line is never reached by normally-ending threads; record the back-edge histogram here too.
          if (stage == ShaderStage::Compute && has_branches && std::getenv("PS5_R300_BACKEDGE_HIST") != nullptr && std::getenv("PS5_R300_BACKEDGE_HIST")[0] == '1')
            body += ind + "{ const uint dsl3 = min(s_regs[20], 4095U); device atomic_uint* dh = g_loopcap + 8192U + dsl3 * 512U; atomic_fetch_add_explicit(&dh[280U + min(cfg_back / 8U, 199U)], 1U, memory_order_relaxed); atomic_fetch_max_explicit(&dh[271U], cfg_back, memory_order_relaxed); }\n";
          body += ind + "return;\n"; dag_ended = true;
        }
      } else if (has_branches && (sop == 2U || (sop >= 4U && sop <= 9U))) {
        const std::int32_t simm16 = static_cast<std::int16_t>(w0 & 0xFFFFU);
        const std::int64_t tgt = static_cast<std::int64_t>(op.word_offset + 1U) + simm16;
        if (tgt >= 0 && tgt < static_cast<std::int64_t>(words.size())) {
          const std::string tgt_s = std::to_string(static_cast<std::uint32_t>(tgt)) + "U";
          const std::string next_s = std::to_string(op.word_offset + 1U) + "U";
          std::string back_s = (tgt <= static_cast<std::int64_t>(op.word_offset))
              ? (cs_dbg ? ("++cfg_back; dbg_lb = " + std::to_string(op.word_offset) + "U; ") : std::string("++cfg_back; ")) : "";
          if (cfg_probe_on && !back_s.empty()) {
            // R285: per-site back-edge count (site k = k-th distinct back-edge, capped at 15) + site byte offset.
            std::uint32_t site = 15U;
            for (std::uint32_t si = 0U; si < r285_sites.size(); ++si) if (r285_sites[si] == op.word_offset) site = si;
            if (site == 15U && r285_sites.size() < 15U) { site = static_cast<std::uint32_t>(r285_sites.size()); r285_sites.push_back(op.word_offset); }
            const std::string ks = std::to_string(site) + "U";
            back_s += "if (cfg_bs[" + ks + "]++ == 0U && cfg_p_on) atomic_store_explicit(&g_cfg_probe[48U + " + ks + "], " +
                      std::to_string(op.word_offset * 4U) + "U, memory_order_relaxed); ";
          }
          if (sop == 2U) {
            if (use_dag) { body += ind + "pc = " + tgt_s + ";\n"; dag_ended = true; }
            else body += ind + back_s + "pc = " + tgt_s + "; break;\n";
          } else {
            // gemini 31d: on RDNA2, s_cbranch_execz/execnz (and vccz/vccnz on compare masks) are
            // wave-uniform scalar branches. Branching per-lane on !exec_on split lane 0 from lanes
            // 1..31 inside the same simdgroup, breaking v_readfirstlane and threadgroup_barrier.
            const bool wave_exec = is_mesh;
            const bool wave_vcc = is_mesh && vcc_mask;
            const char* cond = (sop == 4U) ? "!scc" :
                               (sop == 5U) ? "scc" :
                               (sop == 6U) ? (wave_vcc ? "!simd_any(s[106] != 0U)" : "s[106] == 0U") :
                               (sop == 7U) ? (wave_vcc ? "simd_any(s[106] != 0U)" : "s[106] != 0U") :
                               (sop == 8U) ? (wave_exec ? "!simd_any(exec_on)" : "!exec_on") :
                                             (wave_exec ? "simd_any(exec_on)" : "exec_on");
            if (use_dag) {
              body += ind + "pc = (" + cond + ") ? " + tgt_s + " : " + next_s + ";\n";
              dag_ended = true;
            } else {
              body += ind + "if (" + cond + ") { " + back_s + "pc = " + tgt_s + "; break; }\n";
            }
          }
        } else {
          // grokie iter19: target outside the translated window (truncated read). Treat the
          // taken branch as end of program instead of silently falling through.
          const bool wave_exec = is_mesh;
          const bool wave_vcc = is_mesh && vcc_mask;
          const char* cond = (sop == 2U) ? "true" : (sop == 4U) ? "!scc" : (sop == 5U) ? "scc" :
                             (sop == 6U) ? (wave_vcc ? "!simd_any(s[106] != 0U)" : "s[106] == 0U") :
                             (sop == 7U) ? (wave_vcc ? "simd_any(s[106] != 0U)" : "s[106] != 0U") :
                             (sop == 8U) ? (wave_exec ? "!simd_any(exec_on)" : "!exec_on") :
                                           (wave_exec ? "simd_any(exec_on)" : "exec_on");
          if (use_dag) {
            const std::string next_s = std::to_string(op.word_offset + 1U) + "U";
            body += ind + "pc = (" + cond + ") ? 0xFFFFFFFFU : " + next_s + ";\n";
            dag_ended = true;
          } else {
            body += ind + "if (" + cond + ") { cfg_run = false; break; }\n";
          }
        }
      } else if (sop != 0U && sop != 10U && sop != 12U && sop != 16U && sop != 18U &&
                 sop != 37U && !(sop >= 41U && sop <= 44U) &&
                 !(sop == 2U || (sop >= 4U && sop <= 9U))) {
        note_unhandled(16U, sop);
      }
      continue;
    }
    if ((w0 >> 23U) == 0x17EU) {  // SOPC
      const std::uint32_t cop = (w0 >> 16U) & 0x7FU;
      const std::string a = u32(w0 & 0xFFU, op.has_lit, op.lit);
      const std::string b = u32((w0 >> 8U) & 0xFFU, op.has_lit, op.lit);
      if (cop == 0U || cop == 6U || cop == 18U) body += ind + "scc = (" + a + " == " + b + ");\n";
      else if (cop == 1U || cop == 7U || cop == 19U) body += ind + "scc = (" + a + " != " + b + ");\n";
      else if (cop == 2U) body += ind + "scc = (as_type<int>(" + a + ") > as_type<int>(" + b + "));\n";
      else if (cop == 3U) body += ind + "scc = (as_type<int>(" + a + ") >= as_type<int>(" + b + "));\n";
      else if (cop == 4U) body += ind + "scc = (as_type<int>(" + a + ") < as_type<int>(" + b + "));\n";
      else if (cop == 5U) body += ind + "scc = (as_type<int>(" + a + ") <= as_type<int>(" + b + "));\n";
      else if (cop == 8U) body += ind + "scc = (" + a + " > " + b + ");\n";
      else if (cop == 9U) body += ind + "scc = (" + a + " >= " + b + ");\n";
      else if (cop == 10U) body += ind + "scc = (" + a + " < " + b + ");\n";
      else if (cop == 11U) body += ind + "scc = (" + a + " <= " + b + ");\n";
      else if (cop == 12U || cop == 14U) body += ind + "scc = (((" + a + " >> (" + b + " & 31U)) & 1U) == 0U);\n";
      else if (cop == 13U || cop == 15U) body += ind + "scc = (((" + a + " >> (" + b + " & 31U)) & 1U) != 0U);\n";
      else note_unhandled(6U, cop);
      continue;
    }
    if ((w0 >> 23U) == 0x17DU) {  // SOP1
      const std::uint32_t sop = (w0 >> 8U) & 0xFFU;
      const std::uint32_t raw_d = (w0 >> 16U) & 0x7FU;
      const std::uint32_t d = raw_d;
      const std::string a = u32(w0 & 0xFFU, op.has_lit, op.lit);
      const bool dst_is_exec = (raw_d == 126U || raw_d == 127U);
      if (raw_d == 124U) {  // iter28: M0 writes (feed v_movrels/v_movreld indexing)
        if (sop == 3U) body += ind + "m0 = " + a + ";\n";
        continue;
      }
      if (!dst_is_exec && raw_d >= 108U) continue;
      const bool is_sop1_64 = (sop == 4U || sop == 6U || sop == 8U || sop == 10U);
      if (exec_mov_b64_on && is_wave64 && is_sop1_64 && (sop == 4U || sop == 6U || sop == 8U)) {
        const std::uint32_t s0_raw = w0 & 0xFFU;
        const std::string a_hi = u64_hi(s0_raw, op.has_lit, op.lit);
        if (dst_is_exec) {
          const std::string lane_a = "(wave_hi ? (" + a_hi + ") : (" + a + "))";
          if (sop == 4U) {
            body += ind + "exec_on = ((((" + lane_a + ") >> (lane_id & 31U)) & 1U) != 0U);\n";
          } else if (sop == 6U) {
            body += ind + "if (scc) { exec_on = ((((" + lane_a + ") >> (lane_id & 31U)) & 1U) != 0U); }\n";
          } else {
            body += ind + "exec_on = ((((~(" + lane_a + ")) >> (lane_id & 31U)) & 1U) != 0U); scc = ((~(" + a +
                    ")) != 0U || (~(" + a_hi + ")) != 0U);\n";
          }
        } else {
          if (sop == 4U) {
            body += ind + "s[" + std::to_string(d) + "] = " + a + ";\n";
            if (d + 1U < 108U) body += ind + "s[" + std::to_string(d + 1U) + "] = " + a_hi + ";\n";
          } else if (sop == 6U) {
            body += ind + "if (scc) { s[" + std::to_string(d) + "] = " + a + ";" +
                    (d + 1U < 108U ? (" s[" + std::to_string(d + 1U) + "] = " + a_hi + ";") : std::string()) + " }\n";
          } else {
            body += ind + "s[" + std::to_string(d) + "] = ~(" + a + "); ";
            if (d + 1U < 108U) body += "s[" + std::to_string(d + 1U) + "] = ~(" + a_hi + "); ";
            body += "scc = (s[" + std::to_string(d) + "] != 0U" +
                    (d + 1U < 108U ? (" || s[" + std::to_string(d + 1U) + "] != 0U") : std::string()) + ");\n";
          }
        }
        continue;
      }
      const std::string ex1_pfx = (exec_lo_lane_on && is_wave64 && !is_sop1_64)
          ? (raw_d == 126U ? "if (!wave_hi) " : "if (wave_hi) ") : "";
      const std::string ds = dst_is_exec
          ? (ind + ex1_pfx + (exec_lo_lane_on ? "exec_on = ((((" : "exec_on = (("))
          : (ind + "s[" + std::to_string(d) + "] = ");
      const std::string de = dst_is_exec
          ? (exec_lo_lane_on ? ") >> (lane_id & 31U)) & 1U) != 0U);\n" : ") != 0U);\n")
          : ";\n";
      if (sop == 3U || sop == 4U || sop == 9U || sop == 10U) body += ds + a + de;
      else if (sop == 5U || sop == 6U) {
        if (dst_is_exec && exec_lo_lane_on) {
          body += ind + "if (scc) { " + ex1_pfx + "exec_on = ((((" + a + ") >> (lane_id & 31U)) & 1U) != 0U); }\n";
        } else {
          body += ds + "(scc ? " + a + " : s[" + std::to_string(d) + "])" + de;
        }
      }
      else if (sop == 7U || sop == 8U) {
        body += ds + "(~" + a + ")" + de;
        body += ind + "scc = " + (dst_is_exec ? std::string("exec_on") : ("(s[" + std::to_string(d) + "] != 0U)")) + ";\n";
      }
      else if (sop == 0x19U) body += ds + "as_type<uint>(int(char(" + a + " & 0xFFU)))" + de;
      else if (sop == 0x1AU) body += ds + "as_type<uint>(int(short(" + a + " & 0xFFFFU)))" + de;
      else if (sop == 0x1FU && !dst_is_exec) {
        // grokie iter20: s_getpc_b64 = byte address of the next instruction. Compute dispatches get
        // the shader's GPU VA in s_regs[24..25], so getpc-relative embedded tables (V# built with
        // s_getpc + s_add_u32/s_addc_u32, e.g. 0x71d02d3b00) address real memory.
        const std::uint32_t nb = (op.word_offset + 1U) * 4U;
        if (stage == ShaderStage::Compute) {
          body += ind + "{ ulong gpc = ((ulong(s_regs[25]) << 32UL) | ulong(s_regs[24])) + " + std::to_string(nb) +
                  "UL; s[" + std::to_string(d) + "] = uint(gpc);" +
                  (d + 1U < 108U ? (" s[" + std::to_string(d + 1U) + "] = uint(gpc >> 32UL);") : std::string()) + " }\n";
        } else {
          body += ind + "s[" + std::to_string(d) + "] = " + std::to_string(nb) + "U;\n";
          if (d + 1U < 108U) body += ind + "s[" + std::to_string(d + 1U) + "] = 0U;\n";
        }
      }
      else if (sop == 0x21U && !dst_is_exec) {
        // s_swappc_b64 (gfx10 SOP1 0x21; 0x20 is s_setpc_b64, which has no SDST and used to
        // clobber s0 here): save return byte offset into s[d:d+1].
        body += ind + "s[" + std::to_string(d) + "] = " + std::to_string((op.word_offset + 1U) * 4U) + "U;\n";
        if (d + 1U < 108U) body += ind + "s[" + std::to_string(d + 1U) + "] = 0U;\n";
      }
      else if (sop == 0x34U) body += ds + "as_type<uint>(abs(as_type<int>(" + a + ")))" + de;
      // grokie iter19: bit-scan / bit-set / popcount family. s_ff1 + s_bitset0 drive the
      // "for each set bit" light/cluster loops (0x71d02d3b00: while (mask) { i = ff1(mask);
      // ...; bitset0(mask, i); }). They were not translated, so mask never cleared -> the loop
      // ran to the cap on every thread (GPU saturation).
      else if (!dst_is_exec && (sop == 0x0BU || (sop >= 0x0DU && sop <= 0x18U) || (sop >= 0x1BU && sop <= 0x1EU))) {
        const std::string sd = "s[" + std::to_string(d) + "]";
        const std::uint32_t s0_raw = w0 & 0xFFU;
        const std::string a_hi = (s0_raw < 107U)
            ? ("s[" + std::to_string(s0_raw + 1U) + "]")
            : ((s0_raw >= 193U && s0_raw <= 208U) ? std::string("0xFFFFFFFFU") : std::string("0U"));
        const std::string a64 = "((ulong(" + a_hi + ") << 32UL) | ulong(" + a + "))";
        switch (sop) {
          case 0x0BU: body += ind + sd + " = reverse_bits(" + a + ");\n"; break;
          case 0x0DU: body += ind + sd + " = 32U - popcount(" + a + "); scc = (" + sd + " != 0U);\n"; break;
          case 0x0EU: body += ind + sd + " = 64U - uint(popcount(" + a64 + ")); scc = (" + sd + " != 0U);\n"; break;
          case 0x0FU: body += ind + sd + " = popcount(" + a + "); scc = (" + sd + " != 0U);\n"; break;
          case 0x10U: body += ind + sd + " = uint(popcount(" + a64 + ")); scc = (" + sd + " != 0U);\n"; break;
          case 0x11U: body += ind + "{ uint ff_x = ~(" + a + "); " + sd + " = (ff_x == 0U) ? 0xFFFFFFFFU : ctz(ff_x); }\n"; break;
          case 0x12U: body += ind + "{ ulong ff_x = ~" + a64 + "; " + sd + " = (ff_x == 0UL) ? 0xFFFFFFFFU : uint(ctz(ff_x)); }\n"; break;
          case 0x13U: body += ind + "{ uint ff_x = " + a + "; " + sd + " = (ff_x == 0U) ? 0xFFFFFFFFU : ctz(ff_x); }\n"; break;
          case 0x14U: body += ind + "{ ulong ff_x = " + a64 + "; " + sd + " = (ff_x == 0UL) ? 0xFFFFFFFFU : uint(ctz(ff_x)); }\n"; break;
          case 0x15U: body += ind + "{ uint ff_x = " + a + "; " + sd + " = (ff_x == 0U) ? 0xFFFFFFFFU : clz(ff_x); }\n"; break;
          case 0x16U: body += ind + "{ ulong ff_x = " + a64 + "; " + sd + " = (ff_x == 0UL) ? 0xFFFFFFFFU : uint(clz(ff_x)); }\n"; break;
          case 0x17U: body += ind + "{ uint ff_x = " + a + "; ff_x = (as_type<int>(ff_x) < 0) ? ~ff_x : ff_x; " + sd + " = (ff_x == 0U) ? 0xFFFFFFFFU : (clz(ff_x)); }\n"; break;
          case 0x18U: body += ind + "{ ulong ff_x = " + a64 + "; ff_x = (as_type<long>(ff_x) < 0L) ? ~ff_x : ff_x; " + sd + " = (ff_x == 0UL) ? 0xFFFFFFFFU : uint(clz(ff_x)); }\n"; break;
          case 0x1BU: body += ind + sd + " &= ~(1U << ((" + a + ") & 31U));\n"; break;
          case 0x1DU: body += ind + sd + " |= (1U << ((" + a + ") & 31U));\n"; break;
          case 0x1CU:
          case 0x1EU: {
            const std::string sd1 = (d + 1U < 108U) ? ("s[" + std::to_string(d + 1U) + "]") : std::string("s[0]");
            body += ind + "{ uint bs_i = (" + a + ") & 63U; ulong bs_m = 1UL << ulong(bs_i); ulong bs_v = (ulong(" + sd1 + ") << 32UL) | ulong(" + sd + "); bs_v = " +
                    (sop == 0x1CU ? std::string("bs_v & ~bs_m") : std::string("bs_v | bs_m")) + "; " + sd + " = uint(bs_v); " +
                    ((d + 1U < 108U) ? (sd1 + " = uint(bs_v >> 32UL); ") : std::string("")) + "}\n";
            break;
          }
          default: break;
        }
      }
      else if (scalar_mask_ops_on && sop == 0x3BU) {  // R318: S_BITREPLICATE_B64_B32 (default OFF via PS5_SCALAR_MASK_OPS)
        body += ind + "{ ulong br_x = ulong(" + a + "); "
                "br_x = (br_x | (br_x << 16UL)) & 0x0000FFFF0000FFFFUL; "
                "br_x = (br_x | (br_x << 8UL)) & 0x00FF00FF00FF00FFUL; "
                "br_x = (br_x | (br_x << 4UL)) & 0x0F0F0F0F0F0F0F0FUL; "
                "br_x = (br_x | (br_x << 2UL)) & 0x3333333333333333UL; "
                "br_x = (br_x | (br_x << 1UL)) & 0x5555555555555555UL; "
                "ulong br_r = br_x | (br_x << 1UL); ";
        if (dst_is_exec) {
          body += "exec_on = (((br_r >> wlane) & 1UL) != 0UL); }\n";
        } else {
          body += "s[" + std::to_string(d) + "] = uint(br_r); ";
          if (d + 1U < 108U) body += "s[" + std::to_string(d + 1U) + "] = uint(br_r >> 32UL); ";
          body += "}\n";
        }
      }
      else if ((sop >= 0x24U && sop <= 0x2BU) || (sop >= 0x37U && sop <= 0x3AU) ||
               (sop >= 0x3CU && sop <= 0x47U)) {
        const bool is_wrexec = (sop == 0x39U || sop == 0x3AU || sop == 0x46U || sop == 0x47U);
        // iter28: read S0 BEFORE writing the saved exec to SDST. `s_andn1_saveexec_b64 vcc, vcc`
        // (0x71d0373700 hierarchical march) used to overwrite vcc first, so EXEC = EXEC & ~EXEC = 0:
        // the "step forward" path never ran, the step halved forever and every thread hit the cap.
        const std::string se_lane_src = (exec_mov_b64_on && is_wave64)
            ? ("(wave_hi ? (" + u64_hi(w0 & 0xFFU, op.has_lit, op.lit) + ") : (" + a + "))")
            : a;
        body += ind + "const bool se_src" + std::to_string(op.word_offset) + " = " +
                ((exec_lo_lane_on || (exec_mov_b64_on && is_wave64))
                     ? ("((((" + se_lane_src + ") >> (lane_id & 31U)) & 1U) != 0U)")
                     : ("((" + a + ") != 0U)")) +
                ";\n";
        if (!is_wrexec && !dst_is_exec) {
          if (exec_mov_b64_on && is_wave64) {
            body += ind + "if (!wave_hi) { s[" + std::to_string(d) +
                    "] = uint(static_cast<simd_vote::vote_t>(simd_ballot(exec_on))); }" +
                    (d + 1U < 108U ? (" else { s[" + std::to_string(d + 1U) +
                                      "] = uint(static_cast<simd_vote::vote_t>(simd_ballot(exec_on))); }")
                                   : std::string()) +
                    "\n";
          } else {
            body += ind + "s[" + std::to_string(d) + "] = (exec_on ? 0xFFFFFFFFU : 0U);\n";
          }
        }
        const std::string ab = "se_src" + std::to_string(op.word_offset);
        std::string new_exec;
        if (sop == 0x24U || sop == 0x3CU) new_exec = "exec_on && " + ab;
        else if (sop == 0x25U || sop == 0x3DU) new_exec = "exec_on || " + ab;
        else if (sop == 0x26U || sop == 0x3EU) new_exec = "(exec_on != " + ab + ")";
        else if (sop == 0x27U || sop == 0x3FU || sop == 0x3AU || sop == 0x47U) new_exec = "(!exec_on) && " + ab;
        else if (sop == 0x28U || sop == 0x40U) new_exec = "(!exec_on) || " + ab;
        else if (sop == 0x29U || sop == 0x41U) new_exec = "!(exec_on && " + ab + ")";
        else if (sop == 0x2AU || sop == 0x42U) new_exec = "!(exec_on || " + ab + ")";
        else if (sop == 0x2BU || sop == 0x43U) new_exec = "(exec_on == " + ab + ")";
        else if (sop == 0x37U || sop == 0x44U || sop == 0x39U || sop == 0x46U) new_exec = "exec_on && (!" + ab + ")";
        else new_exec = "exec_on || (!" + ab + ")";
        body += ind + "exec_on = (" + new_exec + "); scc = exec_on;\n";
        if (is_wrexec && !dst_is_exec) {
          if (exec_mov_b64_on && is_wave64) {
            body += ind + "if (!wave_hi) { s[" + std::to_string(d) +
                    "] = uint(static_cast<simd_vote::vote_t>(simd_ballot(exec_on))); }" +
                    (d + 1U < 108U ? (" else { s[" + std::to_string(d + 1U) +
                                      "] = uint(static_cast<simd_vote::vote_t>(simd_ballot(exec_on))); }")
                                   : std::string()) +
                    "\n";
          } else {
            body += ind + "s[" + std::to_string(d) + "] = (exec_on ? 0xFFFFFFFFU : 0U);\n";
          }
        }
      } else {
        note_unhandled(5U, sop);
      }
      continue;
    }
    if ((w0 >> 28U) == 0xBU && (w0 >> 23U) < 0x17CU) {  // SOPK
      const std::uint32_t kop = (w0 >> 23U) & 0x1FU;
      const std::uint32_t raw_d = (w0 >> 16U) & 0x7FU;
      if (raw_d >= 108U) continue;
      const std::uint32_t d = raw_d;
      const std::uint32_t imm =
          static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(w0 & 0xFFFFU)));
      if (kop == 0U) body += ind + "s[" + std::to_string(d) + "] = " + std::to_string(imm) + "U;\n";
      else if (kop == 2U) body += ind + "if (scc) s[" + std::to_string(d) + "] = " + std::to_string(imm) + "U;\n";
      else if (kop >= 3U && kop <= 14U) {
        // grokie iter19: s_cmpk_* (previously ignored, so SCC kept a stale value -> loops on
        // s_cbranch_scc0/1 after s_cmpk never exited or exited early). i32 forms sign-extend
        // simm16, u32 forms zero-extend it.
        static const char* kops[6] = {"==", "!=", ">", ">=", "<", "<="};
        const bool is_u = (kop >= 9U);
        const char* rel = kops[is_u ? (kop - 9U) : (kop - 3U)];
        const std::string sd = "s[" + std::to_string(d) + "]";
        if (is_u) {
          body += ind + "scc = (" + sd + " " + rel + " " + std::to_string(w0 & 0xFFFFU) + "U);\n";
        } else {
          body += ind + "scc = (as_type<int>(" + sd + ") " + rel + " int(" +
                  std::to_string(static_cast<std::int32_t>(static_cast<std::int16_t>(w0 & 0xFFFFU))) + "));\n";
        }
      }
      else if (kop == 15U) {
        // s_addk_i32: SCC = signed overflow.
        body += ind + "{ int ak_a = as_type<int>(s[" + std::to_string(d) + "]); int ak_b = int(" +
                std::to_string(static_cast<std::int32_t>(imm)) + "); int ak_r = as_type<int>(uint(ak_a) + uint(ak_b)); "
                "scc = ((ak_a >= 0) == (ak_b >= 0)) && ((ak_r >= 0) != (ak_a >= 0)); s[" + std::to_string(d) +
                "] = as_type<uint>(ak_r); }\n";
      }
      else if (kop == 16U) body += ind + "s[" + std::to_string(d) + "] *= " + std::to_string(imm) + "U;\n";
      else note_unhandled(7U, kop);
      continue;
    }
    if ((w0 >> 30U) == 0x2U) {  // SOP2
      const std::uint32_t sop = (w0 >> 23U) & 0x7FU;
      const std::uint32_t raw_d = (w0 >> 16U) & 0x7FU;
      const std::uint32_t d = raw_d;
      const std::string a = u32(w0 & 0xFFU, op.has_lit, op.lit);
      const std::string b = u32((w0 >> 8U) & 0xFFU, op.has_lit, op.lit);
      const bool dst_is_exec = (raw_d == 126U || raw_d == 127U);
      if (!dst_is_exec && raw_d >= 108U) continue;
      const bool is_sop2_64 = (sop == 15U || sop == 17U || sop == 19U || sop == 21U ||
                               sop == 23U || sop == 25U || sop == 27U || sop == 29U);
      if (exec_mov_b64_on && is_wave64 && is_sop2_64) {
        const std::string a_hi = u64_hi(w0 & 0xFFU, op.has_lit, op.lit);
        const std::string b_hi = u64_hi((w0 >> 8U) & 0xFFU, op.has_lit, op.lit);
        auto bit_expr = [&](const std::string& x, const std::string& y) -> std::string {
          if (sop == 15U) return "(" + x + " & " + y + ")";
          if (sop == 17U) return "(" + x + " | " + y + ")";
          if (sop == 19U) return "(" + x + " ^ " + y + ")";
          if (sop == 21U) return "(" + x + " & ~(" + y + "))";
          if (sop == 23U) return "(" + x + " | ~(" + y + "))";
          if (sop == 25U) return "~(" + x + " & " + y + ")";
          if (sop == 27U) return "~(" + x + " | " + y + ")";
          return "~(" + x + " ^ " + y + ")";
        };
        if (dst_is_exec) {
          const std::string la = "(wave_hi ? (" + a_hi + ") : (" + a + "))";
          const std::string lb = "(wave_hi ? (" + b_hi + ") : (" + b + "))";
          body += ind + "exec_on = (((" + bit_expr(la, lb) + " >> (lane_id & 31U)) & 1U) != 0U); "
                  "scc = (" + bit_expr(a, b) + " != 0U || " + bit_expr(a_hi, b_hi) + " != 0U);\n";
        } else {
          body += ind + "{ uint s2_lo = " + bit_expr(a, b) + "; ";
          if (d + 1U < 108U) {
            body += "uint s2_hi = " + bit_expr(a_hi, b_hi) + "; s[" + std::to_string(d) + "] = s2_lo; s[" +
                    std::to_string(d + 1U) + "] = s2_hi; scc = (s2_lo != 0U || s2_hi != 0U); }\n";
          } else {
            body += "s[" + std::to_string(d) + "] = s2_lo; scc = (s2_lo != 0U); }\n";
          }
        }
        continue;
      }
      const std::string ex2_pfx = (exec_lo_lane_on && is_wave64 && !is_sop2_64)
          ? (raw_d == 126U ? "if (!wave_hi) " : "if (wave_hi) ") : "";
      const std::string ds = dst_is_exec
          ? (ind + ex2_pfx + (exec_lo_lane_on ? "exec_on = ((((" : "exec_on = (("))
          : (ind + "s[" + std::to_string(d) + "] = ");
      const bool updates_scc_from_result = (sop >= 14U && sop <= 35U) || sop == 39U;
      const std::string de = dst_is_exec
          ? (exec_lo_lane_on
                 ? (updates_scc_from_result ? ") >> (lane_id & 31U)) & 1U) != 0U); scc = exec_on;\n" : ") >> (lane_id & 31U)) & 1U) != 0U);\n")
                 : (updates_scc_from_result ? ") != 0U); scc = exec_on;\n" : ") != 0U);\n"))
          : (updates_scc_from_result
                 ? "; scc = (s[" + std::to_string(d) + "] != 0U);\n"
                 : ";\n");
      if (!dst_is_exec && sop <= 9U) {
        // grokie iter19: these all write SCC (carry / borrow / overflow / compare); s_addc and
        // s_subb also consume it. Previously SCC was left stale and 64-bit adds lost the carry.
        const std::string sd = "s[" + std::to_string(d) + "]";
        std::string e = ind + "{ uint o_a = " + a + "; uint o_b = " + b + "; ";
        switch (sop) {
          case 0U: e += "uint o_r = o_a + o_b; scc = (o_r < o_a); "; break;
          case 1U: e += "uint o_r = o_a - o_b; scc = (o_b > o_a); "; break;
          case 2U: e += "uint o_r = o_a + o_b; scc = (((o_a ^ o_r) & (o_b ^ o_r)) >> 31U) != 0U; "; break;
          case 3U: e += "uint o_r = o_a - o_b; scc = (((o_a ^ o_b) & (o_a ^ o_r)) >> 31U) != 0U; "; break;
          case 4U: e += "ulong o_w = ulong(o_a) + ulong(o_b) + (scc ? 1UL : 0UL); uint o_r = uint(o_w); scc = (o_w >> 32UL) != 0UL; "; break;
          case 5U: e += "ulong o_w = ulong(o_b) + (scc ? 1UL : 0UL); uint o_r = o_a - uint(o_w); scc = (o_w > ulong(o_a)); "; break;
          case 6U: e += "uint o_r = (as_type<int>(o_a) < as_type<int>(o_b)) ? o_a : o_b; scc = (as_type<int>(o_a) < as_type<int>(o_b)); "; break;
          case 7U: e += "uint o_r = (o_a < o_b) ? o_a : o_b; scc = (o_a < o_b); "; break;
          case 8U: e += "uint o_r = (as_type<int>(o_a) > as_type<int>(o_b)) ? o_a : o_b; scc = (as_type<int>(o_a) > as_type<int>(o_b)); "; break;
          default: e += "uint o_r = (o_a > o_b) ? o_a : o_b; scc = (o_a > o_b); "; break;
        }
        body += e + sd + " = o_r; }\n";
      }
      else if (sop == 0U || sop == 2U || sop == 4U) body += ds + a + " + " + b + de;
      else if (sop == 1U || sop == 3U || sop == 5U) body += ds + a + " - " + b + de;
      else if (sop == 6U) body += ds + "as_type<uint>(min(as_type<int>(" + a + "), as_type<int>(" + b + ")))" + de;
      else if (sop == 7U) body += ds + "min(" + a + ", " + b + ")" + de;
      else if (sop == 8U) body += ds + "as_type<uint>(max(as_type<int>(" + a + "), as_type<int>(" + b + ")))" + de;
      else if (sop == 9U) body += ds + "max(" + a + ", " + b + ")" + de;
      else if (sop == 10U || sop == 11U) body += ds + "(scc ? " + a + " : " + b + ")" + de;
      else if (sop == 14U || sop == 15U) body += ds + a + " & " + b + de;
      else if (sop == 16U || sop == 17U) body += ds + a + " | " + b + de;
      else if (sop == 18U || sop == 19U) body += ds + a + " ^ " + b + de;
      else if (sop == 20U || sop == 21U) body += ds + "(" + a + " & ~(" + b + "))" + de;
      else if (sop == 22U || sop == 23U) body += ds + "(" + a + " | ~(" + b + "))" + de;
      else if (sop == 24U || sop == 25U) body += ds + "~(" + a + " & " + b + ")" + de;
      else if (sop == 26U || sop == 27U) body += ds + "~(" + a + " | " + b + ")" + de;
      else if (sop == 28U || sop == 29U) body += ds + "~(" + a + " ^ " + b + ")" + de;
      else if (sop == 30U) body += ds + "(" + a + " << (" + b + " & 31U))" + de;
      else if (sop == 32U) body += ds + "(" + a + " >> (" + b + " & 31U))" + de;
      else if (sop == 34U) body += ds + "as_type<uint>(as_type<int>(" + a + ") >> (" + b + " & 31U))" + de;
      else if (sop == 31U || sop == 33U || sop == 35U) {
        const std::uint32_t s0_raw = w0 & 0xFFU;
        const std::string a_hi = (s0_raw < 107U)
            ? ("s[" + std::to_string(s0_raw + 1U) + "]")
            : ((s0_raw >= 193U && s0_raw <= 208U) ? std::string("0xFFFFFFFFU") : std::string("0U"));
        const std::string v64 = "((ulong(" + a_hi + ") << 32ULL) | ulong(" + a + "))";
        const std::string sh64 = "(" + b + " & 63U)";
        const std::string r64 = (sop == 31U)
            ? ("((" + b + " >= 64U) ? 0ULL : (" + v64 + " << " + sh64 + "))")
            : ((sop == 33U) ? ("((" + b + " >= 64U) ? 0ULL : (" + v64 + " >> " + sh64 + "))")
                            : ("as_type<ulong>(as_type<long>(" + v64 + ") >> " + sh64 + ")"));
        if (dst_is_exec) {
          body += ind + "{ ulong s_e64 = " + r64 + "; exec_on = (((s_e64 >> wlane) & 1ULL) != 0ULL); scc = (s_e64 != 0ULL); }\n";
        } else {
          body += ind + "{ ulong s_r64 = " + r64 + "; s[" + std::to_string(d) +
                  "] = uint(s_r64 & 0xFFFFFFFFULL); ";
          if (d + 1U < 108U) {
            body += "s[" + std::to_string(d + 1U) + "] = uint(s_r64 >> 32ULL); ";
          }
          body += "scc = (s_r64 != 0ULL); }\n";
        }
      }
      else if (sop == 36U) {
        body += ds + "(((1U << (" + a + " & 31U)) - 1U) << (" + b + " & 31U))" + de;
      }
      else if (scalar_mask_ops_on && sop == 37U) {  // R318: S_BFM_B64 (default OFF via PS5_SCALAR_MASK_OPS)
        body += ind + "{ ulong bfm_r = (((1UL << ulong((" + a + ") & 63U)) - 1UL) << ulong((" + b + ") & 63U)); ";
        if (dst_is_exec) {
          body += "exec_on = (((bfm_r >> wlane) & 1UL) != 0UL); }\n";
        } else {
          body += "s[" + std::to_string(d) + "] = uint(bfm_r); ";
          if (d + 1U < 108U) body += "s[" + std::to_string(d + 1U) + "] = uint(bfm_r >> 32UL); ";
          body += "}\n";
        }
      }
      else if (sop == 38U) body += ds + a + " * " + b + de;
      else if (sop == 39U || sop == 40U) {
        body += ind + "{ uint bfe_a = " + a + "; uint bfe_b = " + b +
                "; uint bfe_off = bfe_b & 31U; uint bfe_w = (bfe_b >> 16U) & 0x7FU; uint bfe_r = 0U; "
                "if (bfe_w >= 32U) { bfe_r = (bfe_off == 0U) ? bfe_a : " +
                std::string(sop == 40U ? "as_type<uint>(as_type<int>(bfe_a) >> bfe_off)" : "(bfe_a >> bfe_off)") +
                "; } else if (bfe_w > 0U) { " +
                std::string(sop == 40U
                    ? "uint bfe_sh = 32U - bfe_w; uint bfe_v = (bfe_a >> bfe_off) << bfe_sh; bfe_r = as_type<uint>(as_type<int>(bfe_v) >> bfe_sh);"
                    : "bfe_r = (bfe_a >> bfe_off) & ((1U << bfe_w) - 1U);") +
                " } ";
        if (dst_is_exec) {
          body += exec_lo_lane_on
              ? (ex2_pfx + "exec_on = (((bfe_r >> (lane_id & 31U)) & 1U) != 0U); scc = (bfe_r != 0U); }\n")
              : "exec_on = (bfe_r != 0U); scc = exec_on; }\n";
        } else {
          body += "s[" + std::to_string(d) + "] = bfe_r; scc = (bfe_r != 0U); }\n";
        }
      }
      else if (sop == 41U || sop == 42U) {
        const std::uint32_t s0_raw = w0 & 0xFFU;
        const std::string a_hi = (s0_raw < 107U)
            ? ("s[" + std::to_string(s0_raw + 1U) + "]")
            : ((s0_raw >= 193U && s0_raw <= 208U) ? std::string("0xFFFFFFFFU") : std::string("0U"));
        const std::string v64 = "((ulong(" + a_hi + ") << 32ULL) | ulong(" + a + "))";
        body += ind + "{ ulong bfe_a = " + v64 + "; uint bfe_b = " + b +
                "; uint bfe_off = bfe_b & 63U; uint bfe_w = (bfe_b >> 16U) & 0x7FU; ulong bfe_r = 0ULL; "
                "if (bfe_w >= 64U) { bfe_r = (bfe_off == 0U) ? bfe_a : " +
                std::string(sop == 42U ? "as_type<ulong>(as_type<long>(bfe_a) >> bfe_off)" : "(bfe_a >> bfe_off)") +
                "; } else if (bfe_w > 0U) { " +
                std::string(sop == 42U
                    ? "uint bfe_sh = 64U - bfe_w; ulong bfe_v = (bfe_a >> bfe_off) << bfe_sh; bfe_r = as_type<ulong>(as_type<long>(bfe_v) >> bfe_sh);"
                    : "bfe_r = (bfe_a >> bfe_off) & ((1ULL << bfe_w) - 1ULL);") +
                " } ";
        if (dst_is_exec) {
          body += exec_lo_lane_on
              ? "exec_on = (((bfe_r >> wlane) & 1ULL) != 0ULL); scc = (bfe_r != 0ULL); }\n"
              : "exec_on = (bfe_r != 0ULL); scc = exec_on; }\n";
        } else {
          body += "s[" + std::to_string(d) + "] = uint(bfe_r & 0xFFFFFFFFULL); ";
          if (d + 1U < 108U) {
            body += "s[" + std::to_string(d + 1U) + "] = uint(bfe_r >> 32ULL); ";
          }
          body += "scc = (bfe_r != 0ULL); }\n";
        }
      }
      else if (sop == 44U) {
        // RDNA2 SOP2 44 (0x2C): S_ABSDIFF_I32 = abs((int32_t)(S0 - S1)), SCC = (D != 0).
        body += ind + "{ uint ad_du = (" + a + ") - (" + b + "); int ad_di = as_type<int>(ad_du); uint ad_r = (ad_di < 0) ? (0U - ad_du) : ad_du; ";
        if (dst_is_exec) {
          body += exec_lo_lane_on
              ? (ex2_pfx + "exec_on = (((ad_r >> (lane_id & 31U)) & 1U) != 0U); scc = (ad_r != 0U); }\n")
              : "exec_on = (ad_r != 0U); scc = exec_on; }\n";
        } else {
          body += "s[" + std::to_string(d) + "] = ad_r; scc = (ad_r != 0U); }\n";
        }
      }
      else if (sop >= 46U && sop <= 49U) {
        const std::uint32_t sh = sop - 45U;
        body += ds + "((" + a + " << " + std::to_string(sh) + "U) + " + b + ")" + de;
      }
      else if (sop == 50U) {
        body += ds + "((" + a + " & 0xFFFFU) | ((" + b + " & 0xFFFFU) << 16U))" + de;
      }
      else if (sop == 51U) {
        body += ds + "((" + a + " & 0xFFFFU) | (" + b + " & 0xFFFF0000U))" + de;
      }
      else if (sop == 52U) {
        body += ds + "((" + a + " >> 16U) | (" + b + " & 0xFFFF0000U))" + de;
      }
      else if (sop == 53U) {
        // RDNA2 SOP2 53 (0x35): S_MUL_HI_U32.
        body += ds + "mulhi(" + a + ", " + b + ")" + de;
      }
      else if (sop == 54U) {
        // RDNA2 SOP2 54 (0x36): S_MUL_HI_I32.
        body += ds + "as_type<uint>(mulhi(as_type<int>(" + a + "), as_type<int>(" + b + ")))" + de;
      }
      else {
        note_unhandled(1U, sop);
      }
      continue;
    }

    const std::string v_guard = has_exec_ops ? (ind + "if (exec_on) ") : ind;
    // gemini r238: RDNA2 SDWA sub-dword source extraction (src_sel/src_sext) & destination write (dst_sel/dst_unused).
    auto apply_sdwa_src = [](const std::string& expr, std::uint32_t sel, bool sext) -> std::string {
      switch (sel) {
        case 0U: return sext ? ("as_type<uint>(int(char((" + expr + ") & 0xFFU)))") : ("((" + expr + ") & 0xFFU)");
        case 1U: return sext ? ("as_type<uint>(int(char(((" + expr + ") >> 8U) & 0xFFU)))") : ("(((" + expr + ") >> 8U) & 0xFFU)");
        case 2U: return sext ? ("as_type<uint>(int(char(((" + expr + ") >> 16U) & 0xFFU)))") : ("(((" + expr + ") >> 16U) & 0xFFU)");
        case 3U: return sext ? ("as_type<uint>(int(char(((" + expr + ") >> 24U) & 0xFFU)))") : ("(((" + expr + ") >> 24U) & 0xFFU)");
        case 4U: return sext ? ("as_type<uint>(int(short((" + expr + ") & 0xFFFFU)))") : ("((" + expr + ") & 0xFFFFU)");
        case 5U: return sext ? ("as_type<uint>(int(short(((" + expr + ") >> 16U) & 0xFFFFU)))") : ("(((" + expr + ") >> 16U) & 0xFFFFU)");
        default: return expr;
      }
    };
    auto emit_sdwa_dst = [](const std::string& guard, std::uint32_t d, const std::string& expr,
                            bool is_sdwa, std::uint32_t dst_sel, std::uint32_t dst_unused) -> std::string {
      const std::string ds = std::to_string(d);
      if (!is_sdwa || dst_sel >= 6U) {
        return guard + "v[" + ds + "] = " + expr + ";\n";
      }
      const bool is_word = (dst_sel >= 4U);
      const std::uint32_t shift = is_word ? ((dst_sel - 4U) * 16U) : (dst_sel * 8U);
      const std::string mask_s = is_word ? "0xFFFFU" : "0xFFU";
      const std::string sh_s = std::to_string(shift) + "U";
      if (dst_unused == 2U) {
        const std::uint32_t clear_mask = ~((is_word ? 0xFFFFU : 0xFFU) << shift);
        char cm[16];
        std::snprintf(cm, sizeof(cm), "0x%08XU", clear_mask);
        return guard + "{ const uint sd_r = (" + expr + ") & " + mask_s + "; v[" + ds + "] = (v[" + ds +
               "] & " + std::string(cm) + ") | (sd_r << " + sh_s + "); }\n";
      }
      if (dst_unused == 1U) {
        const std::string cast_t = is_word ? "short" : "char";
        return guard + "{ const uint sd_r = (" + expr + ") & " + mask_s + "; v[" + ds +
               "] = as_type<uint>(int(" + cast_t + "(sd_r))) << " + sh_s + "; }\n";
      }
      return guard + "v[" + ds + "] = (((" + expr + ") & " + mask_s + ") << " + sh_s + ");\n";
    };
    if ((w0 >> 25U) == 0x3FU) {  // VOP1
      const std::uint32_t vop = (w0 >> 9U) & 0xFFU;
      const std::uint32_t d = ((w0 >> 17U) & 0xFFU) & kMask;
      const std::uint16_t raw_s0 = static_cast<std::uint16_t>(w0 & 0x1FFU);
      const bool is_sdwa = (raw_s0 == 249U);
      const bool is_dpp = (raw_s0 == 250U || raw_s0 == 233U || raw_s0 == 234U);
      const std::uint16_t s0 = is_sdwa
          ? static_cast<std::uint16_t>((w1 & 0xFFU) + (((w1 >> 23U) & 1U) == 0U ? 256U : 0U))
          : (is_dpp ? static_cast<std::uint16_t>((w1 & 0xFFU) + 256U) : raw_s0);
      const bool s0_abs = is_sdwa ? (((w1 >> 21U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 21U) & 1U) != 0U));
      const bool s0_neg = is_sdwa ? (((w1 >> 20U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 20U) & 1U) != 0U));
      const std::uint32_t s0_sel = is_sdwa ? ((w1 >> 16U) & 7U) : 6U;
      const bool s0_sext = is_sdwa && (((w1 >> 19U) & 1U) != 0U);
      const std::uint32_t dst_sel = is_sdwa ? ((w1 >> 8U) & 7U) : 6U;
      const std::uint32_t dst_unused = is_sdwa ? ((w1 >> 11U) & 3U) : 0U;
      const bool clamp = is_sdwa && (((w1 >> 13U) & 1U) != 0U);
      const std::uint32_t omod = is_sdwa ? ((w1 >> 14U) & 3U) : 0U;
      const std::string au_raw = is_sdwa || is_dpp ? u32(s0, op.has_lit, op.lit) : vdata(s0, op.has_lit, op.lit);
      std::string au = is_sdwa ? apply_sdwa_src(au_raw, s0_sel, s0_sext) : au_raw;
      if (sdwa_mov_fmod_on && is_sdwa && vop == 1U && !clamp && (s0_abs || s0_neg)) {
        if (s0_abs) au = "((" + au + ") & 0x7FFFFFFFU)";
        if (s0_neg) au = "((" + au + ") ^ 0x80000000U)";
      }
      if ((vop == 0x42U || vop == 0x43U || vop == 0x44U || vop == 0x48U) && !is_sdwa && !is_dpp) {
        // iter28: relative VGPR moves (M0-indexed register arrays). They were dropped, so e.g.
        // 0x71d031fb00's "v122 = v[111+m0]; while (i < v122)" bin-copy loop spun to the cap.
        // Out-of-range indices: reads give 0, writes are dropped.
        const std::string ds_idx = std::to_string(d);
        const std::string s_base = (s0 >= 256U) ? std::to_string((s0 - 256U) & kMask) : std::string();
        r284_movrel_used = true;
        const std::string m_src = (vop == 0x48U) ? "(m0 & 0x3FFU)" : "m0";
        const std::string m_dst = (vop == 0x48U) ? "((m0 >> 16U) & 0x3FFU)" : "m0";
        std::string val = au;
        if ((vop == 0x43U || vop == 0x44U || vop == 0x48U) && !s_base.empty()) {
          val = "((" + s_base + "U + " + m_src + ") < " + kVNs + " ? v[" + s_base + "U + " + m_src + "] : 0U)";
        }
        body += v_guard + "{ const uint mr_val = " + val + "; ";
        if (vop == 0x43U) {
          body += "v[" + ds_idx + "] = mr_val; }\n";
        } else {
          body += "const uint mr_i = " + ds_idx + "U + " + m_dst + "; if (mr_i < " + kVNs + ") v[mr_i] = mr_val; }\n";
        }
        continue;
      }
      if (vop == 2U) {  // v_readfirstlane_b32 sdst, vsrc0
        const std::uint32_t sdst = (w0 >> 17U) & 0x7FU;
        if (sdst < 108U) {
          body += emit_readfirstlane(sdst, au);
        }
        continue;
      }
      const std::string af_base = (is_sdwa && s0_sel < 6U)
          ? ("as_type<float>(" + apply_sdwa_src(au_raw, s0_sel, false) + ")")
          : f32(s0, op.has_lit, op.lit);
      std::string af = wrap_vop3_fmod(af_base, s0_abs, s0_neg);
      const bool dpp_on = is_dpp && use_simd;
      std::string vg = v_guard;
      if (dpp_on) {
        body += emit_dpp_prefix(raw_s0, w1);
        au = dpp_subst(au, w1); af = dpp_subst(af, w1);
        vg = ind + (has_exec_ops ? "if (exec_on && dpp_ok) " : "if (dpp_ok) ");
      }
      const std::string expr = emit_vop1_expr(vop, au, af, omod, clamp, nan_rules, fix_cvt_sat);
      if (!expr.empty()) {
        body += emit_sdwa_dst(vg, d, expr, is_sdwa, dst_sel, dst_unused);
      } else if (vop != 0U && vop != 0x1BU) {
        note_unhandled(2U, vop);
        static const bool kTraceUnh = std::getenv("PS5_TRACE_UNHANDLED") != nullptr;
        if (kTraceUnh) std::fprintf(stderr, "[unhandled] VOP1 op=%#x pc=%u\n", vop, op.word_offset);
      }
      if (dpp_on) body += ind + "}\n";
      continue;
    }
    if ((w0 >> 25U) == 0x3EU) {  // VOPC
      const std::uint32_t cop = (w0 >> 17U) & 0xFFU;
      const std::uint16_t raw_s0 = static_cast<std::uint16_t>(w0 & 0x1FFU);
      const std::uint32_t raw_s1 = (w0 >> 9U) & 0xFFU;
      const bool is_sdwa = (raw_s0 == 249U);
      const bool is_dpp = (raw_s0 == 250U || raw_s0 == 233U || raw_s0 == 234U);
      const std::uint16_t s0 = is_sdwa
          ? static_cast<std::uint16_t>((w1 & 0xFFU) + (((w1 >> 23U) & 1U) == 0U ? 256U : 0U))
          : (is_dpp ? static_cast<std::uint16_t>((w1 & 0xFFU) + 256U) : raw_s0);
      const std::uint16_t s1 = is_sdwa
          ? static_cast<std::uint16_t>(raw_s1 + (((w1 >> 31U) & 1U) == 0U ? 256U : 0U))
          : static_cast<std::uint16_t>(256U + raw_s1);
      const bool s0_abs = is_sdwa ? (((w1 >> 21U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 21U) & 1U) != 0U));
      const bool s0_neg = is_sdwa ? (((w1 >> 20U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 20U) & 1U) != 0U));
      const bool s1_abs = is_sdwa ? (((w1 >> 29U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 23U) & 1U) != 0U));
      const bool s1_neg = is_sdwa ? (((w1 >> 28U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 22U) & 1U) != 0U));
      const std::uint32_t s0_sel = is_sdwa ? ((w1 >> 16U) & 7U) : 6U;
      const bool s0_sext = is_sdwa && (((w1 >> 19U) & 1U) != 0U);
      const std::uint32_t s1_sel = is_sdwa ? ((w1 >> 24U) & 7U) : 6U;
      const bool s1_sext = is_sdwa && (((w1 >> 27U) & 1U) != 0U);
      const std::uint32_t cc = cop & 0xFU;
      const bool is_flt = (cop < 0x80U);
      const bool is_sint = (cop >= 0x80U && cop < 0xC0U);
      const std::string u0_raw = u32(s0, op.has_lit, op.lit);
      const std::string u1_raw = u32(s1, false, 0);
      const std::string u0 = is_sdwa ? apply_sdwa_src(u0_raw, s0_sel, s0_sext) : u0_raw;
      const std::string u1 = is_sdwa ? apply_sdwa_src(u1_raw, s1_sel, s1_sext) : u1_raw;
      const std::string f0_base = (is_sdwa && s0_sel < 6U) ? ("as_type<float>(" + apply_sdwa_src(u0_raw, s0_sel, false) + ")") : f32(s0, op.has_lit, op.lit);
      const std::string f1_base = (is_sdwa && s1_sel < 6U) ? ("as_type<float>(" + apply_sdwa_src(u1_raw, s1_sel, false) + ")") : f32(s1, false, 0);
      const std::string a = is_flt ? wrap_vop3_fmod(f0_base, s0_abs, s0_neg) :
                            is_sint ? ("as_type<int>(" + u0 + ")") : u0;
      const std::string b = is_flt ? wrap_vop3_fmod(f1_base, s1_abs, s1_neg) :
                            is_sint ? ("as_type<int>(" + u1 + ")") : u1;
      std::string cond;
      if (!emit_vopc_r274(cop, s0, s1, u0, u1, wrap_vop3_fmod(f0_base, s0_abs, s0_neg),
                          s0_abs, s0_neg, s1_abs, s1_neg, false, false, cond)) {
        cond = emit_vcmp_cond(is_flt ? cc : (cc & 0x7U), a, b, is_flt, nan_rules);
      }
      if (vopc_is_int64(cop) && !is_sdwa && !is_dpp) {
        const std::string a64 = emit_msl_src_u64(s0, op.has_lit, op.lit, kMask);
        const std::string b64 = emit_msl_src_u64(s1, false, 0, kMask);
        cond = is_sint ? emit_vcmp_cond(cc & 0x7U, "as_type<long>(" + a64 + ")", "as_type<long>(" + b64 + ")", false)
                       : emit_vcmp_cond(cc & 0x7U, a64, b64, false);
      }
      if ((cop & 0x10U) != 0U) {
        body += ind + "exec_on = (exec_on && (" + cond + "));\n";
      } else {
        const std::uint32_t sdst =
            (is_sdwa && (((w1 >> 15U) & 1U) != 0U)) ? ((w1 >> 8U) & 0x7FU) : 106U;
        if (sdst < 108U) {
          // grokie iter19: lanes with EXEC=0 write 0 to the compare mask (RDNA2 ISA).
          body += ind + "s[" + std::to_string(sdst) + "] = ((exec_on && (" + cond + ")) ? 0xFFFFFFFFU : 0U);\n";
          if (is_wave64 && sdst + 1U < 108U) {  // wave64: 64-bit mask; keep the pair consistent
            body += ind + "s[" + std::to_string(sdst + 1U) + "] = s[" + std::to_string(sdst) + "];\n";
          }
        }
      }
      continue;
    }
    if ((w0 >> 31U) == 0U) {  // VOP2
      const std::uint32_t vop = (w0 >> 25U) & 0x3FU;
      const std::uint32_t d = ((w0 >> 17U) & 0xFFU) & kMask;
      const std::uint16_t raw_s0 = static_cast<std::uint16_t>(w0 & 0x1FFU);
      const std::uint32_t raw_s1 = (w0 >> 9U) & 0xFFU;
      const bool is_sdwa = (raw_s0 == 249U);
      const bool is_dpp = (raw_s0 == 250U || raw_s0 == 233U || raw_s0 == 234U);
      const std::uint16_t s0 = is_sdwa
          ? static_cast<std::uint16_t>((w1 & 0xFFU) + (((w1 >> 23U) & 1U) == 0U ? 256U : 0U))
          : (is_dpp ? static_cast<std::uint16_t>((w1 & 0xFFU) + 256U) : raw_s0);
      const std::uint16_t s1 = is_sdwa
          ? static_cast<std::uint16_t>(raw_s1 + (((w1 >> 31U) & 1U) == 0U ? 256U : 0U))
          : static_cast<std::uint16_t>(256U + raw_s1);
      const bool s0_abs = is_sdwa ? (((w1 >> 21U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 21U) & 1U) != 0U));
      const bool s0_neg = is_sdwa ? (((w1 >> 20U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 20U) & 1U) != 0U));
      const bool s1_abs = is_sdwa ? (((w1 >> 29U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 23U) & 1U) != 0U));
      const bool s1_neg = is_sdwa ? (((w1 >> 28U) & 1U) != 0U) : ((raw_s0 == 250U) && (((w1 >> 22U) & 1U) != 0U));
      const std::uint32_t s0_sel = is_sdwa ? ((w1 >> 16U) & 7U) : 6U;
      const bool s0_sext = is_sdwa && (((w1 >> 19U) & 1U) != 0U);
      const std::uint32_t s1_sel = is_sdwa ? ((w1 >> 24U) & 7U) : 6U;
      const bool s1_sext = is_sdwa && (((w1 >> 27U) & 1U) != 0U);
      const std::uint32_t dst_sel = is_sdwa ? ((w1 >> 8U) & 7U) : 6U;
      const std::uint32_t dst_unused = is_sdwa ? ((w1 >> 11U) & 3U) : 0U;
      const bool clamp = is_sdwa && (((w1 >> 13U) & 1U) != 0U);
      const std::uint32_t omod = is_sdwa ? ((w1 >> 14U) & 3U) : 0U;
      const std::string au_raw = is_sdwa || is_dpp ? u32(s0, op.has_lit, op.lit) : vdata(s0, op.has_lit, op.lit);
      const std::string bu_raw = u32(s1, false, 0);
      std::string au = is_sdwa ? apply_sdwa_src(au_raw, s0_sel, s0_sext) : au_raw;
      std::string bu = is_sdwa ? apply_sdwa_src(bu_raw, s1_sel, s1_sext) : bu_raw;
      const std::string af_base = (is_sdwa && s0_sel < 6U) ? ("as_type<float>(" + apply_sdwa_src(au_raw, s0_sel, false) + ")") : f32(s0, op.has_lit, op.lit);
      const std::string bf_base = (is_sdwa && s1_sel < 6U) ? ("as_type<float>(" + apply_sdwa_src(bu_raw, s1_sel, false) + ")") : f32(s1, false, 0);
      std::string af = wrap_vop3_fmod(af_base, s0_abs, s0_neg);
      const std::string bf = wrap_vop3_fmod(bf_base, s1_abs, s1_neg);
      // R331: apply FP32 sign modifiers to the extracted source bits before VCC selection.
      if (sdwa_cndmask && is_sdwa && vop == 1U) {
        au = wrap_b32_mod(au, s0_abs, s0_neg);
        bu = wrap_b32_mod(bu, s1_abs, s1_neg);
      }
      if (is_dpp && use_simd && !(vop == 32U || vop == 44U || vop == 33U || vop == 45U)) {
        body += emit_dpp_prefix(raw_s0, w1);
        au = dpp_subst(au, w1); af = dpp_subst(af, w1);
        const std::string vg = ind + (has_exec_ops ? "if (exec_on && dpp_ok) " : "if (dpp_ok) ");
        const std::string expr = emit_vop2_expr(vop, d, au, bu, af, bf, "(s[106] != 0U)", omod, clamp, nan_rules, fix_pkrtz);
        if (!expr.empty()) body += vg + "v[" + std::to_string(d) + "] = " + expr + ";\n";
        body += ind + "}\n";
        continue;
      }
      if (vop == 32U || vop == 44U) {
        body += v_guard + "v[" + std::to_string(d) + "] = as_type<uint>(fma(" + f32(s0, false, 0) +
                ", as_type<float>(" + std::to_string(op.lit) + "U), " + bf + "));\n";
      } else if (vop == 33U || vop == 45U) {
        body += v_guard + "v[" + std::to_string(d) + "] = as_type<uint>(fma(" + f32(s0, false, 0) +
                ", " + bf + ", as_type<float>(" + std::to_string(op.lit) + "U)));\n";
      } else {
        const std::string expr = emit_vop2_expr(vop, d, au, bu, af, bf, "(s[106] != 0U)", omod, clamp, nan_rules, fix_pkrtz);
        if (!expr.empty()) {
          body += emit_sdwa_dst(v_guard, d, expr, is_sdwa, dst_sel, dst_unused);
        } else {
          note_unhandled(4U, vop);
        }
      }
      continue;
    }
    const std::uint32_t enc6 = w0 >> 26U;
    if (enc6 == 0x35U) {  // VOP3
      const std::uint32_t raw_d = w0 & 0xFFU;
      const std::uint32_t d = raw_d & kMask;
      const std::uint32_t vop = (w0 >> 16U) & 0x3FFU;
      const std::uint32_t abs_mask = (w0 >> 8U) & 0x7U;
      const bool clamp = ((w0 >> 15U) & 1U) != 0U;
      const std::uint32_t omod = (w1 >> 27U) & 0x3U;
      const std::uint32_t neg_mask = (w1 >> 29U) & 0x7U;
      const std::uint16_t s0 = static_cast<std::uint16_t>(w1 & 0x1FFU);
      const std::uint16_t s1 = static_cast<std::uint16_t>((w1 >> 9U) & 0x1FFU);
      const std::uint16_t s2 = static_cast<std::uint16_t>((w1 >> 18U) & 0x1FFU);
      const std::string au = vdata(s0, op.has_lit, op.lit);
      const std::string bu = vdata(s1, op.has_lit, op.lit);
      const std::string cu = u32(s2, op.has_lit, op.lit);
      const std::string af = wrap_vop3_fmod(f32(s0, op.has_lit, op.lit), (abs_mask & 1U) != 0U, (neg_mask & 1U) != 0U);
      const std::string bf = wrap_vop3_fmod(f32(s1, op.has_lit, op.lit), (abs_mask & 2U) != 0U, (neg_mask & 2U) != 0U);
      const std::string cf = wrap_vop3_fmod(f32(s2, op.has_lit, op.lit), (abs_mask & 4U) != 0U, (neg_mask & 4U) != 0U);
      const std::string ds = v_guard + "v[" + std::to_string(d) + "] = ";
      auto fout = [&](std::string e) {
        return "as_type<uint>(" + wrap_vop3_fout(std::move(e), omod, clamp, nan_rules) + ")";
      };

      if (vop < 0x100U) {  // VOP3-encoded VOPC
        const bool is_flt = (vop < 0x80U);
        const bool is_sint = (vop >= 0x80U && vop < 0xC0U);
        const std::uint32_t cc = is_flt ? (vop & 0xFU) : (vop & 0x7U);
        const std::string a = is_flt ? af : (is_sint ? ("as_type<int>(" + au + ")") : au);
        const std::string b = is_flt ? bf : (is_sint ? ("as_type<int>(" + bu + ")") : bu);
        const bool s0_hi = ((w0 >> 11U) & 1U) != 0U;
        const bool s1_hi = ((w0 >> 12U) & 1U) != 0U;
        std::string cond;
        if (!emit_vopc_r274(vop, s0, s1, au, bu, af,
                            (abs_mask & 1U) != 0U, (neg_mask & 1U) != 0U,
                            (abs_mask & 2U) != 0U, (neg_mask & 2U) != 0U,
                            s0_hi, s1_hi, cond)) {
          cond = emit_vcmp_cond(cc, a, b, is_flt, nan_rules);
        }
        if (vopc_is_int64(vop)) {
          const std::string a64 = emit_msl_src_u64(s0, op.has_lit, op.lit, kMask);
          const std::string b64 = emit_msl_src_u64(s1, op.has_lit, op.lit, kMask);
          cond = is_sint ? emit_vcmp_cond(cc, "as_type<long>(" + a64 + ")", "as_type<long>(" + b64 + ")", false)
                         : emit_vcmp_cond(cc, a64, b64, false);
        }
        if ((vop & 0x10U) != 0U || raw_d == 126U || raw_d == 127U) {
          body += ind + "exec_on = (exec_on && (" + cond + "));\n";
        } else if (raw_d < 108U) {
          body += ind + "s[" + std::to_string(raw_d) + "] = ((exec_on && (" + cond + ")) ? 0xFFFFFFFFU : 0U);\n";
          if (is_wave64 && raw_d + 1U < 108U) {
            body += ind + "s[" + std::to_string(raw_d + 1U) + "] = s[" + std::to_string(raw_d) + "];\n";
          }
        }
      } else if (vop >= 0x100U && vop < 0x140U) {  // VOP3-encoded VOP2
        const std::string cond_expr = "(" + cu + " != 0U)";
        // gemini 30c: VOP3 v_cndmask_b32 (0x101) supports abs/neg sign-bit modifiers on src0/src1
        // (used by Renoir SDF Bezier root sign-flip in ps_150db6200).
        const std::string au_eff = (vop == 0x101U) ? wrap_b32_mod(au, (abs_mask & 1U) != 0U, (neg_mask & 1U) != 0U) : au;
        const std::string bu_eff = (vop == 0x101U) ? wrap_b32_mod(bu, (abs_mask & 2U) != 0U, (neg_mask & 2U) != 0U) : bu;
        const std::string expr = emit_vop2_expr(vop - 0x100U, d, au_eff, bu_eff, af, bf, cond_expr, omod, clamp, nan_rules, fix_pkrtz);
        if (!expr.empty()) {
          body += ds + expr + ";\n";
        } else {
          note_unhandled(3U, vop);
        }
      } else if (vop == 0x182U) {  // VOP3-encoded v_readfirstlane_b32
        const std::uint32_t sdst = raw_d & 0x7FU;
        if (sdst < 108U) {
          body += emit_readfirstlane(sdst, au);
        }
      } else if (vop >= 0x180U && vop < 0x200U) {  // VOP3-encoded VOP1
        const std::string expr = emit_vop1_expr(vop - 0x180U, au, af, omod, clamp, nan_rules, fix_cvt_sat);
        if (!expr.empty()) {
          body += ds + expr + ";\n";
        } else if (vop != 0x180U && vop != 0x19BU) {
          note_unhandled(3U, vop);
          static const bool kTraceUnh3 = std::getenv("PS5_TRACE_UNHANDLED") != nullptr;
          if (kTraceUnh3) std::fprintf(stderr, "[unhandled] VOP3-VOP1 op=%#x pc=%u\n", vop - 0x180U, op.word_offset);
        }
      } else if (vop == 0x140U) {  // v_fma_legacy_f32 (0 * inf/NaN = 0 -> returns cf)
        body += ds + fout("((" + af + " == 0.0f || " + bf + " == 0.0f) ? " + cf + " : fma(" + af + ", " + bf + ", " + cf + "))") + ";\n";
      } else if (vop == 0x141U || vop == 0x14BU) {  // v_mad_f32 / v_fma_f32
        body += ds + fout("fma(" + af + ", " + bf + ", " + cf + ")") + ";\n";
      } else if (vop == 0x142U) {  // v_mad_i32_i24
        body += ds + "as_type<uint>((((as_type<int>(" + au + ") << 8) >> 8) * ((as_type<int>(" + bu + ") << 8) >> 8)) + as_type<int>(" + cu + "));\n";
      } else if (vop == 0x143U) {  // v_mad_u32_u24
        body += ds + "(((" + au + " & 0xFFFFFFU) * (" + bu + " & 0xFFFFFFU)) + " + cu + ");\n";
      } else if (vop >= 0x144U && vop <= 0x147U) {  // v_cubeid/cubesc/cubetc/cubema_f32
        const char* cube_expr =
            (vop == 0x144U) ? "((az >= ax && az >= ay) ? ((cz < 0.0f) ? 5.0f : 4.0f) : ((ay >= ax) ? ((cy < 0.0f) ? 3.0f : 2.0f) : ((cx < 0.0f) ? 1.0f : 0.0f)))"
          : (vop == 0x145U) ? "((az >= ax && az >= ay) ? ((cz < 0.0f) ? -cx : cx) : ((ay >= ax) ? cx : ((cx < 0.0f) ? cz : -cz)))"
          : (vop == 0x146U) ? "((az >= ax && az >= ay) ? -cy : ((ay >= ax) ? ((cy < 0.0f) ? -cz : cz) : -cy))"
                            : "(2.0f * max(max(ax, ay), az))";
        body += v_guard + "{ float cx = " + af + ", cy = " + bf + ", cz = " + cf +
                ", ax = fabs(cx), ay = fabs(cy), az = fabs(cz); v[" + std::to_string(d) + "] = " +
                fout(cube_expr) + "; }\n";
      } else if (vop == 0x148U) {  // v_bfe_u32
        body += ds + "((" + au + " >> (" + bu + " & 31U)) & (((" + cu + " & 31U) == 0U) ? 0U : (0xFFFFFFFFU >> (32U - min(" + cu + " & 31U, 32U)))));\n";
      } else if (vop == 0x149U) {  // v_bfe_i32
        body += ds + "as_type<uint>((as_type<int>(" + au + ") << (32U - min(((" + bu + " & 31U) + (" + cu + " & 31U)), 32U))) >> (32U - min(" + cu + " & 31U, 32U)));\n";
      } else if (vop == 0x14AU) {  // v_bfi_b32
        body += ds + "((" + au + " & " + bu + ") | (~" + au + " & " + cu + "));\n";
      } else if (vop == 0x14EU) {  // v_alignbit_b32
        body += ds + "(uint((ulong(" + au + ") << 32ULL | ulong(" + bu + ")) >> (" + cu + " & 31U)));\n";
      } else if (vop == 0x14FU) {  // v_alignbyte_b32
        body += ds + "(uint((ulong(" + au + ") << 32ULL | ulong(" + bu + ")) >> ((" + cu + " & 3U) * 8U)));\n";
      } else if (vop == 0x151U) {  // v_min3_f32
        body += ds + fout(nan_rules ? ("g_fmin3(" + af + ", " + bf + ", " + cf + ")") : ("min(" + af + ", min(" + bf + ", " + cf + "))")) + ";\n";
      } else if (vop == 0x154U) {  // v_max3_f32
        body += ds + fout(nan_rules ? ("g_fmax3(" + af + ", " + bf + ", " + cf + ")") : ("max(" + af + ", max(" + bf + ", " + cf + "))")) + ";\n";
      } else if (vop == 0x157U) {  // v_med3_f32
        body += ds + fout(nan_rules ? ("g_fmed3(" + af + ", " + bf + ", " + cf + ")") : ("clamp(" + af + ", min(" + bf + ", " + cf + "), max(" + bf + ", " + cf + "))")) + ";\n";
      } else if (vop == 0x152U) {  // v_min3_i32
        body += ds + "as_type<uint>(min(as_type<int>(" + au + "), min(as_type<int>(" + bu + "), as_type<int>(" + cu + "))));\n";
      } else if (vop == 0x153U) {  // v_min3_u32
        body += ds + "min(" + au + ", min(" + bu + ", " + cu + "));\n";
      } else if (vop == 0x155U) {  // v_max3_i32
        body += ds + "as_type<uint>(max(as_type<int>(" + au + "), max(as_type<int>(" + bu + "), as_type<int>(" + cu + "))));\n";
      } else if (vop == 0x156U) {  // v_max3_u32
        body += ds + "max(" + au + ", max(" + bu + ", " + cu + "));\n";
      } else if (vop == 0x158U) {  // v_med3_i32
        body += ds + "as_type<uint>(clamp(as_type<int>(" + au + "), min(as_type<int>(" + bu + "), as_type<int>(" + cu + ")), max(as_type<int>(" + bu + "), as_type<int>(" + cu + "))));\n";
      } else if (vop == 0x159U) {  // v_med3_u32
        body += ds + "clamp(" + au + ", min(" + bu + ", " + cu + "), max(" + bu + ", " + cu + "));\n";
      } else if (vop == 0x169U || vop == 0x16BU) {  // v_mul_lo_u32 / v_mul_lo_i32
        body += ds + "(" + au + " * " + bu + ");\n";
      } else if (vop == 0x16AU) {  // v_mul_hi_u32
        body += ds + "mulhi(" + au + ", " + bu + ");\n";
      } else if (vop == 0x16CU) {  // v_mul_hi_i32
        body += ds + "as_type<uint>(mulhi(as_type<int>(" + au + "), as_type<int>(" + bu + ")));\n";
      } else if (vop == 0x178U) {  // v_xor3_b32
        body += ds + "(" + au + " ^ " + bu + " ^ " + cu + ");\n";
      } else if (vop == 0x346U || vop == 0x376U) {  // v_lshl_add_u32
        body += ds + "((" + au + " << (" + bu + " & 31U)) + " + cu + ");\n";
      } else if (vop == 0x347U) {  // v_add_lshl_u32
        body += ds + "((" + au + " + " + bu + ") << (" + cu + " & 31U));\n";
      } else if (vop == 0x369U) {  // v_cvt_pknorm_u16_f32
        const std::string ca = nan_rules ? ("g_fclamp(" + af + ")") : ("clamp(" + af + ", 0.0f, 1.0f)");
        const std::string cb = nan_rules ? ("g_fclamp(" + bf + ")") : ("clamp(" + bf + ", 0.0f, 1.0f)");
        body += ds + "((uint(" + ca + " * 65535.0f + 0.5f) & 0xFFFFU) | ((uint(" + cb + " * 65535.0f + 0.5f) & 0xFFFFU) << 16U));\n";
      } else if (vop == 0x36AU) {  // v_cvt_pk_u16_u32
        body += ds + "((" + au + " & 0xFFFFU) | ((" + bu + " & 0xFFFFU) << 16U));\n";
      } else if (vop == 0x36DU) {  // v_add3_u32
        body += ds + "(" + au + " + " + bu + " + " + cu + ");\n";
      } else if (vop == 0x36FU) {  // v_lshl_or_b32
        body += ds + "((" + au + " << (" + bu + " & 31U)) | " + cu + ");\n";
      } else if (vop == 0x2FFU || vop == 0x300U || vop == 0x301U) {
        // grokie iter20: v_lshlrev_b64 / v_lshrrev_b64 / v_ashrrev_i64 vdst[2], shift, src64
        // (wave64 ballot idiom: v_lshrrev_b64 v[1:2], (lane & 60), vcc).
        const std::string x = vdata64(s1, op.has_lit, op.lit);
        const std::string sh = "(" + au + " & 63U)";
        const std::string e = (vop == 0x2FFU) ? ("(" + x + " << " + sh + ")")
                            : (vop == 0x300U) ? ("(" + x + " >> " + sh + ")")
                                              : ("as_type<ulong>(as_type<long>(" + x + ") >> " + sh + ")");
        body += v_guard + "{ ulong sh64 = " + e + "; v[" + std::to_string(d) + "] = uint(sh64); v[" +
                std::to_string((d + 1U) & kMask) + "] = uint(sh64 >> 32UL); }\n";
      } else if (vop == 0x303U) {  // v_add_nc_u16 (with op_sel)
        const bool s0_hi = ((w0 >> 11U) & 1U) != 0U;
        const bool s1_hi = ((w0 >> 12U) & 1U) != 0U;
        const bool dst_hi = ((w0 >> 14U) & 1U) != 0U;
        const std::string a16 = s0_hi ? "((" + au + " >> 16U) & 0xFFFFU)" : "(" + au + " & 0xFFFFU)";
        const std::string b16 = s1_hi ? "((" + bu + " >> 16U) & 0xFFFFU)" : "(" + bu + " & 0xFFFFU)";
        const std::string r16 = "((" + a16 + " + " + b16 + ") & 0xFFFFU)";
        body += ds + (dst_hi ? "((v[" + std::to_string(d) + "] & 0xFFFFU) | (" + r16 + " << 16U))"
                             : "((v[" + std::to_string(d) + "] & 0xFFFF0000U) | " + r16 + ")") + ";\n";
      } else if (vop == 0x351U || vop == 0x354U || vop == 0x357U) {  // v_min3/max3/med3_f16 (with op_sel)
        const bool s0_hi = ((w0 >> 11U) & 1U) != 0U;
        const bool s1_hi = ((w0 >> 12U) & 1U) != 0U;
        const bool s2_hi = ((w0 >> 13U) & 1U) != 0U;
        const bool dst_hi = ((w0 >> 14U) & 1U) != 0U;
        auto h16 = [&](const std::string& raw, bool hi, std::uint32_t bit) -> std::string {
          std::string e = "float(as_type<half>(ushort(" + (hi ? "(" + raw + " >> 16U)" : raw) + " & 0xFFFFU)))";
          return wrap_vop3_fmod(std::move(e), (abs_mask & bit) != 0U, (neg_mask & bit) != 0U);
        };
        const std::string h0 = h16(au, s0_hi, 1U), h1 = h16(bu, s1_hi, 2U), h2 = h16(cu, s2_hi, 4U);
        const std::string res = nan_rules
            ? ((vop == 0x351U) ? ("g_fmin3(" + h0 + ", " + h1 + ", " + h2 + ")")
             : (vop == 0x354U) ? ("g_fmax3(" + h0 + ", " + h1 + ", " + h2 + ")")
                               : ("g_fmed3(" + h0 + ", " + h1 + ", " + h2 + ")"))
            : ((vop == 0x351U) ? "min(" + h0 + ", min(" + h1 + ", " + h2 + "))"
             : (vop == 0x354U) ? "max(" + h0 + ", max(" + h1 + ", " + h2 + "))"
                               : "clamp(" + h0 + ", min(" + h1 + ", " + h2 + "), max(" + h1 + ", " + h2 + "))");
        const std::string packed = "uint(as_type<ushort>(half(" + wrap_vop3_fout(res, omod, clamp, nan_rules) + ")))";
        body += ds + (dst_hi ? "((v[" + std::to_string(d) + "] & 0xFFFFU) | (" + packed + " << 16U))"
                             : "((v[" + std::to_string(d) + "] & 0xFFFF0000U) | " + packed + ")") + ";\n";
      } else if (vop == 0x15DU) {  // v_sad_u32: abs(S0.u - S1.u) + S2.u
        const std::string ad = "((" + au + " >= " + bu + ") ? (" + au + " - " + bu + ") : (" + bu + " - " + au + "))";
        body += ds + (clamp ? ("uint(min(ulong(" + ad + ") + ulong(" + cu + "), 0xFFFFFFFFUL))")
                            : ("(" + ad + " + " + cu + ")")) + ";\n";
      } else if (vop == 0x363U) {  // v_bfm_b32
        body += ds + "(((1U << (" + au + " & 31U)) - 1U) << (" + bu + " & 31U));\n";
      } else if (vop == 0x364U) {  // v_bcnt_u32_b32
        body += ds + "(popcount(" + au + ") + " + bu + ");\n";
      } else if (vop == 0x365U) {  // v_mbcnt_lo_u32_b32: popcount(mask & lanes below me) + src1
        if (use_simd) {
          body += ds + "(popcount(" + au + " & (wlane >= 32U ? 0xFFFFFFFFU : ((1U << wlane) - 1U))) + " + bu + ");\n";
        } else {
          body += ds + bu + ";\n";
        }
      } else if (vop == 0x366U) {  // v_mbcnt_hi_u32_b32
        if (use_simd) {
          body += ds + "(popcount(" + au + " & (wlane >= 32U ? ((1U << (wlane - 32U)) - 1U) : 0U)) + " + bu + ");\n";
        } else {
          body += ds + bu + ";\n";
        }
      } else if (vop == 0x360U) {  // v_readlane_b32 sdst, vsrc0, ssrc1
        const std::uint32_t sdst = raw_d & 0x7FU;
        if (sdst < 108U) {
          body += ind + "s[" + std::to_string(sdst) + "] = " +
                  (use_simd ? ("simd_broadcast(" + au + ", ushort(" + bu + " & 31U))") : au) + ";\n";
        }
      } else if (vop == 0x361U) {  // v_writelane_b32 vdst, ssrc0, ssrc1
        body += v_guard + std::string(is_wave64 ? "if (wlane == (" : "if ((lane_id & 31U) == (") + bu +
                (is_wave64 ? " & 63U)) { v[" : " & 31U)) { v[") + std::to_string(d) + "] = " + au + "; }\n";
      } else if (vop == 0x371U) {  // v_and_or_b32
        body += ds + "((" + au + " & " + bu + ") | " + cu + ");\n";
      } else if (vop == 0x372U) {  // v_or3_b32
        body += ds + "(" + au + " | " + bu + " | " + cu + ");\n";
      } else if (vop == 0x377U || vop == 0x378U) {  // v_permlane16_b32 / v_permlanex16_b32
        if (use_simd) {
          const std::string half_expr = (vop == 0x378U) ? "((lane_id & 16U) ^ 16U)" : "(lane_id & 16U)";
          body += v_guard + "{ uint pl_l = lane_id & 15U; uint pl_sel = (((pl_l < 8U) ? " + bu +
                  " : " + cu + ") >> ((pl_l & 7U) * 4U)) & 15U; uint pl_src = " + half_expr +
                  " | pl_sel; v[" + std::to_string(d) + "] = simd_shuffle(" + au + ", ushort(pl_src)); }\n";
        } else {
          body += ds + au + ";\n";
        }
      } else {
        note_unhandled(3U, vop);
      }
      continue;
    }
    if (enc6 == 0x33U) {  // VOP3P (packed 16-bit / mixed-precision FMA)
      const std::uint32_t d = (w0 & 0xFFU) & kMask;
      const std::uint32_t vop = (w0 >> 16U) & 0x7FU;
      const std::uint16_t s0 = static_cast<std::uint16_t>(w1 & 0x1FFU);
      const std::uint16_t s1 = static_cast<std::uint16_t>((w1 >> 9U) & 0x1FFU);
      const std::uint16_t s2 = static_cast<std::uint16_t>((w1 >> 18U) & 0x1FFU);
      const std::string ds = v_guard + "v[" + std::to_string(d) + "] = ";
      if (vop == 0x0EU || vop == 0x0FU || vop == 0x10U) {
        const std::string a = "as_type<half2>(" + u32(s0, op.has_lit, op.lit) + ")";
        const std::string b = "as_type<half2>(" + u32(s1, op.has_lit, op.lit) + ")";
        const std::string c = "as_type<half2>(" + u32(s2, op.has_lit, op.lit) + ")";
        if (vop == 0x0EU) body += ds + "as_type<uint>(fma(" + a + ", " + b + ", " + c + "));\n";
        else if (vop == 0x0FU) body += ds + "as_type<uint>(" + a + " + " + b + ");\n";
        else body += ds + "as_type<uint>(" + a + " * " + b + ");\n";
      } else if (fma_mix_enabled_for(shader_addr) && (vop == 0x20U || vop == 0x21U || vop == 0x22U)) {
        // gemini r271/r272: RDNA2 V_FMA_MIX_F32 (0x20) / V_FMA_MIXLO_F16 (0x21) / V_FMA_MIXHI_F16 (0x22).
        // Verified from cs_71d03f6c00 pc=527..545: OP_SEL_HI[0]=bit59 (w1[27]), [1]=bit60 (w1[28]), [2]=bit14 (w0[14]).
        // NEG_HI (w0[10:8]) acts as ABS[2:0]; NEG (w1[31:29]) acts as NEG[2:0] (abs applied before neg).
        const std::uint32_t abs_mask = (w0 >> 8U) & 0x7U;
        const std::uint32_t opsel = (w0 >> 11U) & 0x7U;
        const bool hi0 = ((w1 >> 27U) & 1U) != 0U;
        const bool hi1 = ((w1 >> 28U) & 1U) != 0U;
        const bool hi2 = ((w0 >> 14U) & 1U) != 0U;
        const bool clmp = ((w0 >> 15U) & 1U) != 0U;
        const std::uint32_t neg_mask = (w1 >> 29U) & 0x7U;
        auto mix_src = [&](std::uint16_t src, bool is_f16, bool sel_hi, bool is_abs, bool is_neg) -> std::string {
          std::string e;
          if (!is_f16) {
            e = f32(src, op.has_lit, op.lit);
          } else if (const char* fconst = inline_float_literal(src)) {
            // r272: in an f16 operand slot, inline float constants 240..248 supply the f16 constant directly
            // (not the low 16 bits of the f32 representation, which would be 0x0000 for 0.5/1.0/2.0/4.0).
            e = std::string("float(half(") + fconst + "f))";
            ++result.fma_mix_inline_f16_count;
          } else {
            const std::string raw = u32(src, op.has_lit, op.lit);
            e = sel_hi ? ("float(as_type<half>(ushort((" + raw + " >> 16U) & 0xFFFFU)))")
                       : ("float(as_type<half>(ushort((" + raw + ") & 0xFFFFU)))");
          }
          return wrap_vop3_fmod(std::move(e), is_abs, is_neg);
        };
        const std::string ma = mix_src(s0, hi0, (opsel & 1U) != 0U, (abs_mask & 1U) != 0U, (neg_mask & 1U) != 0U);
        const std::string mb = mix_src(s1, hi1, (opsel & 2U) != 0U, (abs_mask & 2U) != 0U, (neg_mask & 2U) != 0U);
        const std::string mc = mix_src(s2, hi2, (opsel & 4U) != 0U, (abs_mask & 4U) != 0U, (neg_mask & 4U) != 0U);
        std::string res = "fma(" + ma + ", " + mb + ", " + mc + ")";
        if (clmp) res = wrap_vop3_fout(std::move(res), 0U, true, nan_rules);
        if (vop == 0x20U) {
          body += ds + "as_type<uint>(" + res + ");\n";
        } else if (vop == 0x21U) {
          body += ds + "((v[" + std::to_string(d) + "] & 0xFFFF0000U) | uint(as_type<ushort>(half(" + res + "))));\n";
        } else {
          body += ds + "((v[" + std::to_string(d) + "] & 0xFFFFU) | (uint(as_type<ushort>(half(" + res + "))) << 16U));\n";
        }
        ++result.fma_mix_count;
      } else {
        note_unhandled(9U, vop);
      }
      continue;
    }
    if (enc6 == 0x3DU) {  // SMEM
      const std::uint32_t sop = (w0 >> 18U) & 0xFFU;
      const std::uint32_t raw_sdst = (w0 >> 6U) & 0x7FU;
      const std::uint32_t soff = (w1 >> 25U) & 0x7FU;
      const std::uint32_t byte_off = w1 & 0x1FFFFFU;
      if ((sop == 0x24U || sop == 0x25U) && raw_sdst < 107U) {  // s_memtime / s_memrealtime
        body += ind + "shader_clk += 4096U; s[" + std::to_string(raw_sdst) + "] = uint(shader_clk); s[" +
                std::to_string(raw_sdst + 1U) + "] = uint(ulong(shader_clk) >> 32UL);\n";
        continue;
      }
      if (sop <= 12U && (op.bound_slot >= 0 || op.bound_slot == -2)) {
        const std::string slot_s = std::to_string(static_cast<int>(op.bound_slot));
        const std::uint32_t cnt = (sop == 0U || sop == 8U) ? 1U :
                                  (sop == 1U || sop == 9U) ? 2U :
                                  (sop == 2U || sop == 10U) ? 4U :
                                  (sop == 3U || sop == 11U) ? 8U : 16U;
        if (op.bound_slot == -2) {
          for (unsigned k = 0; k < cnt && raw_sdst + k < 108U; ++k)
            body += ind + "s[" + std::to_string(raw_sdst + k) + "] = 0U;\n";
          continue;
        }
        const bool r335_vsharp = (sop >= 8U && sop <= 12U);
        std::int32_t r335_pc_slot = -1;
        if (r335_vsharp && r335_smem_log) {
          for (std::size_t pi = 0U; pi < r335_log_pcs.size() && pi < 64U; ++pi) {
            if (r335_log_pcs[pi] == op.word_offset) {
              r335_pc_slot = static_cast<std::int32_t>(pi);
              break;
            }
          }
        }
        const bool r335_check = r335_vsharp && (r335_smem_mode == 1 || r335_smem_mode == 2 || r335_pc_slot >= 0);
        const std::string dw_expr = (soff < 108U)
            ? ("((" + std::to_string(byte_off) + "U + s[" + std::to_string(soff) + "]) >> 2U)")
            : (std::to_string(byte_off >> 2U) + "U");
        body += ind + "{ ";
        if (r335_check) {
          const std::uint8_t sbase = static_cast<std::uint8_t>((w0 & 0x3FU) * 2U);
          const std::string sr1 = "s[" + std::to_string((sbase + 1U) & kSMask) + "]";
          const std::string sr2 = "s[" + std::to_string((sbase + 2U) & kSMask) + "]";
          const std::string boff64_expr = (soff < 108U)
              ? ("(ulong(" + std::to_string(byte_off) + "U) + ulong(s[" + std::to_string(soff) + "]))")
              : ("ulong(" + std::to_string(byte_off) + "U)");
          body += "const ulong sm_boff64 = " + boff64_expr + ";\n";
          body += ind + "  const ulong sm_dw64 = sm_boff64 >> 2UL;\n";
          body += ind + "  const ulong sm_aligned_boff = sm_dw64 << 2UL;\n";
          body += ind + "  const uint sm_str = (" + sr1 + " >> 16U) & 0x3FFFU;\n";
          body += ind + "  const uint sm_nrec = " + sr2 + ";\n";
          body += ind + "  const ulong sm_lim = (sm_str != 0U) ? (ulong(sm_nrec) * ulong(sm_str)) : ulong(sm_nrec);\n";
          if (r335_smem_mode == 0) body += ind + "  uint sm_dw = " + dw_expr + ";\n";
          if (r335_pc_slot >= 0) body += ind + "  uint sm_oob_cnt = 0U;\n";
          for (std::uint32_t k = 0; k < cnt && (raw_sdst + k) < 108U; ++k) {
            const std::string ks = std::to_string(k) + "U";
            const std::string oob_cond = "(sm_nrec == 0U) || ((sm_aligned_boff + " +
                                         std::to_string(k * 4U) + "UL + 4UL) > sm_lim)";
            body += ind + "  const bool sm_oob_" + ks + " = " + oob_cond + ";\n";
            if (r335_pc_slot >= 0) body += ind + "  if (sm_oob_" + ks + ") ++sm_oob_cnt;\n";
            if (r335_smem_mode == 1) {
              body += ind + "  s[" + std::to_string(raw_sdst + k) + "] = (!sm_oob_" + ks + " && (sm_dw64 + " +
                      std::to_string(k) + "UL) < ulong(g_buf_dw[" + slot_s + "])) ? g_buf" + slot_s +
                      "[uint(sm_dw64 + " + std::to_string(k) + "UL)] : 0U;\n";
            } else if (r335_smem_mode == 2) {
              body += ind + "  if (!sm_oob_" + ks + ") s[" + std::to_string(raw_sdst + k) + "] = ((sm_dw64 + " +
                      std::to_string(k) + "UL) < ulong(g_buf_dw[" + slot_s + "])) ? g_buf" + slot_s +
                      "[uint(sm_dw64 + " + std::to_string(k) + "UL)] : 0U;\n";
            } else {
              body += ind + "  s[" + std::to_string(raw_sdst + k) + "] = ((sm_dw + " + ks +
                      ") < g_buf_dw[" + slot_s + "]) ? g_buf" + slot_s + "[sm_dw + " + ks + "] : 0U;\n";
            }
          }
          if (r335_pc_slot >= 0) {
            const std::uint32_t pc_dw = op.word_offset;
            const std::uint32_t slot_u = static_cast<std::uint32_t>(op.bound_slot);
            body += ind + "  {\n" +
                    ind + "    const uint sm_dsl = min(s_regs[20], 4095U);\n" +
                    ind + "    device atomic_uint* sm_ld = g_loopcap + 2105344U + sm_dsl * 512U + " +
                    std::to_string(static_cast<std::uint32_t>(r335_pc_slot) * 8U) + "U;\n" +
                    ind + "    atomic_store_explicit(&sm_ld[0], " + std::to_string(pc_dw) + "U, memory_order_relaxed);\n" +
                    ind + "    atomic_store_explicit(&sm_ld[1], (" + std::to_string(slot_u) + "U | (sm_str << 8U)), memory_order_relaxed);\n" +
                    ind + "    atomic_store_explicit(&sm_ld[2], sm_nrec, memory_order_relaxed);\n" +
                    ind + "    atomic_fetch_max_explicit(&sm_ld[3], (sm_boff64 > 0xFFFFFFFFUL) ? 0xFFFFFFFFU : uint(sm_boff64), memory_order_relaxed);\n" +
                    ind + "    atomic_fetch_add_explicit(&sm_ld[4], " + std::to_string(cnt) + "U, memory_order_relaxed);\n" +
                    ind + "    atomic_fetch_add_explicit(&sm_ld[5], " + std::to_string(cnt) + "U - sm_oob_cnt, memory_order_relaxed);\n" +
                    ind + "    atomic_fetch_add_explicit(&sm_ld[6], sm_oob_cnt, memory_order_relaxed);\n" +
                    ind + "    atomic_fetch_max_explicit(&sm_ld[7], uint(sm_boff64 >> 32UL), memory_order_relaxed);\n" +
                    ind + "  }\n";
          }
        } else {
          body += "uint sm_dw = " + dw_expr + ";\n";
          for (std::uint32_t k = 0; k < cnt && (raw_sdst + k) < 108U; ++k) {
            const std::string ks = std::to_string(k) + "U";
            body += ind + "  s[" + std::to_string(raw_sdst + k) + "] = ((sm_dw + " + ks +
                    ") < g_buf_dw[" + slot_s + "]) ? g_buf" + slot_s + "[sm_dw + " + ks + "] : 0U;\n";
          }
        }
        // Preserve the runtime byte offset before the T# overwrites its parent.
        // Independent of the static slot assignment and legacy bindless selection.
        if (cube334 && raw_sdst <= 104U && (raw_sdst & 3U) == 0 && (sop == 3U || sop == 11U))
          body += ind + "  r334_idx[" + std::to_string(raw_sdst >> 2U) + "] = " +
                  (soff < 108U ? "(sm_dw >> 3U)" : "0xffffffffU") + ";\n";
        if (result.has_bindless_tex && (raw_sdst & 3U) == 0U && raw_sdst <= 104U) {
          if (op.is_bindless_smem && op.bound_slot == result.bindless_tex_buf_slot) {
            body += ind + "  btex_idx[" + std::to_string(raw_sdst >> 2U) + "U] = (sm_dw >> 3U);\n";
          } else if (sop == 3U || sop == 11U) {
            body += ind + "  btex_idx[" + std::to_string(raw_sdst >> 2U) + "U] = 0xFFFFFFFFU;\n";
          }
        }
        body += ind + "}\n";
      } else if (sop > 12U && sop != 0x20U && sop != 0x21U && sop != 0x22U) {
        note_unhandled(14U, sop);
      }
      continue;
    }
    if (enc6 == 0x36U && (stage == ShaderStage::Compute || is_mesh) && !(w0 & (1U << 17U))) {
      const unsigned ds = (w0 >> 18U) & 255U;
      // grokie iter21: ds_write_addtid_b32 (0xB0) / ds_read_addtid_b32 (0xB1):
      // LDS[M0.base + offset + TID*4]. M0 reads as 0 in this compiler (see emit src 124).
      // These were silently dropped, so a loop bound staged through LDS (cs 0x71d03a4600)
      // read a stale VGPR and ran to the loop cap once getpc tables returned real data.
      if (ds == 0xB0U || ds == 0xB1U) {
        const std::string off = std::to_string(w0 & 65535U) + "U";
        body += v_guard + "{ ulong addr = " + off + " + ulong(wlane) * 4UL; ";
        if (ds == 0xB0U) {
          const std::string lds_max4 = std::to_string((is_mesh ? 16384U : 32768U) - 4U) + "U";
          body += "if (addr <= " + lds_max4 + ") lds[addr / 4U] = v[" + std::to_string(((w1 >> 8U) & 255U) & kMask) + "]; }\n";
        } else {
          const std::string lds_max4 = std::to_string((is_mesh ? 16384U : 32768U) - 4U) + "U";
          body += "v[" + std::to_string(((w1 >> 24U) & 255U) & kMask) + "] = (addr <= " + lds_max4 + ") ? lds[addr / 4U] : 0U; }\n";
        }
        continue;
      }
      // grokie iter21: ds_bpermute_b32 (0xB3): vdst = data0 of lane ((vaddr + offset) >> 2).
      // Lanes are resolved inside the 32-lane simdgroup (wave64 cross-half pulls are not modelled).
      if (ds == 0xB3U && use_simd) {
        const std::string addr_v = "v[" + std::to_string(w1 & 255U & kMask) + "]";
        const std::string dat = "v[" + std::to_string(((w1 >> 8U) & 255U) & kMask) + "]";
        const std::string off = std::to_string(w0 & 65535U) + "U";
        body += ind + "{ uint bp_t = simd_shuffle(" + dat + ", ushort(((" + addr_v + " + " + off +
                ") >> 2U) & 31U)); " + (has_exec_ops ? "if (exec_on) " : "") + "v[" +
                std::to_string(((w1 >> 24U) & 255U) & kMask) + "] = bp_t; }\n";
        continue;
      }
      // grokie iter21: 32-bit LDS atomics (were silently dropped; _rtn forms left vdst stale).
      // u32/i32/b32 ops 0x00-0x0B (+0x20 rtn), wrxchg_rtn 0x2D, min/max_f32 0x12/0x13 (+0x20),
      // add_f32 0x15 / add_rtn_f32 0x55. Address = vaddr + offset16 (M0 ignored, as elsewhere).
      {
        const bool rtn = (ds >= 0x20U && ds <= 0x2BU) || ds == 0x2DU || ds == 0x32U || ds == 0x33U || ds == 0x55U;
        const unsigned base_op = ds == 0x55U ? 0x15U : (rtn ? ds - 0x20U : ds);
        const bool is_atomic = (base_op <= 0x0BU) || base_op == 0x0DU || base_op == 0x12U || base_op == 0x13U ||
                               base_op == 0x15U;
        if (is_atomic && (rtn || base_op != 0x0DU)) {
          const std::string addr_v = "v[" + std::to_string(w1 & 255U & kMask) + "]";
          const std::string dat = "v[" + std::to_string(((w1 >> 8U) & 255U) & kMask) + "]";
          const std::string off = std::to_string(w0 & 65535U) + "U";
          body += v_guard + "{ ulong addr = ulong(" + addr_v + ") + " + off + "; uint at_old = 0U;\n";
          body += ind + "  if (addr <= " + std::to_string((is_mesh ? 16384U : 32768U) - 4U) + "U) { threadgroup atomic_uint* ap = (threadgroup atomic_uint*)&lds[addr / 4U];\n";
          const char* simple = nullptr;
          switch (base_op) {
            case 0x00U: simple = "atomic_fetch_add_explicit"; break;
            case 0x01U: simple = "atomic_fetch_sub_explicit"; break;
            case 0x09U: simple = "atomic_fetch_and_explicit"; break;
            case 0x0AU: simple = "atomic_fetch_or_explicit"; break;
            case 0x0BU: simple = "atomic_fetch_xor_explicit"; break;
            case 0x07U: simple = "atomic_fetch_min_explicit"; break;
            case 0x08U: simple = "atomic_fetch_max_explicit"; break;
            case 0x0DU: simple = "atomic_exchange_explicit"; break;
            default: break;
          }
          if (simple != nullptr) {
            body += ind + "    at_old = " + simple + "(ap, " + dat + ", memory_order_relaxed);\n";
          } else {
            // CAS loop: rsub, inc, dec, signed min/max, float min/max/add.
            std::string nv;
            switch (base_op) {
              case 0x02U: nv = dat + " - at_old"; break;
              case 0x03U: nv = "(at_old >= " + dat + ") ? 0U : (at_old + 1U)"; break;
              case 0x04U: nv = "((at_old == 0U) || (at_old > " + dat + ")) ? " + dat + " : (at_old - 1U)"; break;
              case 0x05U: nv = "as_type<uint>(min(as_type<int>(at_old), as_type<int>(" + dat + ")))"; break;
              case 0x06U: nv = "as_type<uint>(max(as_type<int>(at_old), as_type<int>(" + dat + ")))"; break;
              case 0x12U: nv = std::string("as_type<uint>(") + (nan_rules ? "g_fmin" : "fmin") + "(as_type<float>(at_old), as_type<float>(" + dat + ")))"; break;
              case 0x13U: nv = std::string("as_type<uint>(") + (nan_rules ? "g_fmax" : "fmax") + "(as_type<float>(at_old), as_type<float>(" + dat + ")))"; break;
              default: nv = "as_type<uint>(as_type<float>(at_old) + as_type<float>(" + dat + "))"; break;
            }
            body += ind + "    at_old = atomic_load_explicit(ap, memory_order_relaxed);\n";
            body += ind + "    for (uint at_i = 0U; at_i < 64U; ++at_i) { uint at_new = " + nv +
                    "; if (atomic_compare_exchange_weak_explicit(ap, &at_old, at_new, memory_order_relaxed, memory_order_relaxed)) break; }\n";
          }
          body += ind + "  }\n";
          if (rtn) body += ind + "  v[" + std::to_string(((w1 >> 24U) & 255U) & kMask) + "] = at_old;\n";
          body += ind + "}\n";
          continue;
        }
      }
      const bool write = ds == 13 || ds == 14 || ds == 15 || ds == 30 || ds == 31 ||
                         ds == 77 || ds == 78 || ds == 79 || ds == 223;
      const bool read = (ds >= 54 && ds <= 60) || ds == 118 || ds == 119 || ds == 120 || ds == 255;
      if (!write && !read) { note_unhandled(10U, ds); continue; }
      const bool paired32 = ds == 14 || ds == 15 || ds == 55 || ds == 56;
      const bool paired64 = ds == 78 || ds == 79 || ds == 119 || ds == 120;
      const bool st64 = ds == 15 || ds == 56 || ds == 79 || ds == 120;
      const unsigned width = ds == 30 || ds == 57 || ds == 58 ? 1 :
                             ds == 31 || ds == 59 || ds == 60 ? 2 : 4;
      const unsigned count = ds == 223 || ds == 255 || paired64 ? 4 : paired32 || ds == 77 || ds == 118 ? 2 : 1;
      body += v_guard + "{ ulong base = v[" + std::to_string(w1 & kMask) + "];\n";
      for (unsigned k = 0; k < count; ++k) {
        unsigned offset = 0U;
        unsigned reg = 0U;
        if (paired64) {
          const unsigned pair_idx = k >> 1U;
          const unsigned sub_dw = k & 1U;
          offset = ((w0 >> (8 * pair_idx)) & 255U) * (st64 ? 512U : 8U) + 4U * sub_dw;
          reg = write ? (((w1 >> (8 + 8 * pair_idx)) & 255U) + sub_dw)
                      : (((w1 >> 24) & 255U) + k);
        } else if (paired32) {
          offset = ((w0 >> (8 * k)) & 255U) * (st64 ? 256U : 4U);
          reg = write ? ((w1 >> (8 + 8 * k)) & 255U) : (((w1 >> 24) & 255U) + k);
        } else {
          offset = (w0 & 65535U) + 4U * k;
          reg = write ? (((w1 >> 8) & 255U) + k) : (((w1 >> 24) & 255U) + k);
        }
        const std::string vg = "v[" + std::to_string(reg & kMask) + "]";
        const std::string type = width == 4 ? "uint" : width == 2 ? (ds == 59 ? "short" : "ushort")
                                                                  : (ds == 57 ? "char" : "uchar");
        const std::string mem = "((threadgroup " + type + "*)lds)[addr / " + std::to_string(width) + "U]";
        body += ind + "  { ulong addr = base + " + std::to_string(offset) + "U; ";
        const auto valid = "addr <= " + std::to_string((is_mesh ? 16384U : 32768U) - width) + "U";
        body += write ? "if (" + valid + ") " + mem + " = " + type + "(" + vg + ");"
                      : vg + " = (" + valid + ") ? uint(" + mem + ") : 0U;";
        body += " }\n";
      }
      body += ind + "}\n";
      continue;
    }
    if (enc6 == 0x36U && (w0 & (1U << 17U)) != 0U && result.gds_buffer_index >= 0) {
      // R287: GDS ops. Address = M0.base (M0[31:16]) + {offset1,offset0} (+ vaddr for indexed ops),
      // dword-aligned, wrapped to the 64 KB GDS. Wave64 runs as two simdgroups: each half does its own
      // atomic for its active lanes, which keeps v_mbcnt_lo/hi(exec) prefixes disjoint and in range.
      const unsigned ds = (w0 >> 18U) & 255U;
      const std::string off = std::to_string(w0 & 65535U) + "U";
      const std::string vdst = "v[" + std::to_string(((w1 >> 24U) & 255U) & kMask) + "]";
      const std::string vadr = "v[" + std::to_string((w1 & 255U) & kMask) + "]";
      const std::string vd0 = "v[" + std::to_string(((w1 >> 8U) & 255U) & kMask) + "]";
      const std::string gbase = "((m0 >> 16U) & 0xFFFFU)";
      if (ds == 61U || ds == 62U || ds == 63U) {  // DS_CONSUME / DS_APPEND / DS_ORDERED_COUNT
        const char* fn = (ds == 61U) ? "atomic_fetch_sub_explicit" : "atomic_fetch_add_explicit";
        const std::string amt = (ds == 63U) ? ("simd_shuffle(" + vd0 + ", ushort(g_first))") : std::string("popcount(g_m)");
        body += ind + "{ const uint g_m = uint(static_cast<simd_vote::vote_t>(simd_ballot(exec_on))); uint g_old = 0U;\n";
        body += ind + "  if (g_m != 0U) { const uint g_first = ctz(g_m); const uint g_amt = " + amt + ";\n";
        body += ind + "    const uint g_a = ((" + gbase + " + " + off + ") & 0xFFFCU) >> 2U;\n";
        body += ind + "    if (lane_id == g_first) g_old = " + fn + "(&g_gds[g_a], g_amt, memory_order_relaxed);\n";
        body += ind + "    g_old = simd_shuffle(g_old, ushort(g_first)); }\n";
        body += ind + "  if (exec_on) " + vdst + " = g_old; }\n";
        continue;
      }
      if (ds >= 24U && ds <= 29U) {  // DS_GWS_*: cross-wave semaphores/barriers are not modelled (no-op).
        body += ind + "/* r287: ds_gws op " + std::to_string(ds) + " no-op */\n";
        continue;
      }
      const bool rtn = (ds >= 0x20U && ds <= 0x22U);
      const unsigned bop = rtn ? ds - 0x20U : ds;
      if (bop == 0x00U || bop == 0x01U || bop == 0x0DU || ds == 0x36U || ds == 0x2DU) {
        const std::string ga = "(((" + gbase + " + " + vadr + " + " + off + ") & 0xFFFCU) >> 2U)";
        if (ds == 0x36U) {  // DS_READ_B32
          body += ind + "if (exec_on) " + vdst + " = atomic_load_explicit(&g_gds[" + ga + "], memory_order_relaxed);\n";
        } else if (ds == 0x0DU) {  // DS_WRITE_B32
          body += ind + "if (exec_on) atomic_store_explicit(&g_gds[" + ga + "], " + vd0 + ", memory_order_relaxed);\n";
        } else {
          const char* fn = (ds == 0x2DU) ? "atomic_exchange_explicit" : (bop == 0x01U ? "atomic_fetch_sub_explicit" : "atomic_fetch_add_explicit");
          body += ind + "if (exec_on) { const uint g_o = " + fn + "(&g_gds[" + ga + "], " + vd0 + ", memory_order_relaxed);" +
                  ((rtn || ds == 0x2DU) ? (" " + vdst + " = g_o;") : std::string(" (void)g_o;")) + " }\n";
        }
        continue;
      }
      note_unhandled(10U, ds);
      continue;
    }
    if (enc6 == 0x36U) {  // DS (unhandled stage or GDS=1)
      note_unhandled(10U, (w0 >> 18U) & 0xFFU);
      continue;
    }
    if (enc6 == 0x38U) {  // MUBUF
      const std::uint32_t mop = (w0 >> 18U) & 0x7FU;
      const std::uint32_t vaddr = (w1 & 0xFFU) & kMask;
      const std::uint32_t vdata = ((w1 >> 8U) & 0xFFU) & kMask;
      const std::uint8_t srsrc = static_cast<std::uint8_t>(((w1 >> 16U) & 0x1FU) * 4U);
      const std::uint16_t soffset = static_cast<std::uint16_t>((w1 >> 24U) & 0xFFU);
      const std::uint32_t imm_off = w0 & 0xFFFU;
      const bool offen = ((w0 >> 12U) & 1U) != 0U;
      const bool idxen = ((w0 >> 13U) & 1U) != 0U;
      const std::string soff_expr = (soffset == 125U || soffset == 128U) ? "" : (" + " + u32(soffset, false, 0));
      std::string byte_expr = std::to_string(imm_off) + "U" + soff_expr;
      if (idxen && offen) {
        byte_expr = "(v[" + std::to_string(vaddr) + "] * ((s[" + std::to_string((srsrc + 1U) & kSMask) +
                    "] >> 16U) & 0x3FFFU) + v[" + std::to_string((vaddr + 1U) & kMask) + "] + " + byte_expr + ")";
      } else if (idxen) {
        byte_expr = "(v[" + std::to_string(vaddr) + "] * ((s[" + std::to_string((srsrc + 1U) & kSMask) +
                    "] >> 16U) & 0x3FFFU) + " + byte_expr + ")";
      } else if (offen) {
        byte_expr = "(v[" + std::to_string(vaddr) + "] + " + byte_expr + ")";
      }
      const std::string idx_expr = "(" + byte_expr + " >> 2U)";
      const bool is_store = (mop >= 4U && mop <= 7U) || (mop >= 24U && mop <= 31U);
      const bool is_atomic32 = (mop >= 48U && mop <= 64U);
      const bool is_atomic64 = (mop >= 80U && mop <= 95U);
      const bool glc = ((w0 >> 14U) & 1U) != 0U;
      const int bslot = (op.bound_slot >= 0) ? static_cast<int>(op.bound_slot) : kGuestBufferSlots;
      const std::string bname = (bslot == kGuestBufferSlots) ? std::string("g_uav0") : ("g_buf" + std::to_string(bslot));
      const std::string dw_slot = std::to_string(bslot);
      const std::uint32_t cnt =
          (mop == 1U || mop == 5U || mop == 13U || mop == 29U) ? 2U :
          (mop == 2U || mop == 6U || mop == 15U || mop == 31U) ? 3U :
          (mop == 3U || mop == 7U || mop == 14U || mop == 30U) ? 4U : 1U;
      if (op.bound_slot == -2) {
        if (!is_store && (!(is_atomic32 || is_atomic64) || glc)) {
          const unsigned width = is_atomic64 ? 2U : cnt;
          for (unsigned k = 0; k < width && vdata + k < kVN; ++k)
            body += v_guard + "v[" + std::to_string(vdata + k) + "] = 0U;\n";
        }
        continue;
      }
      // R288 (default OFF, PS5_MUBUF_RANGE=1): RDNA2 ISA 30-Nov-2020 sec. 8.1 Table 35 range check on stores, using the
      // runtime V# in s[srsrc..srsrc+3]: for idxen with stride != 0 and OOB_SELECT 0/1, a store with index >= num_records
      // is dropped. Skipped when stride == 0, OOB_SELECT 2/3, or num_records == 0 (treated as unknown).
      // Mode 2 (PS5_MUBUF_RANGE=2) limits the guard to shaders outside the game's 0x7000000000+ shader heap (system/module shaders).
      static const int r288_range_mode = [] { const char* e = std::getenv("PS5_MUBUF_RANGE"); return (e != nullptr && (e[0] == '1' || e[0] == '2')) ? (e[0] - '0') : 0; }();
      const bool r288_range = r288_range_mode == 1 || (r288_range_mode == 2 && shader_addr < 0x7000000000ULL);
      std::string r288_guard;
      if (is_store && idxen && r288_range) {
        const std::string sr1 = "s[" + std::to_string((srsrc + 1U) & kSMask) + "]";
        const std::string sr2 = "s[" + std::to_string((srsrc + 2U) & kSMask) + "]";
        const std::string sr3 = "s[" + std::to_string((srsrc + 3U) & kSMask) + "]";
        r288_guard = "(((" + sr1 + " >> 16U) & 0x3FFFU) == 0U || ((" + sr3 + " >> 28U) & 3U) >= 2U || " + sr2 +
                     " == 0U || v[" + std::to_string(vaddr) + "] < " + sr2 + ") && ";
      }
      std::string r333_vsharp_decl;
      std::string r333_oob_fn = "false";
      if (!is_store && !is_atomic64 && r333_load_range) {
        const std::string sr1 = "s[" + std::to_string((srsrc + 1U) & kSMask) + "]";
        const std::string sr2 = "s[" + std::to_string((srsrc + 2U) & kSMask) + "]";
        const std::string sr3 = "s[" + std::to_string((srsrc + 3U) & kSMask) + "]";
        const std::string idx_only_e = idxen ? ("v[" + std::to_string(vaddr) + "]") : std::string("0U");
        const std::string sgpr_off_e = (soffset == 125U || soffset == 128U) ? std::string("0U") : u32(soffset, false, 0);
        const std::string voff_e = (idxen && offen)
            ? ("(v[" + std::to_string((vaddr + 1U) & kMask) + "] + " + std::to_string(imm_off) + "U)")
            : ((!idxen && offen)
                   ? ("(v[" + std::to_string(vaddr) + "] + " + std::to_string(imm_off) + "U)")
                   : (std::to_string(imm_off) + "U"));
        r333_vsharp_decl =
            ind + "  const uint mb_str = (" + sr1 + " >> 16U) & 0x3FFFU;\n" +
            ind + "  const bool mb_swz_en = ((" + sr1 + " >> 31U) & 1U) != 0U;\n" +
            ind + "  const uint mb_nrec = " + sr2 + ";\n" +
            ind + "  const uint mb_oob_sel = (" + sr3 + " >> 28U) & 3U;\n" +
            ind + "  const uint mb_idx = " + idx_only_e + ";\n" +
            ind + "  const uint mb_sgpr_off = " + sgpr_off_e + ";\n" +
            ind + "  const uint mb_voff = " + voff_e + ";\n" +
            ind + "  const uint mb_off = mb_voff + mb_sgpr_off;\n" +
            ind + "  const uint mb_eff_nrec = (mb_nrec > mb_sgpr_off) ? (mb_nrec - mb_sgpr_off) : 0U;\n";
      }
      if (is_store) {
        body += v_guard + "{ uint mb_dw = " + idx_expr + ";\n";
        for (std::uint32_t k = 0; k < cnt && (vdata + k) < kVN; ++k) {
          const std::string ks = std::to_string(k) + "U";
          if (stores334) {
            body += ind + "  if (" + r288_guard + "(mb_dw + " + ks + ") < g_buf_dw[" + dw_slot + "]) { "
                    "uint di = mb_dw + " + ks + "; " + bname + "[di] = v[" + std::to_string((vdata+k)&kMask) +
                    "]; uint lo=g_buf_dw[32+" + dw_slot + "]; if (di>=lo && di<g_buf_dw[60+" + dw_slot +
                    "]) { uint rel=g_buf_dw[88+" + dw_slot + "]+4U*(di-lo); "
                    "atomic_fetch_min_explicit((device atomic_uint*)(g_buf_dw+116),rel,memory_order_relaxed); "
                    "atomic_fetch_max_explicit((device atomic_uint*)(g_buf_dw+117),rel+3U,memory_order_relaxed); } }\n";
          } else {
          body += ind + "  if (" + r288_guard + "(mb_dw + " + ks + ") < g_buf_dw[" + dw_slot + "]) " + bname + "[mb_dw + " + ks + "] = v[" +
                  std::to_string((vdata + k) & kMask) + "];\n";
          }
        }
        body += ind + "}\n";
      } else if (is_atomic32) {
        if (mubuf_atomics_on) {
        // gemini 31g/31h: RDNA2 MUBUF 32-bit buffer atomics (gated under PS5_MUBUF_ATOMICS=1).
        const std::string dat = "v[" + std::to_string(vdata) + "]";
        const std::string dat1 = "v[" + std::to_string((vdata + 1U) & kMask) + "]";
        body += v_guard + "{ uint mb_dw = " + idx_expr + "; uint at_old = 0U;\n";
        if (r333_load_range) {
          body += r333_vsharp_decl;
          body += ind + "  const bool mb_at_oob = (mb_oob_sel == 2U) ? (mb_nrec == 0U) : ((mb_nrec != 0U) && ((mb_oob_sel == 0U) ? ((mb_idx >= mb_nrec) || (mb_str != 0U && mb_off >= mb_str)) : ((mb_oob_sel == 1U) ? ((mb_str != 0U) ? (mb_idx >= mb_nrec) : (mb_off >= mb_nrec)) : ((mb_swz_en && mb_str != 0U) ? ((mb_idx >= mb_nrec) || ((ulong(mb_off) + 4UL) > ulong(mb_str))) : ((ulong(mb_voff) + 4UL) > ulong(mb_eff_nrec))))));\n";
          body += ind + "  if (!mb_at_oob && mb_dw < g_buf_dw[" + dw_slot + "]) { device atomic_uint* ap = (device atomic_uint*)&" + bname + "[mb_dw];\n";
        } else {
          body += ind + "  if (mb_dw < g_buf_dw[" + dw_slot + "]) { device atomic_uint* ap = (device atomic_uint*)&" + bname + "[mb_dw];\n";
        }
        switch (mop) {
          case 48U: body += ind + "    at_old = atomic_exchange_explicit(ap, " + dat + ", memory_order_relaxed);\n"; break;
          case 49U:
          case 62U:
            body += ind + "    { uint at_exp = " + dat1 + "; at_old = at_exp; for (uint at_i = 0U; at_i < 64U; ++at_i) { if (atomic_compare_exchange_weak_explicit(ap, &at_old, " + dat + ", memory_order_relaxed, memory_order_relaxed) || at_old != at_exp) break; } }\n";
            break;
          case 50U: body += ind + "    at_old = atomic_fetch_add_explicit(ap, " + dat + ", memory_order_relaxed);\n"; break;
          case 51U: body += ind + "    at_old = atomic_fetch_sub_explicit(ap, " + dat + ", memory_order_relaxed);\n"; break;
          case 53U: body += ind + "    at_old = as_type<uint>(atomic_fetch_min_explicit((device atomic_int*)ap, as_type<int>(" + dat + "), memory_order_relaxed));\n"; break;
          case 54U: body += ind + "    at_old = atomic_fetch_min_explicit(ap, " + dat + ", memory_order_relaxed);\n"; break;
          case 55U: body += ind + "    at_old = as_type<uint>(atomic_fetch_max_explicit((device atomic_int*)ap, as_type<int>(" + dat + "), memory_order_relaxed));\n"; break;
          case 56U: body += ind + "    at_old = atomic_fetch_max_explicit(ap, " + dat + ", memory_order_relaxed);\n"; break;
          case 57U: body += ind + "    at_old = atomic_fetch_and_explicit(ap, " + dat + ", memory_order_relaxed);\n"; break;
          case 58U: body += ind + "    at_old = atomic_fetch_or_explicit(ap, " + dat + ", memory_order_relaxed);\n"; break;
          case 59U: body += ind + "    at_old = atomic_fetch_xor_explicit(ap, " + dat + ", memory_order_relaxed);\n"; break;
          default: {
            std::string nv;
            if (mop == 52U) nv = "(at_old >= " + dat + ") ? (at_old - " + dat + ") : 0U";
            else if (mop == 60U) nv = "(at_old >= " + dat + ") ? 0U : (at_old + 1U)";
            else if (mop == 61U) nv = "((at_old == 0U) || (at_old > " + dat + ")) ? " + dat + " : (at_old - 1U)";
            else if (mop == 63U) nv = std::string("as_type<uint>(") + (nan_rules ? "g_fmin" : "fmin") + "(as_type<float>(at_old), as_type<float>(" + dat + ")))";
            else nv = std::string("as_type<uint>(") + (nan_rules ? "g_fmax" : "fmax") + "(as_type<float>(at_old), as_type<float>(" + dat + ")))";
            body += ind + "    at_old = atomic_load_explicit(ap, memory_order_relaxed);\n";
            body += ind + "    for (uint at_i = 0U; at_i < 64U; ++at_i) { uint at_new = " + nv + "; if (atomic_compare_exchange_weak_explicit(ap, &at_old, at_new, memory_order_relaxed, memory_order_relaxed)) break; }\n";
            break;
          }
        }
        body += ind + "  }\n";
        if (glc) body += ind + "  " + dat + " = at_old;\n";
        body += ind + "}\n";
        } else {
          note_unhandled(11U, mop);
        }
      } else if (is_atomic64) {
        // 64-bit MUBUF atomics: do not fall into the read branch.
        note_unhandled(11U, mop);
      } else if (op.bound_slot >= 0 && op.bound_slot < kGuestBufferSlots) {
        const std::string slot_s = std::to_string(static_cast<int>(op.bound_slot));
        body += v_guard + "{ uint mb_dw = " + idx_expr + ";\n";
        if (r333_load_range) {
          body += r333_vsharp_decl;
        }
        auto r333_inb_expr = [&](const std::string& coff, const std::string& csz) -> std::string {
          if (!r333_load_range) return "";
          return "(!((mb_oob_sel == 2U) ? (mb_nrec == 0U) : ((mb_nrec != 0U) && "
                 "((mb_oob_sel == 0U) ? ((mb_idx >= mb_nrec) || (mb_str != 0U && (mb_off + " + coff + ") >= mb_str)) : "
                 "((mb_oob_sel == 1U) ? ((mb_str != 0U) ? (mb_idx >= mb_nrec) : ((mb_off + " + coff + ") >= mb_nrec)) : "
                 "((mb_swz_en && mb_str != 0U) ? ((mb_idx >= mb_nrec) || ((ulong(mb_off) + " + coff + "UL + " + csz + "UL) > ulong(mb_str))) : "
                 "((ulong(mb_voff) + " + coff + "UL + " + csz + "UL) > ulong(mb_eff_nrec)))))))) && ";
        };
        if (mop <= 3U) {
          // PS5_BUF_FMT_STAGES bitmask: 1=VS, 2=PS, 4=CS. iter28: default 7 (all stages) after clean
          // runF7 (240 s) + val400 (400 s, 1519 flips, 0 errors); the iter27 "freeze at 853" was the
          // post-intro load plateau, not a hang. PS5_BUF_FMT_STAGES=1 restores VS-only; PS5_NO_BUF_FMT=1 disables all.
          static const unsigned kBufFmtStages = [] { const char* e = std::getenv("PS5_BUF_FMT_STAGES"); return e ? static_cast<unsigned>(std::strtoul(e, nullptr, 0)) : 7U; }();
          const unsigned stage_bit = stage == ShaderStage::Compute ? 4U : (stage == ShaderStage::Fragment ? 2U : 1U);
          const bool kNoBufFmt = std::getenv("PS5_NO_BUF_FMT") != nullptr || (kBufFmtStages & stage_bit) == 0U;
          body += ind + "  uint mb_raw[4] = {0U, 0U, 0U, 0U};\n";
          const std::string fmt_s = "((s[" + std::to_string((srsrc + 3U) & kSMask) + "] >> 12U) & 0x7FU)";
          const std::string fmt_inb = r333_inb_expr("0", std::to_string(cnt * 4U));
          if (!kNoBufFmt) {
            body += ind + "  if (" + fmt_inb + "mb_fmt_ok(" + fmt_s + ")) { uint4 mb_c = mb_fetch_fmt(g_buf" + slot_s + ", g_buf_dw[" + slot_s +
                    "], " + byte_expr + ", " + fmt_s + "); mb_raw[0] = mb_c.x; mb_raw[1] = mb_c.y; mb_raw[2] = mb_c.z; mb_raw[3] = mb_c.w; } else " +
                    (r333_load_range ? ("if (" + fmt_inb + "true) ") : std::string()) + "{\n";
          }
          for (std::uint32_t k = 0; k < cnt; ++k) {
            const std::string ks = std::to_string(k) + "U";
            body += ind + "  mb_raw[" + ks + "] = (" + (kNoBufFmt ? fmt_inb : std::string()) + "(mb_dw + " + ks +
                    ") < g_buf_dw[" + slot_s + "]) ? g_buf" + slot_s + "[mb_dw + " + ks + "] : 0U;\n";
          }
          if (!kNoBufFmt) body += ind + "  }\n";
          body += ind + "  uint mb_swz = s[" + std::to_string((srsrc + 3U) & kSMask) + "] & 0xFFFU;\n";
          const std::string mb_one_expr = kNoBufFmt ? std::string("0x3F800000U") : ("(mb_fmt_is_int(" + fmt_s + ") ? 1U : 0x3F800000U)");
          body += ind + "  uint mb_one = " + mb_one_expr + ";\n";
          for (std::uint32_t k = 0; k < cnt && (vdata + k) < kVN; ++k) {
            const std::string ks = std::to_string(k) + "U";
            const std::string sh = std::to_string(k * 3U) + "U";
            body += ind + "  { uint mb_sel = (mb_swz >> " + sh + ") & 7U;\n" +
                    ind + "    v[" + std::to_string((vdata + k) & kMask) + "] = (mb_swz == 0U) ? mb_raw[" + ks +
                    "] : ((mb_sel == 0U) ? 0U : ((mb_sel == 1U) ? mb_one : ((mb_sel >= 4U) ? mb_raw[mb_sel - 4U] : 0U))); }\n";
          }
        } else {
          for (std::uint32_t k = 0; k < cnt && (vdata + k) < kVN; ++k) {
            const std::string ks = std::to_string(k) + "U";
            const std::string c_inb = r333_inb_expr(std::to_string(k * 4U), "4");
            body += ind + "  v[" + std::to_string((vdata + k) & kMask) + "] = (" + c_inb + "(mb_dw + " + ks +
                    ") < g_buf_dw[" + slot_s + "]) ? g_buf" + slot_s + "[mb_dw + " + ks + "] : 0U;\n";
          }
        }
        body += ind + "}\n";
      }
      continue;
    }
    if (enc6 == 0x3CU) {  // MIMG
      const std::uint32_t mop = decode_mimg_op(w0);
      const std::uint32_t dmask = (w0 >> 8U) & 0xFU;
      const std::uint32_t vaddr = (w1 & 0xFFU) & kMask;
      const std::uint32_t vdata = ((w1 >> 8U) & 0xFFU) & kMask;
      const bool d16 = ((w1 >> 31U) & 1U) != 0U;
      const bool is_get_resinfo = mimg_get_resinfo_on && (mop == 0x0EU);
      const bool is_sample_c_lz = mimg_sample_c_lz_on && (mop == 0x2FU);
      // gemini r275: count MIMG mistranslated variants (B/C/D/CL/O, gathers, GET_RESINFO, GET_LOD, MSAA_LOAD, BVH).
      if (!is_get_resinfo && !is_sample_c_lz &&
          (mop == 0x0EU || mop == 0x60U || mop == 0x80U || mop == 0xE6U || mop == 0xE7U ||
           (mop >= 0x40U && mop <= 0x5FU) || mop == 0x61U ||
           (mop >= 0xA2U && mop <= 0xBBU) ||
           (mop >= 0x20U && mop <= 0x3FU && mop != 0x20U && mop != 0x24U && mop != 0x27U))) {
        note_unhandled(19U, mop);
      }
      const bool is_store = (mop >= 8U && mop <= 11U);
      const bool is_atomic = is_mimg_atomic_op(mop);
      if (mimg_d16_log && d16) {
        const char* st_s = (stage == ShaderStage::Compute) ? "CS" :
                           (stage == ShaderStage::Fragment) ? "PS" :
                           (is_mesh ? "MS" : "VS");
        const std::uint32_t n_act = (!is_store && !is_atomic && ((mop >= 0x40U && mop <= 0x5FU) || (mop >= 0xC0U && mop <= 0xDFU)))
            ? 4U : static_cast<std::uint32_t>(__builtin_popcount(dmask));
        std::fprintf(stderr, "[r335-d16] stage=%s sh=%#llx op=%#x n=%u dmask=%#x vdata=%u dw_pc=%u\n",
                     st_s, static_cast<unsigned long long>(shader_addr), mop, n_act, dmask, vdata,
                     static_cast<unsigned>(op.word_offset));
      }
      const bool glc = ((w0 >> 13U) & 1U) != 0U;
      const std::uint32_t addr_u = vaddr;
      const std::uint32_t addr_v = op.is_nsa ? (op.w2 & 0xFFU) & kMask : ((vaddr + 1U) & kMask);
      const std::uint32_t addr_w = op.is_nsa ? ((op.w2 >> 8U) & 0xFFU) & kMask : ((vaddr + 2U) & kMask);
      if (is_store) {
        std::array<std::string, 4> ch_expr = {"0.0f", "0.0f", "0.0f", img_store_zero_fill_on ? "0.0f" : "1.0f"};
        std::uint32_t cur = 0U;
        for (int c = 0; c < 4; ++c) {
          if ((dmask & (1U << c)) != 0U) {
            if (mimg_d16_on && d16) {
              const std::string vr = "v[" + std::to_string((vdata + (cur >> 1U)) & kMask) + "]";
              const std::string sh = ((cur & 1U) != 0U) ? " >> 16U" : "";
              ch_expr[c] = "float(as_type<half>(ushort((" + vr + sh + ") & 0xFFFFU)))";
            } else {
              ch_expr[c] = "as_type<float>(v[" + std::to_string((vdata + cur) & kMask) + "])";
            }
            ++cur;
          }
        }
        const int islot = op.bound_slot > 0 ? static_cast<int>(op.bound_slot) : 0;
        const auto& ib = (islot > 0) ? result.img_extra[islot - 1] : result.img0;
        const bool img_is_3d = ib.is_3d;
        const bool img_is_2d_array = !img_is_3d && ib.is_2d_array;
        const bool img_is_atomic = ib.is_atomic;
        const std::string gi = "g_img" + std::to_string(islot);
        const std::string swz_reg = islot > 0 ? "0U" : "s_regs[18]";  // T# swizzle only tracked for img0
        const std::string wr_val = img_is_atomic ? "as_type<uint4>(img_out)" : "img_out";
        body += v_guard + "{\n" + ind +
                (img_is_3d
                    ? ("  uint3 coord = uint3(v[" + std::to_string(addr_u) + "], v[" + std::to_string(addr_v) + "], v[" + std::to_string(addr_w) + "]);\n" +
                       ind + "  if (coord.x < " + gi + ".get_width() && coord.y < " + gi + ".get_height() && coord.z < " + gi + ".get_depth()) {\n")
                    : (img_is_2d_array
                           ? ("  uint2 coord = uint2(v[" + std::to_string(addr_u) + "], v[" + std::to_string(addr_v) + "]);\n" +
                              ind + "  uint slice = v[" + std::to_string(addr_w) + "];\n" +
                              ind + "  if (coord.x < " + gi + ".get_width() && coord.y < " + gi + ".get_height() && slice < " + gi + ".get_array_size()) {\n")
                           : ("  uint2 coord = uint2(v[" + std::to_string(addr_u) + "], v[" + std::to_string(addr_v) + "]);\n" +
                              ind + "  if (coord.x < " + gi + ".get_width() && coord.y < " + gi + ".get_height()) {\n"))) +
                ind + "    float4 img_out = float4(" + ch_expr[0] + ", " + ch_expr[1] + ", " +
                ch_expr[2] + ", " + ch_expr[3] + ");\n" +
                ind + "    if ((" + swz_reg + " & 0x100U) != 0U) {\n" +
                ind + "      float comps[4] = {img_out.x, img_out.y, img_out.z, img_out.w};\n" +
                ind + "      uint m = " + swz_reg + ";\n" +
                ind + "      img_out = float4(comps[m & 3U], comps[(m >> 2U) & 3U], comps[(m >> 4U) & 3U], comps[(m >> 6U) & 3U]);\n" +
                ind + "    }\n" +
                ((diag_bin_rgb_on && islot == 0)
                    ? (ind + "    if (img_out.w > 0.0f) { img_out = float4(0.5f * img_out.w, 0.5f * img_out.w, 0.5f * img_out.w, img_out.w); }\n")
                    : std::string()) +
                ind + "    " + gi + (img_is_2d_array ? (".write(" + wr_val + ", coord, slice);\n") : (".write(" + wr_val + ", coord);\n")) +
                ind + "  }\n" + ind + "}\n";
      } else if (is_atomic) {
        if (mimg_atomics_on) {
          // R323 (PS5_MIMG_ATOMICS + _ONLY): ISA-correct RDNA2 Table 100 MIMG 32-bit image atomics
          // (mop 15..31 excl. 19) using Metal 3.1 hardware texture atomics on R32Uint read_write views.
          const int islot = op.bound_slot > 0 ? static_cast<int>(op.bound_slot) : 0;
          const auto& ib = (islot > 0) ? result.img_extra[islot - 1] : result.img0;
          const bool img_is_3d = ib.is_3d;
          const bool img_is_2d_array = !img_is_3d && ib.is_2d_array;
          const std::string gi = "g_img" + std::to_string(islot);
          const std::string dat = "v[" + std::to_string(vdata) + "]";
          const std::string dat1 = "v[" + std::to_string((vdata + 1U) & kMask) + "]";
          const std::string args = img_is_2d_array ? "coord, slice" : "coord";
          auto emit_cas = [&](const std::string& next_expr) -> std::string {
            return ind + "    uint4 at_exp = " + gi + ".read(" + args + ");\n" +
                   ind + "    for (uint at_i = 0U; at_i < 64U; ++at_i) {\n" +
                   ind + "      uint at_nv = " + next_expr + ";\n" +
                   ind + "      if (" + gi + ".atomic_compare_exchange_weak(" + args + ", &at_exp, uint4(at_nv, 0U, 0U, 0U))) break;\n" +
                   ind + "    }\n" +
                   ind + "    at_old = at_exp.x;\n";
          };
          std::string at_body;
          switch (mop) {
            case 15U:  // IMAGE_ATOMIC_SWAP
              at_body = ind + "    at_old = " + gi + ".atomic_exchange(" + args + ", " + dat + ").x;\n";
              break;
            case 16U:  // IMAGE_ATOMIC_CMPSWAP: src=v[vdata], cmp=v[vdata+1]
              at_body = ind + "    uint4 at_exp = uint4(" + dat1 + ", 0U, 0U, 0U);\n" +
                        ind + "    for (uint at_i = 0U; at_i < 64U; ++at_i) {\n" +
                        ind + "      if (" + gi + ".atomic_compare_exchange_weak(" + args + ", &at_exp, uint4(" + dat + ", 0U, 0U, 0U)) || at_exp.x != " + dat1 + ") break;\n" +
                        ind + "    }\n" +
                        ind + "    at_old = at_exp.x;\n";
              break;
            case 17U:  // IMAGE_ATOMIC_ADD
              at_body = ind + "    at_old = " + gi + ".atomic_fetch_add(" + args + ", " + dat + ").x;\n";
              break;
            case 18U:  // IMAGE_ATOMIC_SUB
              at_body = ind + "    at_old = " + gi + ".atomic_fetch_add(" + args + ", (0U - " + dat + ")).x;\n";
              break;
            case 20U:  // IMAGE_ATOMIC_SMIN
              at_body = emit_cas("as_type<uint>(min(as_type<int>(at_exp.x), as_type<int>(" + dat + ")))");
              break;
            case 21U:  // IMAGE_ATOMIC_UMIN
              at_body = ind + "    at_old = " + gi + ".atomic_fetch_min(" + args + ", " + dat + ").x;\n";
              break;
            case 22U:  // IMAGE_ATOMIC_SMAX
              at_body = emit_cas("as_type<uint>(max(as_type<int>(at_exp.x), as_type<int>(" + dat + ")))");
              break;
            case 23U:  // IMAGE_ATOMIC_UMAX
              at_body = ind + "    at_old = " + gi + ".atomic_fetch_max(" + args + ", " + dat + ").x;\n";
              break;
            case 24U:  // IMAGE_ATOMIC_AND
              at_body = ind + "    at_old = " + gi + ".atomic_fetch_and(" + args + ", " + dat + ").x;\n";
              break;
            case 25U:  // IMAGE_ATOMIC_OR
              at_body = ind + "    at_old = " + gi + ".atomic_fetch_or(" + args + ", " + dat + ").x;\n";
              break;
            case 26U:  // IMAGE_ATOMIC_XOR
              at_body = ind + "    at_old = " + gi + ".atomic_fetch_xor(" + args + ", " + dat + ").x;\n";
              break;
            case 27U:  // IMAGE_ATOMIC_INC: (tmp >= DATA) ? 0 : tmp + 1
              at_body = emit_cas("(at_exp.x >= " + dat + ") ? 0U : (at_exp.x + 1U)");
              break;
            case 28U:  // IMAGE_ATOMIC_DEC: (tmp == 0 || tmp > DATA) ? DATA : tmp - 1
              at_body = emit_cas("(at_exp.x == 0U || at_exp.x > " + dat + ") ? " + dat + " : (at_exp.x - 1U)");
              break;
            case 29U:  // IMAGE_ATOMIC_FCMPSWAP: src=v[vdata], cmp=v[vdata+1]
              at_body = ind + "    uint4 at_exp = " + gi + ".read(" + args + ");\n" +
                        ind + "    for (uint at_i = 0U; at_i < 64U; ++at_i) {\n" +
                        ind + "      if (as_type<float>(at_exp.x) != as_type<float>(" + dat1 + ")) break;\n" +
                        ind + "      if (" + gi + ".atomic_compare_exchange_weak(" + args + ", &at_exp, uint4(" + dat + ", 0U, 0U, 0U))) break;\n" +
                        ind + "    }\n" +
                        ind + "    at_old = at_exp.x;\n";
              break;
            case 30U:  // IMAGE_ATOMIC_FMIN
              at_body = emit_cas("as_type<uint>(fmin(as_type<float>(at_exp.x), as_type<float>(" + dat + ")))");
              break;
            default:   // 31U: IMAGE_ATOMIC_FMAX
              at_body = emit_cas("as_type<uint>(fmax(as_type<float>(at_exp.x), as_type<float>(" + dat + ")))");
              break;
          }
          body += v_guard + "{\n" + ind +
                  (img_is_3d
                      ? ("  uint3 coord = uint3(v[" + std::to_string(addr_u) + "], v[" + std::to_string(addr_v) + "], v[" + std::to_string(addr_w) + "]);\n" +
                         ind + "  uint at_old = 0U;\n" +
                         ind + "  if (coord.x < " + gi + ".get_width() && coord.y < " + gi + ".get_height() && coord.z < " + gi + ".get_depth()) {\n")
                      : (img_is_2d_array
                             ? ("  uint2 coord = uint2(v[" + std::to_string(addr_u) + "], v[" + std::to_string(addr_v) + "]);\n" +
                                ind + "  uint slice = v[" + std::to_string(addr_w) + "];\n" +
                                ind + "  uint at_old = 0U;\n" +
                                ind + "  if (coord.x < " + gi + ".get_width() && coord.y < " + gi + ".get_height() && slice < " + gi + ".get_array_size()) {\n")
                             : ("  uint2 coord = uint2(v[" + std::to_string(addr_u) + "], v[" + std::to_string(addr_v) + "]);\n" +
                                ind + "  uint at_old = 0U;\n" +
                                ind + "  if (coord.x < " + gi + ".get_width() && coord.y < " + gi + ".get_height()) {\n"))) +
                  at_body +
                  ind + "  }\n";
          if (glc) body += ind + "  " + dat + " = at_old;\n";
          body += ind + "}\n";
        } else {
          note_unhandled(12U, mop);
        }
      } else if (op.bound_slot >= 0 || op.is_bindless_mimg) {
        const int slot = static_cast<int>(op.bound_slot);
        const std::uint8_t srsrc = static_cast<std::uint8_t>(((w1 >> 16U) & 0x1FU) * 4U);
        const bool use_bindless = op.is_bindless_mimg ||
            (result.has_bindless_tex && srsrc <= 104U && sgpr_ever_bindless[srsrc >> 2U]);
        const std::uint32_t mimg_dim = (w0 >> 3U) & 0x7U;
        const bool slot_is_3d = (slot >= 0 && slot < kGuestTextureSlots && result.textures[slot].is_3d);
        const bool slot_is_2d_array = !slot_is_3d && (slot >= 0 && slot < kGuestTextureSlots && result.textures[slot].is_2d_array);
        if (is_get_resinfo) {
          // R311 (default OFF, PS5_MIMG_GET_RESINFO=1): IMAGE_GET_RESINFO returns uint4(w, h, depth/arr, mips) at mip=v[vaddr].
          auto emit_resinfo_stmt = [&](const std::string& tex_expr, bool is3d_t, bool is_arr_t) -> std::string {
            const std::string h_expr = (mimg_dim == 0U) ? "0U" : (tex_expr + ".get_height(ri_mip)");
            const std::string z_expr = is3d_t ? (tex_expr + ".get_depth(ri_mip)")
                                              : (is_arr_t ? (tex_expr + ".get_array_size()") : "0U");
            return "{ uint ri_mips = " + tex_expr + ".get_num_mip_levels(); ri = (ri_mip < ri_mips) ? uint4(" +
                   tex_expr + ".get_width(ri_mip), " + h_expr + ", " + z_expr + ", ri_mips) : uint4(0U, 0U, 0U, ri_mips); }";
          };
          auto emit_bindless_resinfo = [&]() -> std::string {
            if (mimg_dim == 3U) return emit_resinfo_stmt("g_bindless_tex[bi].texcube", false, false);
            if (mimg_dim == 2U) return emit_resinfo_stmt("g_bindless_tex[bi].tex3d", true, false);
            if (mimg_dim == 5U) return emit_resinfo_stmt("g_bindless_tex[bi].tex2d_arr", false, true);
            return emit_resinfo_stmt("g_bindless_tex[bi].tex2d", false, false);
          };
          body += v_guard + "{\n" +
                  ind + "  uint ri_mip = v[" + std::to_string(vaddr) + "];\n" +
                  ind + "  uint4 ri = uint4(0U);\n";
          if (use_bindless) {
            body += ind + "  uint bi = btex_idx[" + std::to_string(srsrc >> 2U) + "U];\n" +
                    ind + "  if (bi < g_bindless_cnt) " + emit_bindless_resinfo();
            if (slot >= 0) {
              body += " else " + emit_resinfo_stmt("g_tex" + std::to_string(slot), slot_is_3d, slot_is_2d_array) + "\n";
            } else {
              body += "\n";
            }
          } else {
            body += ind + "  " + emit_resinfo_stmt("g_tex" + std::to_string(slot), slot_is_3d, slot_is_2d_array) + "\n";
          }
          std::uint32_t cur = vdata;
          static constexpr const char* kCh[4] = {"x", "y", "z", "w"};
          for (int c = 0; c < 4; ++c) {
            if ((dmask & (1U << c)) != 0U) {
              body += ind + "  v[" + std::to_string(cur & kMask) + "] = ri." + kCh[c] + ";\n";
              ++cur;
            }
          }
          body += ind + "}\n";
          continue;
        }
        const bool is_load = (mop <= 7U || mop == 0x42U || mop == 0x43U ||
                              mop == 0x4AU || mop == 0x4BU || mop == 0x80U);
        const bool is_gather = !is_load && ((mop >= 0x40U && mop <= 0x5FU) || (mop >= 0xC0U && mop <= 0xDFU));
        std::uint32_t skip = 0U;
        if (!is_load) {
          if ((mop & 0x10U) != 0U) ++skip;
          if (((mop & 0x07U) == 5U) || ((mop & 0x07U) == 6U)) ++skip;
          if ((mop & 0x08U) != 0U) ++skip;
        }
        const bool has_lod = !is_load && !is_gather &&
                             (mop == 0x24U || mop == 0x25U || mop == 0x2CU || mop == 0x2DU ||
                              mop == 0x34U || mop == 0x35U || mop == 0x3CU || mop == 0x3DU);
        const std::uint32_t coord_cnt = (mimg_dim == 0U) ? 1U : ((mimg_dim == 2U || mimg_dim == 3U || mimg_dim == 5U) ? 3U : 2U);
        auto nsa_addr = [&](std::uint32_t idx) -> std::uint32_t {
          if (!op.is_nsa) return (vaddr + idx) & kMask;
          if (idx == 0U) return (w1 & 0xFFU) & kMask;
          if (idx <= 4U) return ((op.w2 >> ((idx - 1U) * 8U)) & 0xFFU) & kMask;
          return (vaddr + idx) & kMask;
        };
        const std::uint32_t cu = nsa_addr(skip);
        const std::uint32_t cv = nsa_addr(skip + 1U);
        const std::uint32_t cw = nsa_addr(skip + 2U);
        const std::uint32_t clod = nsa_addr(skip + coord_cnt);

        auto emit_sample_rhs = [&](const std::string& tex_expr, bool force_2d = false) -> std::string {
          const bool is3d = !force_2d && slot_is_3d;
          const bool is2d_arr = !force_2d && !is3d && slot_is_2d_array;
          if (is3d) {
            if (is_load) {
              return tex_expr + ".read(uint3(v[" + std::to_string(cu) + "] % max(1U, " + tex_expr +
                     ".get_width()), v[" + std::to_string(cv) + "] % max(1U, " + tex_expr +
                     ".get_height()), v[" + std::to_string(cw) + "] % max(1U, " + tex_expr + ".get_depth())))";
            }
            const std::string c3 = "float3(as_type<float>(v[" + std::to_string(cu) +
                                   "]), as_type<float>(v[" + std::to_string(cv) +
                                   "]), as_type<float>(v[" + std::to_string(cw) + "]))";
            if (has_lod) {
              return tex_expr + ".sample(g_samp, " + c3 + ", level(as_type<float>(v[" + std::to_string(clod) + "])))";
            }
            if (stage == ShaderStage::Compute || stage == ShaderStage::Vertex || is_mesh || is_gather || is_sample_c_lz) {
              return tex_expr + ".sample(g_samp, " + c3 + ", level(0.0f))";
            }
            return tex_expr + ".sample(g_samp, " + c3 + ")";
          }
          if (is2d_arr) {
            if (is_load) {
              return tex_expr + ".read(uint2(v[" + std::to_string(cu) + "] % max(1U, " + tex_expr +
                     ".get_width()), v[" + std::to_string(cv) + "] % max(1U, " + tex_expr +
                     ".get_height())), v[" + std::to_string(cw) + "] % max(1U, " + tex_expr + ".get_array_size()))";
            }
            const std::string fu = "as_type<float>(v[" + std::to_string(cu) + "])";
            const std::string fv = "as_type<float>(v[" + std::to_string(cv) + "])";
            const std::string fw = "as_type<float>(v[" + std::to_string(cw) + "])";
            const std::string sl = "uint(max(0.0f, floor(" + fw + " + 0.5f))) % max(1U, " + tex_expr + ".get_array_size())";
            if (is_gather) {
              const char* comp = ((dmask & 8U) != 0U) ? "component::w" :
                                 ((dmask & 4U) != 0U) ? "component::z" :
                                 ((dmask & 2U) != 0U) ? "component::y" : "component::x";
              if (mimg_gather_o_on && mop == 0x57U) {
                const std::string ow = "v[" + std::to_string(nsa_addr(0U)) + "]";
                const std::string ox = "float(as_type<int>((" + ow + ") << 26U) >> 26)";
                const std::string oy = "float(as_type<int>(((" + ow + ") >> 8U) << 26U) >> 26)";
                return tex_expr + ".gather(g_samp, float2(" + fu + ", " + fv + ") + float2(" + ox +
                       " / float(max(1U, " + tex_expr + ".get_width())), " + oy + " / float(max(1U, " +
                       tex_expr + ".get_height()))), " + sl + ", int2(0), " + comp + ")";
              }
              return tex_expr + ".gather(g_samp, float2(" + fu + ", " + fv + "), " + sl + ", int2(0), " + comp + ")";
            }
            if (has_lod) {
              return tex_expr + ".sample(g_samp, float2(" + fu + ", " + fv + "), " + sl +
                     ", level(as_type<float>(v[" + std::to_string(clod) + "])))";
            }
            if (stage == ShaderStage::Compute || stage == ShaderStage::Vertex || is_mesh || is_sample_c_lz) {
              return tex_expr + ".sample(g_samp, float2(" + fu + ", " + fv + "), " + sl + ", level(0.0f))";
            }
            return tex_expr + ".sample(g_samp, float2(" + fu + ", " + fv + "), " + sl + ")";
          }
          if (is_load) {
            return tex_expr + ".read(uint2(v[" + std::to_string(cu) + "] % max(1U, " + tex_expr +
                   ".get_width()), v[" + std::to_string(cv) + "] % max(1U, " + tex_expr + ".get_height())))";
          }
          if (is_gather) {
            const char* comp = ((dmask & 8U) != 0U) ? "component::w" :
                               ((dmask & 4U) != 0U) ? "component::z" :
                               ((dmask & 2U) != 0U) ? "component::y" : "component::x";
            if (mimg_gather_o_on && mop == 0x57U) {  // R318: IMAGE_GATHER4_LZ_O packed signed 6-bit texel offset
              const std::string ow = "v[" + std::to_string(nsa_addr(0U)) + "]";
              const std::string ox = "float(as_type<int>((" + ow + ") << 26U) >> 26)";
              const std::string oy = "float(as_type<int>(((" + ow + ") >> 8U) << 26U) >> 26)";
              return tex_expr + ".gather(g_samp, float2(as_type<float>(v[" + std::to_string(cu) +
                     "]), as_type<float>(v[" + std::to_string(cv) + "])) + float2(" + ox + " / float(max(1U, " +
                     tex_expr + ".get_width())), " + oy + " / float(max(1U, " + tex_expr +
                     ".get_height()))), int2(0), " + comp + ")";
            }
            return tex_expr + ".gather(g_samp, float2(as_type<float>(v[" + std::to_string(cu) +
                   "]), as_type<float>(v[" + std::to_string(cv) + "])), int2(0), " + comp + ")";
          }
          if (has_lod) {
            return tex_expr + ".sample(g_samp, float2(as_type<float>(v[" + std::to_string(cu) +
                   "]), as_type<float>(v[" + std::to_string(cv) + "])), level(as_type<float>(v[" +
                   std::to_string(clod) + "])))";
          }
          if (stage == ShaderStage::Compute || stage == ShaderStage::Vertex || is_mesh || is_sample_c_lz) {
            return tex_expr + ".sample(g_samp, float2(as_type<float>(v[" + std::to_string(cu) +
                   "]), as_type<float>(v[" + std::to_string(cv) + "])), level(0.0f))";
          }
          return tex_expr + ".sample(g_samp, float2(as_type<float>(v[" + std::to_string(cu) +
                 "]), as_type<float>(v[" + std::to_string(cv) + "])))";
        };
        auto emit_bindless_rhs = [&]() -> std::string {
          const std::string fu = "as_type<float>(v[" + std::to_string(cu) + "])";
          const std::string fv = "as_type<float>(v[" + std::to_string(cv) + "])";
          const std::string fw = "as_type<float>(v[" + std::to_string(cw) + "])";
          const std::string lod_arg = has_lod
              ? (", level(as_type<float>(v[" + std::to_string(clod) + "]))")
              : ((stage == ShaderStage::Compute || stage == ShaderStage::Vertex || is_mesh || is_sample_c_lz) ? ", level(0.0f)" : "");
          if (mimg_dim == 3U && !is_load) {  // Cube
            const std::string te = "g_bindless_tex[bi].texcube";
            if (is_gather) {
              const char* comp = ((dmask & 8U) != 0U) ? "component::w" :
                                 ((dmask & 4U) != 0U) ? "component::z" :
                                 ((dmask & 2U) != 0U) ? "component::y" : "component::x";
              return te + ".gather(g_samp, float3(" + fu + ", " + fv + ", " + fw + "), " + comp + ")";
            }
            return te + ".sample(g_samp, float3(" + fu + ", " + fv + ", " + fw + ")" + lod_arg + ")";
          }
          if (mimg_dim == 2U) {  // 3D
            const std::string te = "g_bindless_tex[bi].tex3d";
            if (is_load) {
              return te + ".read(uint3(v[" + std::to_string(cu) + "] % max(1U, " + te +
                     ".get_width()), v[" + std::to_string(cv) + "] % max(1U, " + te +
                     ".get_height()), v[" + std::to_string(cw) + "] % max(1U, " + te + ".get_depth())))";
            }
            return te + ".sample(g_samp, float3(" + fu + ", " + fv + ", " + fw + ")" + lod_arg + ")";
          }
          if (mimg_dim == 5U) {  // 2D Array
            const std::string te = "g_bindless_tex[bi].tex2d_arr";
            if (is_load) {
              return te + ".read(uint2(v[" + std::to_string(cu) + "] % max(1U, " + te +
                     ".get_width()), v[" + std::to_string(cv) + "] % max(1U, " + te +
                     ".get_height())), v[" + std::to_string(cw) + "] % max(1U, " + te + ".get_array_size()))";
            }
            const std::string sl = "uint(max(0.0f, floor(" + fw + " + 0.5f))) % max(1U, " + te + ".get_array_size())";
            if (is_gather) {
              const char* comp = ((dmask & 8U) != 0U) ? "component::w" :
                                 ((dmask & 4U) != 0U) ? "component::z" :
                                 ((dmask & 2U) != 0U) ? "component::y" : "component::x";
              return te + ".gather(g_samp, float2(" + fu + ", " + fv + "), " + sl + ", int2(0), " + comp + ")";
            }
            return te + ".sample(g_samp, float2(" + fu + ", " + fv + "), " + sl + lod_arg + ")";
          }
          return emit_sample_rhs("g_bindless_tex[bi].tex2d", true);
        };

        body += v_guard + "{\n";
        if (cube334 && mimg_dim == 3U && !is_load && !is_gather && srsrc <= 104U && result.num_buffers) {
          // One sample per hashed PC/index bucket, bounded even on a divergent loop.
          body += ind + "  { uint ix = r334_idx[" + std::to_string(srsrc >> 2U) + "]; "
                  "if (ix != 0xffffffffU) { const uint site = " + std::to_string(op.word_offset) + "U; "
                  "uint key = (ix * 0x9e3779b9U) ^ (site * 0x85ebca6bU); "
                  "uint i = 128U + (((key ^ (key >> 16U)) & 255U) * 6U); "
                  "device atomic_uint* tag = (device atomic_uint*)(g_buf_dw+i); "
                  "uint seen = atomic_load_explicit(tag, memory_order_relaxed); "
                  "if (seen == 0U && atomic_exchange_explicit(tag, 1U, memory_order_relaxed)==0U) { "
                  "g_buf_dw[i+1]=site; g_buf_dw[i+2]=ix; g_buf_dw[i+3]=v[" + std::to_string(cw) +
                  "]; g_buf_dw[i+4]=v[" + std::to_string(cu) + "]; g_buf_dw[i+5]=v[" + std::to_string(cv) + "]; } } }\n";
        }
        if (use_bindless) {
          body += ind + "  uint bi = btex_idx[" + std::to_string(srsrc >> 2U) + "U];\n" +
                  ind + "  float4 smp = float4(0.0f);\n";
          if (r319_bindless_log_on) {
            body += ind + "  { const uint dsl9 = min(s_regs[20], 4095U); device atomic_uint* d9 = g_loopcap + 8192U + dsl9 * 512U; "
                          "if (bi < g_bindless_cnt) { atomic_fetch_add_explicit(&d9[508U], 1U, memory_order_relaxed); "
                          "atomic_fetch_max_explicit(&d9[510U], bi, memory_order_relaxed); "
                          "atomic_fetch_or_explicit(&d9[511U], 1U << min(bi >> 5U, 31U), memory_order_relaxed); "
                          "if (bi < 256U) atomic_fetch_or_explicit(&d9[500U + (bi >> 5U)], 1U << (bi & 31U), memory_order_relaxed); "
                          "} else if (bi != 0xFFFFFFFFU) { atomic_fetch_add_explicit(&d9[509U], 1U, memory_order_relaxed); } }\n";
          }
          body += ind + "  if (bi < g_bindless_cnt) { smp = " + emit_bindless_rhs() + "; }";
          if (slot >= 0) {
            body += " else { smp = " + emit_sample_rhs("g_tex" + std::to_string(slot)) + "; }\n";
          } else {
            body += "\n";
          }
        } else {
          body += ind + "  float4 smp = " + emit_sample_rhs("g_tex" + std::to_string(slot)) + ";\n";
        }
        if (diag_ui_alpha0 && slot == 7 && !use_bindless && !is_gather && !is_sample_c_lz)
          body += ind + "  smp.w = 0.0f;\n";
        if (is_sample_c_lz) {
          if (mimg_sample_c_lz_force_on) {
            // R313 (default OFF, PS5_MIMG_SAMPLE_C_LZ_FORCE=1): bypass shadow compare and return 1.0f.
            body += ind + "  smp = float4(1.0f, 1.0f, 1.0f, 1.0f);\n";
          } else {
            // R311 (default OFF, PS5_MIMG_SAMPLE_C_LZ=1): compare z_ref=v[nsa_addr(0)] vs sampled depth using S# word0[14:12].
            const std::uint32_t ssamp = ((w1 >> 21U) & 0x1FU) * 4U;
            const std::uint32_t czref = nsa_addr(0U);
            const std::string s0_expr = (ssamp < 108U) ? ("s[" + std::to_string(ssamp) + "]") : "0U";
            body += ind + "  { float sc_ref = as_type<float>(v[" + std::to_string(czref) + "]); float sc_d = smp.x;\n" +
                    ind + "    uint sc_fn = (" + s0_expr + " >> 12U) & 7U;\n" +
                    ind + "    bool sc_ok = (sc_fn == 1U) ? (sc_ref < sc_d) : (sc_fn == 2U) ? (sc_ref == sc_d) :\n" +
                    ind + "                 (sc_fn == 3U) ? (sc_ref <= sc_d) : (sc_fn == 4U) ? (sc_ref > sc_d) :\n" +
                    ind + "                 (sc_fn == 5U) ? (sc_ref != sc_d) : (sc_fn == 6U) ? (sc_ref >= sc_d) : (sc_fn == 7U);\n" +
                    ind + "    float sc_v = sc_ok ? 1.0f : 0.0f; smp = float4(sc_v, sc_v, sc_v, 1.0f); }\n";
          }
        }
        if (is_gather) {
          static constexpr const char* kCh[4] = {"x", "y", "z", "w"};
          if (mimg_d16_on && d16) {
            body += ind + "  v[" + std::to_string(vdata & kMask) +
                    "] = uint(as_type<ushort>(half(smp.x))) | (uint(as_type<ushort>(half(smp.y))) << 16U);\n";
            body += ind + "  v[" + std::to_string((vdata + 1U) & kMask) +
                    "] = uint(as_type<ushort>(half(smp.z))) | (uint(as_type<ushort>(half(smp.w))) << 16U);\n";
          } else {
            for (int c = 0; c < 4; ++c) {
              body += ind + "  v[" + std::to_string((vdata + static_cast<std::uint32_t>(c)) & kMask) +
                      "] = as_type<uint>(smp." + kCh[c] + ");\n";
            }
          }
          body += ind + "}\n";
          continue;
        }
        // R289 (default OFF, PS5_INT_VIEW_8BIT=1, read per compile): an 8-bit UINT guest T# (format 5/18/60) bound to a
        // unorm Metal view reads n/255 floats; hardware returns the integer n. The host sets s_regs[19] bit <slot> for such
        // CS texture slots; the load then returns uint(rint(saturate(c) * 255)) per channel. Compute image_load only.
        {
          const char* r289e = std::getenv("PS5_INT_VIEW_8BIT");
          if (r289e != nullptr && r289e[0] == '1' && stage == ShaderStage::Compute && is_load && slot >= 0 && slot < 19) {
            body += ind + "  if (((s_regs[19] >> " + std::to_string(slot) + "U) & 1U) != 0U) smp = as_type<float4>(uint4(rint(saturate(smp) * 255.0f)));\n";
          }
        }
        static constexpr const char* kCh[4] = {"x", "y", "z", "w"};
        if (mimg_d16_on && d16) {
          std::vector<int> chans;
          for (int c = 0; c < 4; ++c) {
            if ((dmask & (1U << c)) != 0U) chans.push_back(c);
          }
          for (std::size_t p = 0U; p < chans.size(); p += 2U) {
            const std::string lo = "uint(as_type<ushort>(half(smp." + std::string(kCh[chans[p]]) + ")))";
            const std::string hi = (p + 1U < chans.size())
                ? (" | (uint(as_type<ushort>(half(smp." + std::string(kCh[chans[p + 1U]]) + "))) << 16U)")
                : std::string();
            body += ind + "  v[" + std::to_string((vdata + static_cast<std::uint32_t>(p >> 1U)) & kMask) +
                    "] = " + lo + hi + ";\n";
          }
        } else {
          std::uint32_t cur = vdata;
          for (int c = 0; c < 4; ++c) {
            if ((dmask & (1U << c)) != 0U) {
              body += ind + "  v[" + std::to_string(cur & kMask) + "] = as_type<uint>(smp." + kCh[c] + ");\n";
              ++cur;
            }
          }
        }
        body += ind + "}\n";
      }
      continue;
    }
    if (enc6 == 0x32U) {  // VINTRP
      if (stage == ShaderStage::Fragment) {
        const std::uint32_t vop = (w0 >> 16U) & 0x3U;
        const std::uint32_t d = ((w0 >> 18U) & 0xFFU) & kMask;
        const std::uint8_t attr = static_cast<std::uint8_t>((w0 >> 10U) & 0x3FU);
        const std::uint8_t ch = static_cast<std::uint8_t>((w0 >> 8U) & 0x3U);
        static constexpr const char* kSwiz[4] = {"x", "y", "z", "w"};
        // iter27: PS input -> VS param through SPI_PS_INPUT_CNTL (was attr & 3 = identity, aliasing
        // attr>=4 and ignoring remaps/DEFAULT_VAL/FLAT_SHADE).
        static const bool kNoInputMap = std::getenv("PS5_NO_PS_INPUT_MAP") != nullptr;
        std::uint32_t pidx = attr;
        bool flat_shade = false;
        int defval = -1;
        if (!kNoInputMap && frag != nullptr && attr < 16U && ((frag->ps_input_set >> attr) & 1U) != 0U) {
          const std::uint32_t cntl = frag->ps_input_cntl[attr];
          const std::uint32_t off = cntl & 0x3FU;
          flat_shade = ((cntl >> 10U) & 1U) != 0U;
          if ((off & 0x20U) != 0U) defval = static_cast<int>((cntl >> 8U) & 3U);
          else pidx = off;
        }
        if (defval >= 0) {
          // DEFAULT_VAL: 0 (0,0,0,0), 1 (0,0,0,1), 2 (1,1,1,0), 3 (1,1,1,1)
          const bool one = (ch < 3U) ? (defval >= 2) : (defval == 1 || defval == 3);
          if (vop == 0U) body += v_guard + "v[" + std::to_string(d) + "] = 0U;\n";
          else body += v_guard + "v[" + std::to_string(d) + "] = " + (one ? "0x3f800000U" : "0U") + ";\n";
        } else if (pidx >= 8U) {
          body += v_guard + "v[" + std::to_string(d) + "] = 0U;\n";
        } else if (vop == 0U) {
          body += v_guard + "v[" + std::to_string(d) + "] = 0U;\n";
        } else if ((vop == 2U || flat_shade) && !std::getenv("PS5_NO_FLAT_INTERP")) {
          // iter26: v_interp_mov_f32 (or FLAT_SHADE input) = provoking-vertex value, raw bits.
          body += v_guard + "v[" + std::to_string(d) + "] = in.f" + std::to_string(pidx) + "." + kSwiz[ch & 3U] + ";\n";
        } else {
          body += v_guard + "v[" + std::to_string(d) + "] = as_type<uint>(in.p" + std::to_string(pidx) +
                  "." + kSwiz[ch & 3U] + ");\n";
        }
      }
      continue;
    }
    if (enc6 == 0x3EU) {  // EXP
      const std::uint8_t tgt = static_cast<std::uint8_t>((w0 >> 4U) & 0x3FU);
      const std::uint32_t en = w0 & 0xFU;
      const bool compr = ((w0 >> 10U) & 1U) != 0U;
      const bool done = ((w0 >> 11U) & 1U) != 0U;
      const bool vm = ((w0 >> 12U) & 1U) != 0U;
      const std::uint32_t vs0 = (w1 & 0xFFU) & kMask;
      const std::uint32_t vs1 = ((w1 >> 8U) & 0xFFU) & kMask;
      const std::uint32_t vs2 = ((w1 >> 16U) & 0xFFU) & kMask;
      const std::uint32_t vs3 = ((w1 >> 24U) & 0xFFU) & kMask;
      std::string vec_expr;
      if (compr) {
        const std::string lo = "as_type<half2>(v[" + std::to_string(vs0) + "])";
        const std::string hi = "as_type<half2>(v[" + std::to_string(vs1) + "])";
        const std::string c0 = (en & 1U) ? ("float(" + lo + ".x)") : "0.0f";
        const std::string c1 = (en & 2U) ? ("float(" + lo + ".y)") : "0.0f";
        const std::string c2 = (en & 4U) ? ("float(" + hi + ".x)") : "0.0f";
        const std::string c3 = (en & 8U) ? ("float(" + hi + ".y)") : "1.0f";
        vec_expr = "float4(" + c0 + ", " + c1 + ", " + c2 + ", " + c3 + ")";
      } else {
        const std::string c0 = (en & 1U) ? ("as_type<float>(v[" + std::to_string(vs0) + "])") : "0.0f";
        const std::string c1 = (en & 2U) ? ("as_type<float>(v[" + std::to_string(vs1) + "])") : "0.0f";
        const std::string c2 = (en & 4U) ? ("as_type<float>(v[" + std::to_string(vs2) + "])") : "0.0f";
        const std::string c3 = (en & 8U) ? ("as_type<float>(v[" + std::to_string(vs3) + "])") : "1.0f";
        vec_expr = "float4(" + c0 + ", " + c1 + ", " + c2 + ", " + c3 + ")";
      }
      if ((stage == ShaderStage::Vertex || is_mesh) && tgt == 12U) {
        body += v_guard + "out.position = " + vec_expr + ";\n";
        if (is_mesh) body += v_guard + "vtx_exported = true;\n";
        if (!has_param_export) {
          body += v_guard + "out.p0 = float4((out.position.x / max(1e-6f, abs(out.position.w))) * 0.5f + 0.5f, "
                  "0.5f - (out.position.y / max(1e-6f, abs(out.position.w))) * 0.5f, 0.0f, 1.0f);\n";
        }
      } else if (is_mesh && tgt == 20U) {
        const char* npc_env = std::getenv("PS5_NGG_NAN_PRIM_CULL");
        const bool nan_prim_cull = (npc_env == nullptr || std::atoi(npc_env) != 0);
        body += v_guard + "{ const uint pv = v[" + std::to_string(vs0) + "]; "
                "if ((pv & 0x80000000U) == 0U) { "
                "const uint i0 = pv & 0x3FFU; const uint i1 = (pv >> 10U) & 0x3FFU; const uint i2 = (pv >> 20U) & 0x3FFU; "
                "if (g_ngg_probe->probe_enable != 0U) { atomic_fetch_add_explicit(&g_ngg_probe->prim_total, 1U, memory_order_relaxed); } "
                "if (i0 < 64U && i1 < 64U && i2 < 64U) { "
                "const uint pidx = atomic_fetch_add_explicit(&tg_prim_count, 1U, memory_order_relaxed); "
                "if (pidx < 64U) { tg_prims[pidx] = pv;" +
                std::string(nan_prim_cull ? " } " : " out_mesh.set_index(pidx * 3U + 0U, i0); out_mesh.set_index(pidx * 3U + 1U, i1); out_mesh.set_index(pidx * 3U + 2U, i2); } ") +
                "} else if (g_ngg_probe->probe_enable != 0U) { atomic_fetch_add_explicit(&g_ngg_probe->prim_idx_ge64, 1U, memory_order_relaxed); } } }\n";
      } else if ((stage == ShaderStage::Vertex || is_mesh) && tgt >= 32U && tgt < 40U) {
        body += v_guard + "out.p" + std::to_string(tgt - 32U) + " = " + vec_expr + ";\n";
        if (!compr) {
          const std::string u0 = (en & 1U) ? ("v[" + std::to_string(vs0) + "]") : "0U";
          const std::string u1 = (en & 2U) ? ("v[" + std::to_string(vs1) + "]") : "0U";
          const std::string u2 = (en & 4U) ? ("v[" + std::to_string(vs2) + "]") : "0U";
          const std::string u3 = (en & 8U) ? ("v[" + std::to_string(vs3) + "]") : "0x3f800000U";
          body += v_guard + "out.f" + std::to_string(tgt - 32U) + " = uint4(" + u0 + ", " + u1 + ", " + u2 + ", " + u3 + ");\n";
        } else {
          body += v_guard + "out.f" + std::to_string(tgt - 32U) + " = as_type<uint4>(out.p" + std::to_string(tgt - 32U) + ");\n";
        }
      } else if (stage == ShaderStage::Fragment && tgt == 8U && (en & 1U) != 0U) {
        // gemini 30c.1: EXP_MRTZ fragment depth export only when a depth attachment is bound.
        if (has_mrtz_export) {
          const std::string z_expr = compr
              ? ("float(as_type<half2>(v[" + std::to_string(vs0) + "]).x)")
              : ("as_type<float>(v[" + std::to_string(vs0) + "])");
          body += v_guard + "fout.depth = " + z_expr + ";\n";
        }
      } else if (stage == ShaderStage::Fragment && mrt_mode && tgt < 8U) {
        const std::uint32_t sf = (frag->col_format >> (4U * tgt)) & 0xFU;
        if (sf != 0U) {
          const std::uint32_t vsrc[4] = {vs0, vs1, vs2, vs3};
          body += v_guard + "fout.c" + std::to_string(tgt) + " = " +
                  emit_mrt_export_expr(sf, frag->kind[tgt], en, compr, vsrc) + ";\n";
        }
        result.mrt_export_mask = static_cast<std::uint8_t>(result.mrt_export_mask | (1U << tgt));
      } else if (stage == ShaderStage::Fragment && tgt == 0U) {
        body += v_guard + (use_frag_struct ? "fout.c0 = " : "mrt0 = ") + vec_expr + ";\n";
      }
      if (stage == ShaderStage::Fragment && vm && done) {
        // gemini 30c: EXP with VM=1 & DONE=1 discards killed lanes (!exec_on) instead of writing default (0,0,0,1).
        body += ind + "if (!exec_on) { discard_fragment(); }\n";
      }
      continue;
    }
    if (enc6 == 0x37U) {  // FLAT / SCRATCH / GLOBAL (silent drop -> now counted)
      note_unhandled(13U, (w0 >> 18U) & 0x7FU);
      continue;
    }
    if (enc6 == 0x3AU) {  // MTBUF (silent drop -> now counted)
      note_unhandled(17U, (w0 >> 15U) & 0xFU);
      continue;
    }
    note_unhandled(0U, enc6);
    } while (false);
    if (vf_active && !vf_parse_err) {
      const bool is_uncond_end = ((op.w0 >> 23U) == 0x17FU) &&
          (((op.w0 >> 16U) & 0x7FU) == 1U || ((op.w0 >> 16U) & 0x7FU) == 2U ||
           ((op.w0 >> 16U) & 0x7FU) == 27U || ((op.w0 >> 16U) & 0x7FU) == 30U ||
           ((op.w0 >> 16U) & 0x7FU) == 31U);
      const bool dag_broke = use_dag && !vf_prev_dag_ended && dag_ended;
      if (!is_uncond_end && !dag_broke) {
        const std::uint32_t guest_pc = op.word_offset * 4U;
        for (std::size_t fi = 0U; fi < vf_entries.size(); ++fi) {
          if (vf_entries[fi].pc == guest_pc) {
            const std::string sn = ind + "if (exec_on) { v[" + std::to_string(vf_entries[fi].vgpr) +
                                   "] = " + std::to_string(vf_entries[fi].value) + "U; }\n";
            vf_edits.push_back({body.size(), sn.size()});
            body += sn;
            ++vf_matched[fi];
            ++vf_sites;
          }
        }
      }
    }
  }
  if (vf_active) {
    bool vf_ok = !vf_parse_err && !vf_entries.empty() && (vf_sites == vf_entries.size());
    for (std::size_t fi = 0U; fi < vf_matched.size(); ++fi) {
      if (vf_matched[fi] != 1U) vf_ok = false;
    }
    if (!vf_ok) {
      std::fprintf(stderr, "[r337-vgpr-force] sh=%#llx sites=%zu refused=1 (expected=%zu parse_ok=%d)\n",
                   static_cast<unsigned long long>(shader_addr), vf_sites, vf_entries.size(),
                   vf_parse_err ? 0 : 1);
      for (auto it = vf_edits.rbegin(); it != vf_edits.rend(); ++it) {
        body.erase(it->first, it->second);
      }
    } else {
      std::fprintf(stderr, "[r337-vgpr-force] sh=%#llx sites=%zu\n",
                   static_cast<unsigned long long>(shader_addr), vf_sites);
    }
  }

  if (use_dag) {
    if (block_open) {
      body += "    }\n";
    }
  } else if (has_branches) {
    if (block_open) {
      // grokie iter19 ROOT CAUSE of the loop-cap storms: the last block used to end in a bare
      // "break;" which leaves the switch with pc unchanged, so the CFG loop re-ran the final
      // block forever (until the cap) whenever the translated range did not end in s_endpgm
      // or a branch, e.g. every shader longer than the backend's code read window (big
      // compute shaders like 0x71d02d3b00 are > 7.7k dwords). Falling off the end = end program.
      body += "      cfg_run = false; break;\n";
      body += "    }\n";
    }
    body += "    default: cfg_run = false; break;\n";
    body += "    }\n";
    body += "  }\n";
    // gemini 31n (Claude Round 38): record self-exiting loop max back-edges + count in dd[269..270].
    if (stage == ShaderStage::Compute) {
      body += "  if (!cfg_run && cfg_back > 0U) { const uint dsl = min(s_regs[20], 4095U); device atomic_uint* dd = g_loopcap + 8192U + dsl * 512U; atomic_fetch_max_explicit(&dd[269U], cfg_back, memory_order_relaxed); atomic_fetch_add_explicit(&dd[270U], 1U, memory_order_relaxed); }\n";
      // R300 (PS5_R300_BACKEDGE_HIST=1, default off; MSL unchanged when off): per-thread back-edge histogram, bucket = cfg_back/8
      // (0..199, last = >=1592) in dd[280..479] of the loop slot, for every thread (self-exit or capped).
      if (std::getenv("PS5_R300_BACKEDGE_HIST") != nullptr && std::getenv("PS5_R300_BACKEDGE_HIST")[0] == '1')
        body += "  { const uint dsl3 = min(s_regs[20], 4095U); device atomic_uint* dh = g_loopcap + 8192U + dsl3 * 512U; atomic_fetch_add_explicit(&dh[280U + min(cfg_back / 8U, 199U)], 1U, memory_order_relaxed); atomic_fetch_max_explicit(&dh[271U], cfg_back, memory_order_relaxed); }\n";
    }
  }

  if (stage == ShaderStage::Vertex) body += "  return out;\n}\n";
  else if (is_mesh) {
    static const bool kMeshPoisonEnd = [] {
      const char* e = std::getenv("PS5_MESH_POISON_SLOTS");
      return e != nullptr && std::atoi(e) != 0;
    }();
    const char* npc_end_env = std::getenv("PS5_NGG_NAN_PRIM_CULL");
    const bool nan_prim_cull_end = (npc_end_env == nullptr || std::atoi(npc_end_env) != 0);
    {
      static bool s_npc_logged = false;
      if (!s_npc_logged) {
        s_npc_logged = true;
        std::fprintf(stderr, "[r249-ngg-nan-cull] %s (source=%s)\n",
                     nan_prim_cull_end ? "ON" : "OFF", npc_end_env == nullptr ? "default" : "env");
      }
    }
    body += "  if (vtx_exported && tid < 64U) {\n"
            "    atomic_fetch_or_explicit(&tg_vtx_mask[tid >> 5U], (1U << (tid & 31U)), memory_order_relaxed);\n" +
            std::string(nan_prim_cull_end
                ? "    { const uint pbx = as_type<uint>(out.position.x), pby = as_type<uint>(out.position.y), pbz = as_type<uint>(out.position.z), pbw = as_type<uint>(out.position.w);\n"
                  "      if (((pbx & 0x7FFFFFFFU) > 0x7F800000U) || ((pby & 0x7FFFFFFFU) > 0x7F800000U) || ((pbz & 0x7FFFFFFFU) > 0x7F800000U) || ((pbw & 0x7FFFFFFFU) > 0x7F800000U)) {\n"
                  "        atomic_fetch_or_explicit(&tg_vtx_nan_mask[tid >> 5U], (1U << (tid & 31U)), memory_order_relaxed);\n"
                  "      } }\n"
                : "") +
            "    out_mesh.set_vertex(tid, out);\n"
            "    if (g_ngg_probe->probe_enable != 0U) {\n"
            "      atomic_fetch_add_explicit(&g_ngg_probe->vtx_total, 1U, memory_order_relaxed);\n"
            "      atomic_fetch_add_explicit(&tg_vtx_exp_cnt, 1U, memory_order_relaxed);\n"
            "      const float4 vp = out.position;\n"
            "      if (as_type<uint>(vp.x) == 0x7fc0deadU) {\n"
            "        atomic_fetch_add_explicit(&g_ngg_probe->vtx_poisoned, 1U, memory_order_relaxed);\n"
            "      }\n"
            "      if (vp.w == 0.0f) {\n"
            "        atomic_fetch_add_explicit(&g_ngg_probe->vtx_exact_zero, 1U, memory_order_relaxed);\n"
            "      }\n"
            "      const uint bx = as_type<uint>(vp.x), by = as_type<uint>(vp.y), bz = as_type<uint>(vp.z), bw = as_type<uint>(vp.w);\n"
            "      const bool nx_nan = (bx & 0x7FFFFFFFU) > 0x7F800000U, ny_nan = (by & 0x7FFFFFFFU) > 0x7F800000U;\n"
            "      const bool nz_nan = (bz & 0x7FFFFFFFU) > 0x7F800000U, nw_nan = (bw & 0x7FFFFFFFU) > 0x7F800000U;\n"
            "      const uint nan_cnt = uint(nx_nan) + uint(ny_nan) + uint(nz_nan) + uint(nw_nan);\n"
            "      const bool any_inf = ((bx & 0x7FFFFFFFU) == 0x7F800000U) || ((by & 0x7FFFFFFFU) == 0x7F800000U) || ((bz & 0x7FFFFFFFU) == 0x7F800000U) || ((bw & 0x7FFFFFFFU) == 0x7F800000U);\n"
            "      if (any_inf) atomic_fetch_add_explicit(&g_ngg_probe->vtx_inf, 1U, memory_order_relaxed);\n"
            "      if (nan_cnt > 0U) atomic_fetch_add_explicit(&g_ngg_probe->vtx_nan_exact, 1U, memory_order_relaxed);\n"
            "      if (nan_cnt == 0U && !any_inf) {\n"
            "        if (fabs(vp.w) < 1e-4f) atomic_fetch_add_explicit(&g_ngg_probe->vtx_w_small, 1U, memory_order_relaxed);\n"
            "        const uint ox = bx ^ (uint(-int(bx >> 31U)) | 0x80000000U);\n"
            "        const uint oy = by ^ (uint(-int(by >> 31U)) | 0x80000000U);\n"
            "        const uint oz = bz ^ (uint(-int(bz >> 31U)) | 0x80000000U);\n"
            "        const uint ow = bw ^ (uint(-int(bw >> 31U)) | 0x80000000U);\n"
            "        atomic_fetch_min_explicit(&g_ngg_probe->clip_min_x, ox, memory_order_relaxed);\n"
            "        atomic_fetch_max_explicit(&g_ngg_probe->clip_max_x, ox, memory_order_relaxed);\n"
            "        atomic_fetch_min_explicit(&g_ngg_probe->clip_min_y, oy, memory_order_relaxed);\n"
            "        atomic_fetch_max_explicit(&g_ngg_probe->clip_max_y, oy, memory_order_relaxed);\n"
            "        atomic_fetch_min_explicit(&g_ngg_probe->clip_min_z, oz, memory_order_relaxed);\n"
            "        atomic_fetch_max_explicit(&g_ngg_probe->clip_max_z, oz, memory_order_relaxed);\n"
            "        atomic_fetch_min_explicit(&g_ngg_probe->clip_min_w, ow, memory_order_relaxed);\n"
            "        atomic_fetch_max_explicit(&g_ngg_probe->clip_max_w, ow, memory_order_relaxed);\n"
            "      }\n"
            "      if (nan_cnt > 0U || any_inf) {\n"
            "        atomic_fetch_add_explicit(&g_ngg_probe->vtx_nan, 1U, memory_order_relaxed);\n"
            "        atomic_fetch_add_explicit(&tg_vtx_nan_cnt, 1U, memory_order_relaxed);\n"
            "        if (nan_cnt == 4U) atomic_fetch_add_explicit(&g_ngg_probe->nan_vtx_all4, 1U, memory_order_relaxed);\n"
            "        else if (nan_cnt > 0U) atomic_fetch_add_explicit(&g_ngg_probe->nan_vtx_part, 1U, memory_order_relaxed);\n"
            "        const uint nb = nx_nan ? bx : (ny_nan ? by : (nz_nan ? bz : bw));\n"
            "        if (nb == 0xFF820000U) atomic_fetch_add_explicit(&g_ngg_probe->nan_b1_ff82, 1U, memory_order_relaxed);\n"
            "        else if (nb == 0xFFC20000U) atomic_fetch_add_explicit(&g_ngg_probe->nan_b2_ffc2, 1U, memory_order_relaxed);\n"
            "        else if (nb == 0x7FC00000U || nb == 0xFFC00000U) atomic_fetch_add_explicit(&g_ngg_probe->nan_b3_canon, 1U, memory_order_relaxed);\n"
            "        else { atomic_fetch_add_explicit(&g_ngg_probe->nan_b4_other, 1U, memory_order_relaxed); atomic_store_explicit(&g_ngg_probe->nan_sample_x, bx, memory_order_relaxed); atomic_store_explicit(&g_ngg_probe->nan_sample_w, bw, memory_order_relaxed); }\n"
            "      } else if (fabs(vp.w) > 1e-6f) {\n"
            "        const float nx = vp.x / vp.w, ny = vp.y / vp.w, nz = vp.z / vp.w;\n"
            "        if (fabs(nx) > 2.0f || fabs(ny) > 2.0f || vp.w <= 0.0f) {\n"
            "          atomic_fetch_add_explicit(&g_ngg_probe->vtx_oob, 1U, memory_order_relaxed);\n"
            "        }\n"
            "        const int xq = int(clamp(nx, -1000.0f, 1000.0f) * 1000.0f);\n"
            "        const int yq = int(clamp(ny, -1000.0f, 1000.0f) * 1000.0f);\n"
            "        const int zq = int(clamp(nz, -1000.0f, 1000.0f) * 10000.0f);\n"
            "        atomic_fetch_min_explicit(&g_ngg_probe->min_x_q, xq, memory_order_relaxed);\n"
            "        atomic_fetch_max_explicit(&g_ngg_probe->max_x_q, xq, memory_order_relaxed);\n"
            "        atomic_fetch_min_explicit(&g_ngg_probe->min_y_q, yq, memory_order_relaxed);\n"
            "        atomic_fetch_max_explicit(&g_ngg_probe->max_y_q, yq, memory_order_relaxed);\n"
            "        atomic_fetch_min_explicit(&g_ngg_probe->min_z_q, zq, memory_order_relaxed);\n"
            "        atomic_fetch_max_explicit(&g_ngg_probe->max_z_q, zq, memory_order_relaxed);\n"
            "      } else {\n"
            "        atomic_fetch_add_explicit(&g_ngg_probe->vtx_oob, 1U, memory_order_relaxed);\n"
            "      }\n"
            "    }\n"
            "  }\n" +
            std::string(kMeshPoisonEnd ? "  else if (tid < 64U) { out_mesh.set_vertex(tid, out); }\n" : "") +
            "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            "  if (tid == 0U) {\n"
            "    const uint out_prims = min(atomic_load_explicit(&tg_prim_count, memory_order_relaxed), 64U);\n" +
            std::string(nan_prim_cull_end
                ? "    const uint nm0 = atomic_load_explicit(&tg_vtx_nan_mask[0], memory_order_relaxed);\n"
                  "    const uint nm1 = atomic_load_explicit(&tg_vtx_nan_mask[1], memory_order_relaxed);\n"
                  "    uint kept_prims = 0U, nan_culled = 0U;\n"
                  "    for (uint p = 0U; p < out_prims; ++p) {\n"
                  "      const uint pv = tg_prims[p];\n"
                  "      const uint i0 = pv & 0x3FFU; const uint i1 = (pv >> 10U) & 0x3FFU; const uint i2 = (pv >> 20U) & 0x3FFU;\n"
                  "      const bool n0 = (((i0 < 32U ? nm0 : nm1) & (1U << (i0 & 31U))) != 0U);\n"
                  "      const bool n1 = (((i1 < 32U ? nm0 : nm1) & (1U << (i1 & 31U))) != 0U);\n"
                  "      const bool n2 = (((i2 < 32U ? nm0 : nm1) & (1U << (i2 & 31U))) != 0U);\n"
                  "      if (n0 || n1 || n2) { ++nan_culled; } else {\n"
                  "        out_mesh.set_index(kept_prims * 3U + 0U, i0);\n"
                  "        out_mesh.set_index(kept_prims * 3U + 1U, i1);\n"
                  "        out_mesh.set_index(kept_prims * 3U + 2U, i2);\n"
                  "        ++kept_prims;\n"
                  "      }\n"
                  "    }\n"
                  "    out_mesh.set_primitive_count(kept_prims);\n"
                  "    if (nan_culled > 0U && g_ngg_probe->probe_enable != 0U) { atomic_fetch_add_explicit(&g_ngg_probe->prim_nan_culled, nan_culled, memory_order_relaxed); }\n"
                : "    out_mesh.set_primitive_count(out_prims);\n") +
            "    if (g_ngg_probe->probe_enable != 0U) {\n"
            "      const uint t_exp = atomic_load_explicit(&tg_vtx_exp_cnt, memory_order_relaxed);\n"
            "      const uint t_nan = atomic_load_explicit(&tg_vtx_nan_cnt, memory_order_relaxed);\n"
            "      if (t_exp > 0U) {\n"
            "        if (t_nan == 0U) atomic_fetch_add_explicit(&g_ngg_probe->tg_nan_none, 1U, memory_order_relaxed);\n"
            "        else if (t_nan == t_exp) atomic_fetch_add_explicit(&g_ngg_probe->tg_nan_all, 1U, memory_order_relaxed);\n"
            "        else atomic_fetch_add_explicit(&g_ngg_probe->tg_nan_partial, 1U, memory_order_relaxed);\n"
            "      }\n"
            "      const uint vm0 = atomic_load_explicit(&tg_vtx_mask[0], memory_order_relaxed);\n"
            "      const uint vm1 = atomic_load_explicit(&tg_vtx_mask[1], memory_order_relaxed);\n"
            "      uint unw = 0U;\n"
            "      uint unw_pv0 = 0U;\n"
            "      for (uint p = 0U; p < out_prims; ++p) {\n"
            "        const uint pv = tg_prims[p];\n"
            "        const uint i0 = pv & 0x3FFU; const uint i1 = (pv >> 10U) & 0x3FFU; const uint i2 = (pv >> 20U) & 0x3FFU;\n"
            "        const bool ok0 = ((i0 < 32U ? vm0 : vm1) & (1U << (i0 & 31U))) != 0U;\n"
            "        const bool ok1 = ((i1 < 32U ? vm0 : vm1) & (1U << (i1 & 31U))) != 0U;\n"
            "        const bool ok2 = ((i2 < 32U ? vm0 : vm1) & (1U << (i2 & 31U))) != 0U;\n"
            "        if (!ok0 || !ok1 || !ok2) {\n"
            "          if (unw == 0U) unw_pv0 = pv;\n"
            "          ++unw;\n"
            "          if (!ok0 && i0 < 64U) atomic_fetch_add_explicit(&g_ngg_probe->unw_slot_hist[i0], 1U, memory_order_relaxed);\n"
            "          if (!ok1 && i1 < 64U) atomic_fetch_add_explicit(&g_ngg_probe->unw_slot_hist[i1], 1U, memory_order_relaxed);\n"
            "          if (!ok2 && i2 < 64U) atomic_fetch_add_explicit(&g_ngg_probe->unw_slot_hist[i2], 1U, memory_order_relaxed);\n"
            "        }\n"
            "      }\n"
            "      uint rec_slot = 0xFFFFFFFFU;\n"
            "      if (unw > 0U) {\n"
            "        atomic_fetch_add_explicit(&g_ngg_probe->prim_unwritten_ref, unw, memory_order_relaxed);\n"
            "        const uint ui = atomic_fetch_add_explicit(&g_ngg_probe->count, 1U, memory_order_relaxed);\n"
            "        if (ui < 6U) rec_slot = ui * 4U;\n"
            "      } else if (out_prims > 0U && trap_hit == 0U) {\n"
            "        const uint pi = atomic_fetch_add_explicit(&g_ngg_probe->pass_count, 1U, memory_order_relaxed);\n"
            "        if (pi < 4U) rec_slot = 24U + pi * 4U;\n"
            "      }\n"
            "      if (rec_slot != 0xFFFFFFFFU) {\n"
            "        const uint r_pv = (unw > 0U) ? unw_pv0 : tg_prims[0];\n"
            "        g_ngg_probe->rec[rec_slot + 0U] = uint4((s[63] << 16U) | (s[62] & 0xFFFFU), vm0, r_pv, (subgroup & 0x0FFFFFFFU) | ((trap_hit & 0xFU) << 28U));\n"
            "        g_ngg_probe->rec[rec_slot + 1U] = uint4(s[64], s[65], " + std::string(has_ds_ops ? "lds[0], lds[1]" : "0U, 0U") + ");\n" +
            ((has_ds_ops && result.num_buffers >= 6U)
                ? std::string(
                      "        const uint r_b0 = (g_buf_dw[0] > 1U) ? g_buf0[1] : 0U;\n"
                      "        const uint r_wbase = (r_b0 < g_buf_dw[2]) ? g_buf2[r_b0] : 0U;\n"
                      "        const uint r_widx = r_wbase + first_vtx;\n"
                      "        const uint r_wraw = (r_widx < g_buf_dw[2]) ? g_buf2[r_widx] : 0xDEADBEEFU;\n"
                      "        const uint r_s68_dw = ((lds[0] << 4U) + 8U) >> 2U;\n"
                      "        const uint r_s68 = (r_s68_dw < g_buf_dw[3]) ? g_buf3[r_s68_dw] : 0U;\n"
                      "        const uint r_obj = (r_s68 << 6U) & 0x00FFFFC0U;\n"
                      "        const uint r_s0 = (((20U + r_obj) >> 2U) < g_buf_dw[4]) ? g_buf4[(20U + r_obj) >> 2U] : 0U;\n"
                      "        const uint r_nm = (((24U + r_obj) >> 2U) < g_buf_dw[4]) ? g_buf4[(24U + r_obj) >> 2U] : 0U;\n"
                      "        const uint r_fl = (((28U + r_obj) >> 2U) < g_buf_dw[4]) ? g_buf4[(28U + r_obj) >> 2U] : 0U;\n"
                      "        g_ngg_probe->rec[rec_slot + 2U] = uint4(r_wraw, r_widx, r_s68, g_buf_dw[5]);\n"
                      "        g_ngg_probe->rec[rec_slot + 3U] = uint4(r_nm, r_fl, r_s0, payload.vertex_count);\n")
                : std::string(
                      "        g_ngg_probe->rec[rec_slot + 2U] = uint4(0U);\n"
                      "        g_ngg_probe->rec[rec_slot + 3U] = uint4(0U, 0U, 0U, payload.vertex_count);\n")) +
            "      }\n"
            "    }\n"
            "  }\n"
            "}\n";
  }
  else if (stage == ShaderStage::Fragment) body += "  " + fs_ret + "}\n";
  else body += "}\n";

  if (!unhandled_seen.empty()) {
    static constexpr const char* kEncNames[20] = {
        "?", "SOP2", "VOP1", "VOP3", "VOP2", "SOP1", "SOPC", "SOPK",
        "VOPC", "VOP3P", "DS", "MUBUF", "MIMG", "FLAT", "SMEM", "EXP",
        "SOPP", "MTBUF", "VOPC_MIS", "MIMG_MIS"};
    std::string us;
    result.unhandled_entries.reserve(unhandled_seen.size());
    for (const auto& [k, cnt] : unhandled_seen) {
      const std::uint32_t et = (k >> 16U) & 0x1FU;
      const std::uint32_t on = k & 0xFFFFU;
      const char* ename = (et < 20U) ? kEncNames[et] : "?";
      result.unhandled_entries.push_back(UnhandledOpcodeEntry{ename, on, cnt});
      if (result.unhandled_entries.size() <= 24U) {
        if (!us.empty()) us += ' ';
        char tb[40];
        std::snprintf(tb, sizeof(tb), "%s:%u(%#x)", ename, on, on);
        us += tb;
      }
    }
    result.unhandled_ops_summary = std::move(us);
  }
  result.guest_op_count = static_cast<std::uint32_t>(ops.size());
  // Round 284: size the VGPR file per shader. Scan constant v[N] indices in the emitted body; a shader
  // that touches v>=128 or uses M0-relative moves gets uint v[256], the rest keep uint v[128].
  bool r284_big = false;
  if (r284_v256) {
    std::uint32_t r284_maxv = 0U;
    for (std::size_t i = 0; i + 2U < body.size(); ++i) {
      if (body[i] != 'v' || body[i + 1U] != '[') continue;
      if (i >= 5U && body.compare(i - 5U, 5U, "uint ") == 0) continue;  // the declaration itself
      if (i > 0U) {
        const char c = body[i - 1U];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') continue;
      }
      std::size_t j = i + 2U;
      std::uint32_t val = 0U;
      std::uint32_t nd = 0U;
      while (j < body.size() && body[j] >= '0' && body[j] <= '9' && nd < 4U) {
        val = val * 10U + static_cast<std::uint32_t>(body[j] - '0');
        ++j;
        ++nd;
      }
      if (nd > 0U && j < body.size() && body[j] == ']' && val > r284_maxv) r284_maxv = val;
    }
    r284_big = (r284_maxv >= 128U) || r284_movrel_used;
    if (r284_big) {
      const std::string from = "uint v[128] = {0};";
      const std::string to = "uint v[256] = {0};";
      for (std::size_t pos = body.find(from); pos != std::string::npos; pos = body.find(from, pos + to.size())) {
        body.replace(pos, from.size(), to);
      }
    }
    if (const char* lg = std::getenv("PS5_VGPR256_LOG"); lg != nullptr && lg[0] == '1') {
      std::fprintf(stderr, "[r284-vgpr256] maxv=%u movrel=%d array=%u\n", r284_maxv, r284_movrel_used ? 1 : 0,
                   r284_big ? 256U : 128U);
    }
  }
  if (const char* sc_env = std::getenv("PS5_SCALARIZE_REGS"); sc_env != nullptr && std::atoi(sc_env) != 0) {
    auto is_ident = [](char c) noexcept -> bool {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    };
    auto scalarize_bank = [&](std::string& src, char reg_ch, const char* prefix, std::size_t max_n,
                              const char* decl_line, bool check_s_init, std::uint16_t& out_cnt) -> bool {
      const std::size_t decl_pos = src.find(decl_line);
      if (decl_pos == std::string::npos) return false;
      const std::size_t decl_end = decl_pos + std::strlen(decl_line);
      std::size_t init_pos = std::string::npos;
      std::size_t init_end = std::string::npos;
      std::size_t init_n = 0U;
      if (check_s_init) {
        static constexpr std::pair<const char*, std::size_t> kInitLoops[] = {
            {"  for (uint k = 0; k < 40; ++k) { s[k] = s_regs[k]; }\n", 40U},
            {"  for (uint k = 0; k < 32; ++k) { s[k] = s_regs[k]; }\n", 32U},
            {"  for (uint k = 0; k < 16; ++k) { s[k] = s_regs[k]; }\n", 16U},
        };
        for (const auto& lp : kInitLoops) {
          const std::size_t p = src.find(lp.first);
          if (p != std::string::npos) {
            init_pos = p;
            init_end = p + std::strlen(lp.first);
            init_n = lp.second;
            break;
          }
        }
      }
      std::array<bool, 256> used{};
      for (std::size_t i = 0; i < src.size(); ++i) {
        if (i >= decl_pos && i < decl_end) { i = decl_end - 1U; continue; }
        if (init_pos != std::string::npos && i >= init_pos && i < init_end) { i = init_end - 1U; continue; }
        if (src[i] == reg_ch && i + 1U < src.size() && src[i + 1U] == '[' && (i == 0U || !is_ident(src[i - 1U]))) {
          std::size_t j = i + 2U;
          std::size_t val = 0U;
          std::size_t ndig = 0U;
          while (j < src.size() && src[j] >= '0' && src[j] <= '9') {
            val = val * 10U + static_cast<std::size_t>(src[j] - '0');
            ++j;
            ++ndig;
            if (ndig > 3U) break;
          }
          if (ndig == 0U || j >= src.size() || src[j] != ']' || val >= max_n) {
            return false;  // Dynamic or out-of-range index: keep array safely
          }
          used[val] = true;
          i = j;
        }
      }
      std::string decl_repl;
      std::uint16_t cnt = 0U;
      for (std::size_t r = 0U; r < max_n; ++r) {
        if (!used[r]) continue;
        if ((cnt % 16U) == 0U) {
          if (cnt > 0U) decl_repl += ";\n";
          decl_repl += "  uint ";
        } else {
          decl_repl += ", ";
        }
        decl_repl += prefix;
        decl_repl += std::to_string(r);
        decl_repl += " = 0U";
        ++cnt;
      }
      if (cnt > 0U) decl_repl += ";\n";
      std::string init_repl;
      if (init_pos != std::string::npos) {
        for (std::size_t k = 0U; k < init_n && k < max_n; ++k) {
          if (!used[k]) continue;
          init_repl += "  ";
          init_repl += prefix;
          init_repl += std::to_string(k);
          init_repl += " = s_regs[";
          init_repl += std::to_string(k);
          init_repl += "];\n";
        }
      }
      std::string out;
      out.reserve(src.size() + decl_repl.size() + init_repl.size());
      for (std::size_t i = 0U; i < src.size(); ++i) {
        if (i == decl_pos) {
          out += decl_repl;
          i = decl_end - 1U;
          continue;
        }
        if (init_pos != std::string::npos && i == init_pos) {
          out += init_repl;
          i = init_end - 1U;
          continue;
        }
        if (src[i] == reg_ch && i + 1U < src.size() && src[i + 1U] == '[' && (i == 0U || !is_ident(src[i - 1U]))) {
          std::size_t j = i + 2U;
          while (j < src.size() && src[j] >= '0' && src[j] <= '9') ++j;
          out += prefix;
          out.append(src, i + 2U, j - (i + 2U));
          i = j;  // skip ']'
          continue;
        }
        out.push_back(src[i]);
      }
      src.swap(out);
      out_cnt = cnt;
      return true;
    };
    result.vgpr_scalarized = scalarize_bank(body, 'v', "vr", r284_big ? 256U : 128U,
                                              r284_big ? "  uint v[256] = {0};\n" : "  uint v[128] = {0};\n", false,
                                              result.scalarized_vgprs);
    result.sgpr_scalarized = scalarize_bank(body, 's', "sr", 108U, "  uint s[108] = {0};\n", true, result.scalarized_sgprs);
  }
  result.msl_source = std::move(body);
  return result;
}

}  // namespace ps5::shader_rdna2
