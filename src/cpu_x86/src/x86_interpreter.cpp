#include "ps5/cpu_x86/cpu.hpp"

#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace ps5::cpu_x86 {
namespace {

bool checked_add_u64(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
  if (a > std::numeric_limits<std::uint64_t>::max() - b) {
    return false;
  }
  out = a + b;
  return true;
}

template <typename T>
T read_le(const std::uint8_t* ptr) noexcept {
  T val{};
  std::memcpy(&val, ptr, sizeof(T));
  return val;
}

template <typename T>
void write_le(std::uint8_t* ptr, T val) noexcept {
  std::memcpy(ptr, &val, sizeof(T));
}

}  // namespace

std::uint8_t* GuestMemory::buffer(std::uint64_t addr, std::size_t size) noexcept {
  auto* region = find_region(addr, size);
  return region ? region->bytes.data() + (addr - region->base) : nullptr;
}

void GuestMemory::clear() noexcept {
  regions_.clear();
}

std::expected<void, CpuError>
GuestMemory::map_region(std::uint64_t base, std::vector<std::uint8_t> data, std::uint32_t flags) noexcept {
  std::uint64_t end = 0;
  if (data.empty() || !checked_add_u64(base, data.size(), end)) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  regions_.push_back(MemoryRegion{
      .base = base,
      .flags = flags,
      .bytes = std::move(data),
  });
  return {};
}

std::expected<void, CpuError>
GuestMemory::map_loaded_image(const ps5::loader::LoadedImage& image, std::uint64_t load_bias) noexcept {
  for (const auto& seg : image.segments) {
    if (seg.memory.empty()) {
      continue;
    }
    std::uint64_t base = 0;
    if (!checked_add_u64(seg.vaddr, load_bias, base)) {
      return std::unexpected(CpuError::MemoryOutOfBounds);
    }
    if (auto res = map_region(base, seg.memory, seg.flags); !res.has_value()) {
      return res;
    }
  }
  return {};
}

MemoryRegion* GuestMemory::find_region(std::uint64_t addr, std::size_t size) noexcept {
  std::uint64_t req_end = 0;
  if (size == 0 || !checked_add_u64(addr, size, req_end)) {
    last_fault_addr_ = addr;
    return nullptr;
  }
  for (auto& region : regions_) {
    const std::uint64_t reg_end = region.base + region.bytes.size();
    if (addr >= region.base && req_end <= reg_end) {
      return &region;
    }
  }
  last_fault_addr_ = addr;
  return nullptr;
}

const MemoryRegion* GuestMemory::find_region(std::uint64_t addr, std::size_t size) const noexcept {
  std::uint64_t req_end = 0;
  if (size == 0 || !checked_add_u64(addr, size, req_end)) {
    last_fault_addr_ = addr;
    return nullptr;
  }
  for (const auto& region : regions_) {
    const std::uint64_t reg_end = region.base + region.bytes.size();
    if (addr >= region.base && req_end <= reg_end) {
      return &region;
    }
  }
  last_fault_addr_ = addr;
  return nullptr;
}

std::expected<std::uint8_t, CpuError> GuestMemory::read_u8(std::uint64_t addr) const noexcept {
  const auto* region = find_region(addr, 1);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  return region->bytes[static_cast<std::size_t>(addr - region->base)];
}

std::expected<std::uint16_t, CpuError> GuestMemory::read_u16(std::uint64_t addr) const noexcept {
  const auto* region = find_region(addr, 2);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  return read_le<std::uint16_t>(region->bytes.data() + static_cast<std::size_t>(addr - region->base));
}

std::expected<std::uint32_t, CpuError> GuestMemory::read_u32(std::uint64_t addr) const noexcept {
  const auto* region = find_region(addr, 4);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  return read_le<std::uint32_t>(region->bytes.data() + static_cast<std::size_t>(addr - region->base));
}

std::expected<std::uint64_t, CpuError> GuestMemory::read_u64(std::uint64_t addr) const noexcept {
  const auto* region = find_region(addr, 8);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  return read_le<std::uint64_t>(region->bytes.data() + static_cast<std::size_t>(addr - region->base));
}

std::expected<void, CpuError>
GuestMemory::read_bytes(std::uint64_t addr, std::span<std::uint8_t> out) const noexcept {
  const auto* region = find_region(addr, out.size());
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  std::memcpy(out.data(),
              region->bytes.data() + static_cast<std::size_t>(addr - region->base),
              out.size());
  return {};
}

std::expected<void, CpuError> GuestMemory::write_u8(std::uint64_t addr, std::uint8_t val) noexcept {
  auto* region = find_region(addr, 1);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  region->bytes[static_cast<std::size_t>(addr - region->base)] = val;
  return {};
}

std::expected<void, CpuError> GuestMemory::write_u16(std::uint64_t addr, std::uint16_t val) noexcept {
  auto* region = find_region(addr, 2);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  write_le<std::uint16_t>(region->bytes.data() + static_cast<std::size_t>(addr - region->base), val);
  return {};
}

std::expected<void, CpuError> GuestMemory::write_u32(std::uint64_t addr, std::uint32_t val) noexcept {
  auto* region = find_region(addr, 4);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  write_le<std::uint32_t>(region->bytes.data() + static_cast<std::size_t>(addr - region->base), val);
  return {};
}

std::expected<void, CpuError> GuestMemory::write_u64(std::uint64_t addr, std::uint64_t val) noexcept {
  auto* region = find_region(addr, 8);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  write_le<std::uint64_t>(region->bytes.data() + static_cast<std::size_t>(addr - region->base), val);
  return {};
}

std::expected<void, CpuError>
GuestMemory::write_bytes(std::uint64_t addr, std::span<const std::uint8_t> data) noexcept {
  auto* region = find_region(addr, data.size());
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  std::memcpy(region->bytes.data() + static_cast<std::size_t>(addr - region->base),
              data.data(),
              data.size());
  return {};
}

std::expected<std::span<const std::uint8_t>, CpuError>
GuestMemory::view(std::uint64_t addr, std::size_t size) const noexcept {
  const auto* region = find_region(addr, size);
  if (region == nullptr) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  return std::span<const std::uint8_t>(
      region->bytes.data() + static_cast<std::size_t>(addr - region->base), size);
}

void X86Interpreter::bind_hle_runtime(ps5::hle_os::HleRuntime* runtime) noexcept {
  hle_runtime_ = runtime;
  if (hle_runtime_ != nullptr) {
    hle_runtime_->guest_mem_user_data = &memory;
    hle_runtime_->guest_buffer_hook = [](void* ctx, std::uint64_t addr, std::size_t size) noexcept {
      return static_cast<GuestMemory*>(ctx)->buffer(addr, size);
    };
    hle_runtime_->guest_read_u64_hook = [](void* ctx, std::uint64_t addr, std::uint64_t& out) noexcept -> bool {
      auto res = static_cast<const GuestMemory*>(ctx)->read_u64(addr);
      if (!res.has_value()) {
        return false;
      }
      out = *res;
      return true;
    };
    hle_runtime_->guest_write_u64_hook = [](void* ctx, std::uint64_t addr, std::uint64_t val) noexcept -> bool {
      return static_cast<GuestMemory*>(ctx)->write_u64(addr, val).has_value();
    };
  }
}

void X86Interpreter::set_custom_hle_callback(CustomHleCallback cb, void* user_data) noexcept {
  custom_cb_ = cb;
  custom_user_data_ = user_data;
}

void X86Interpreter::register_hle_trampoline(std::uint64_t stub_vaddr,
                                             ps5::hle_os::HleStubId stub_id) noexcept {
  hle_trampolines_[stub_vaddr] = stub_id;
}

void X86Interpreter::register_custom_trampoline(std::uint64_t stub_vaddr,
                                                std::uint64_t custom_key) noexcept {
  custom_trampolines_[stub_vaddr] = custom_key;
}

std::expected<LinkSummary, CpuError>
X86Interpreter::link_image(const ps5::loader::LoadedImage& image,
                           std::uint64_t load_bias,
                           const std::unordered_map<std::uint64_t, std::uint64_t>& prx_exports) noexcept {
  LinkSummary summary;

  auto resolve_sym = [&](std::uint32_t sym_idx, std::uint64_t& out_addr) -> bool {
    const auto imp_it = image.sym_to_import_idx.find(sym_idx);
    if (imp_it == image.sym_to_import_idx.end()) {
      return false;
    }
    const auto& imp = image.resolved_imports[imp_it->second];

    // 1. Check loaded PRX exports first (e.g. libc.prx).
    if (const auto exp_it = prx_exports.find(imp.nid); exp_it != prx_exports.end()) {
      out_addr = exp_it->second;
      ++summary.resolved_to_prx_exports;
      return true;
    }

    // 2. Allocate a deterministic stub address for HLE or trace dispatch.
    if (next_dynamic_stub_addr_ == kDynamicStubBase) {
      // Map a 64 KB backing page so data imports (e.g. __stack_chk_guard) can also be read safely.
      std::vector<std::uint8_t> stub_page(65536U, 0x5AU);
      if (auto mr = memory.map_region(kDynamicStubBase, std::move(stub_page), 6); !mr.has_value()) {
        return false;
      }
    }
    const std::uint64_t stub_addr = next_dynamic_stub_addr_;
    next_dynamic_stub_addr_ += 16U;

    DynamicStubEntry entry;
    entry.nid = imp.nid;
    entry.library_name = imp.library_name;
    entry.raw_symbol = imp.raw_symbol;

    if (hle_runtime_ != nullptr) {
      if (auto hle_id = hle_runtime_->resolve_nid(imp.library_name, imp.nid); hle_id.has_value()) {
        entry.has_hle_handler = true;
        entry.hle_stub_id = *hle_id;
        ++summary.bound_to_hle_stubs;
      } else {
        ++summary.bound_to_trace_stubs;
      }
    } else {
      ++summary.bound_to_trace_stubs;
    }

    dynamic_stubs_[stub_addr] = std::move(entry);
    out_addr = stub_addr;
    return true;
  };

  auto apply_table = [&](const std::vector<ps5::loader::Elf64Rela>& table) -> std::expected<void, CpuError> {
    for (const auto& r : table) {
      const std::uint64_t target_addr = load_bias + r.offset;
      if (r.type == ps5::loader::kRX86_64_Relative) {
        const std::uint64_t val =
            static_cast<std::uint64_t>(static_cast<std::int64_t>(load_bias) + r.addend);
        if (auto w = memory.write_u64(target_addr, val); !w.has_value()) {
          return std::unexpected(w.error());
        }
        ++summary.relative_relocs_applied;
      } else if (r.type == ps5::loader::kRX86_64_JumpSlot ||
                 r.type == ps5::loader::kRX86_64_GlobDat ||
                 r.type == ps5::loader::kRX86_64_64) {
        std::uint64_t sym_addr = 0;
        if (resolve_sym(r.sym_index, sym_addr)) {
          const std::uint64_t val =
              static_cast<std::uint64_t>(static_cast<std::int64_t>(sym_addr) + r.addend);
          if (auto w = memory.write_u64(target_addr, val); !w.has_value()) {
            return std::unexpected(w.error());
          }
        }
      }
    }
    return {};
  };

  if (auto r1 = apply_table(image.rela_entries); !r1.has_value()) {
    return std::unexpected(r1.error());
  }
  if (auto r2 = apply_table(image.jmprel_entries); !r2.has_value()) {
    return std::unexpected(r2.error());
  }

  return summary;
}

std::expected<void, CpuError>
X86Interpreter::setup_stack(std::uint64_t stack_base, std::size_t stack_size) noexcept {
  if (stack_size < 64) {
    return std::unexpected(CpuError::MemoryOutOfBounds);
  }
  std::vector<std::uint8_t> stack_mem(stack_size, 0);
  if (auto res = memory.map_region(stack_base, std::move(stack_mem), 6); !res.has_value()) {
    return res;
  }
  const std::uint64_t rsp = stack_base + stack_size - 8;
  regs.gpr[RSP] = rsp;
  return memory.write_u64(rsp, kSentinelReturnAddr);
}

std::expected<std::uint8_t, CpuError> X86Interpreter::fetch_u8(std::uint64_t& cursor) const noexcept {
  auto b = memory.read_u8(cursor);
  if (!b.has_value()) {
    return std::unexpected(CpuError::UnmappedInstructionFetch);
  }
  cursor += 1;
  return *b;
}

std::expected<std::uint16_t, CpuError> X86Interpreter::fetch_u16(std::uint64_t& cursor) const noexcept {
  auto w = memory.read_u16(cursor);
  if (!w.has_value()) {
    return std::unexpected(CpuError::UnmappedInstructionFetch);
  }
  cursor += 2;
  return *w;
}

std::expected<std::uint32_t, CpuError> X86Interpreter::fetch_u32(std::uint64_t& cursor) const noexcept {
  auto w = memory.read_u32(cursor);
  if (!w.has_value()) {
    return std::unexpected(CpuError::UnmappedInstructionFetch);
  }
  cursor += 4;
  return *w;
}

std::expected<std::uint64_t, CpuError> X86Interpreter::fetch_u64(std::uint64_t& cursor) const noexcept {
  auto q = memory.read_u64(cursor);
  if (!q.has_value()) {
    return std::unexpected(CpuError::UnmappedInstructionFetch);
  }
  cursor += 8;
  return *q;
}

void X86Interpreter::update_flags_sub64(std::uint64_t a, std::uint64_t b, std::uint64_t res) noexcept {
  std::uint64_t flags = regs.rflags & ~((1ULL << 0U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
  if (a < b) {
    flags |= (1ULL << 0U);
  }
  if (res == 0) {
    flags |= (1ULL << 6U);
  }
  if ((res >> 63U) != 0) {
    flags |= (1ULL << 7U);
  }
  const bool sa = (a >> 63U) != 0;
  const bool sb = (b >> 63U) != 0;
  const bool sr = (res >> 63U) != 0;
  if ((sa != sb) && (sr != sa)) {
    flags |= (1ULL << 11U);
  }
  regs.rflags = flags;
}

void X86Interpreter::update_flags_add64(std::uint64_t a, std::uint64_t b, std::uint64_t res) noexcept {
  std::uint64_t flags = regs.rflags & ~((1ULL << 0U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
  if (res < a) {
    flags |= (1ULL << 0U);
  }
  if (res == 0) {
    flags |= (1ULL << 6U);
  }
  if ((res >> 63U) != 0) {
    flags |= (1ULL << 7U);
  }
  const bool sa = (a >> 63U) != 0;
  const bool sb = (b >> 63U) != 0;
  const bool sr = (res >> 63U) != 0;
  if ((sa == sb) && (sr != sa)) {
    flags |= (1ULL << 11U);
  }
  regs.rflags = flags;
}

void X86Interpreter::update_flags_logic64(std::uint64_t res) noexcept {
  std::uint64_t flags = regs.rflags & ~((1ULL << 0U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
  if (res == 0) {
    flags |= (1ULL << 6U);
  }
  if ((res >> 63U) != 0) {
    flags |= (1ULL << 7U);
  }
  regs.rflags = flags;
}

bool X86Interpreter::eval_cc(std::uint8_t cc) const noexcept {
  const bool cf_v = (regs.rflags & (1ULL << 0U)) != 0;
  const bool zf_v = (regs.rflags & (1ULL << 6U)) != 0;
  const bool sf_v = (regs.rflags & (1ULL << 7U)) != 0;
  const bool of_v = (regs.rflags & (1ULL << 11U)) != 0;
  switch (cc & 0xFU) {
    case 0x0: return of_v;                        // O
    case 0x1: return !of_v;                       // NO
    case 0x2: return cf_v;                        // B / C
    case 0x3: return !cf_v;                       // AE / NC
    case 0x4: return zf_v;                        // E / Z
    case 0x5: return !zf_v;                       // NE / NZ
    case 0x6: return cf_v || zf_v;                // BE / NA
    case 0x7: return !cf_v && !zf_v;              // A / NBE
    case 0x8: return sf_v;                        // S
    case 0x9: return !sf_v;                       // NS
    case 0xC: return sf_v != of_v;                // L
    case 0xD: return sf_v == of_v;                // GE
    case 0xE: return zf_v || (sf_v != of_v);      // LE
    case 0xF: return !zf_v && (sf_v == of_v);     // G
    default: return false;
  }
}

std::expected<HaltReason, CpuError> X86Interpreter::step() noexcept {
  if (regs.rip == kSentinelReturnAddr) {
    return HaltReason::ReturnedToHost;
  }

  // 1. Dynamic NID stub trampoline (from link_image GOT/PLT patching)
  if (const auto dyn_it = dynamic_stubs_.find(regs.rip); dyn_it != dynamic_stubs_.end()) {
    const auto& entry = dyn_it->second;
    const auto ret_addr = memory.read_u64(regs.gpr[RSP]);
    if (!ret_addr.has_value()) {
      return std::unexpected(ret_addr.error());
    }

    nid_trace_.push_back(NidCallTrace{
        .call_site_ret = *ret_addr,
        .nid = entry.nid,
        .library_name = entry.library_name,
        .raw_symbol = entry.raw_symbol,
        .arg0_rdi = regs.gpr[RDI],
        .arg1_rsi = regs.gpr[RSI],
        .arg2_rdx = regs.gpr[RDX],
        .handled_by_hle = entry.has_hle_handler,
    });

    if (entry.has_hle_handler) {
      if (hle_runtime_ == nullptr) {
        return std::unexpected(CpuError::HleDispatchFailed);
      }
      const auto res = hle_runtime_->invoke(entry.hle_stub_id, regs.gpr[RDI], regs.gpr[RSI],
                                            regs.gpr[RDX], regs.gpr[RCX], regs.gpr[R8], regs.gpr[R9]);
      if (!res.has_value()) {
        return std::unexpected(CpuError::HleDispatchFailed);
      }
      regs.gpr[RAX] = static_cast<std::uint64_t>(*res);
    } else if (trace_unimplemented_nids_) {
      regs.gpr[RAX] = 0;
    } else {
      return std::unexpected(CpuError::HleDispatchFailed);
    }

    regs.gpr[RSP] += 8;
    regs.rip = *ret_addr;
    return (regs.rip == kSentinelReturnAddr) ? HaltReason::ReturnedToHost : HaltReason::Running;
  }

  // 2. Direct HLE trampolines
  if (const auto it = hle_trampolines_.find(regs.rip); it != hle_trampolines_.end()) {
    if (hle_runtime_ == nullptr) {
      return std::unexpected(CpuError::HleDispatchFailed);
    }
    const auto hle_res = hle_runtime_->invoke(it->second, regs.gpr[RDI], regs.gpr[RSI],
                                              regs.gpr[RDX], regs.gpr[RCX], regs.gpr[R8], regs.gpr[R9]);
    if (!hle_res.has_value()) {
      return std::unexpected(CpuError::HleDispatchFailed);
    }
    regs.gpr[RAX] = static_cast<std::uint64_t>(*hle_res);

    const auto ret_addr = memory.read_u64(regs.gpr[RSP]);
    if (!ret_addr.has_value()) {
      return std::unexpected(ret_addr.error());
    }
    regs.gpr[RSP] += 8;
    regs.rip = *ret_addr;
    return (regs.rip == kSentinelReturnAddr) ? HaltReason::ReturnedToHost : HaltReason::Running;
  }

  // 3. Custom trampolines
  if (const auto it = custom_trampolines_.find(regs.rip); it != custom_trampolines_.end()) {
    if (custom_cb_ == nullptr) {
      return std::unexpected(CpuError::HleDispatchFailed);
    }
    const auto cb_res = custom_cb_(custom_user_data_, it->second, regs, memory);
    if (!cb_res.has_value()) {
      return std::unexpected(CpuError::HleDispatchFailed);
    }
    regs.gpr[RAX] = static_cast<std::uint64_t>(*cb_res);

    const auto ret_addr = memory.read_u64(regs.gpr[RSP]);
    if (!ret_addr.has_value()) {
      return std::unexpected(ret_addr.error());
    }
    regs.gpr[RSP] += 8;
    regs.rip = *ret_addr;
    return (regs.rip == kSentinelReturnAddr) ? HaltReason::ReturnedToHost : HaltReason::Running;
  }

  std::uint64_t cursor = regs.rip;
  bool op_size_16 = false;
  bool rep_prefix = false;
  bool repne_prefix = false;
  std::uint64_t seg_base = 0;

  std::uint8_t op = 0;
  for (;;) {
    auto b_res = fetch_u8(cursor);
    if (!b_res.has_value()) {
      return std::unexpected(b_res.error());
    }
    op = *b_res;
    if (op == 0x66U) {
      op_size_16 = true;
    } else if (op == 0xF3U) {
      rep_prefix = true;
    } else if (op == 0xF2U) {
      repne_prefix = true;
    } else if (op == 0xF0U || op == 0x26U || op == 0x2EU || op == 0x36U || op == 0x3EU) {
      // LOCK and ignored legacy segment overrides (ES/CS/SS/DS in 64-bit mode)
    } else if (op == 0x64U) {
      seg_base = regs.fs_base;
    } else if (op == 0x65U) {
      seg_base = regs.gs_base;
    } else {
      break;
    }
  }
  (void)repne_prefix;

  bool rex_w = false;
  bool rex_r = false;
  bool rex_x = false;
  bool rex_b = false;
  if (op >= 0x40U && op <= 0x4FU) {
    rex_w = (op & 0x08U) != 0;
    rex_r = (op & 0x04U) != 0;
    rex_x = (op & 0x02U) != 0;
    rex_b = (op & 0x01U) != 0;
    auto next_op = fetch_u8(cursor);
    if (!next_op.has_value()) {
      return std::unexpected(next_op.error());
    }
    op = *next_op;
  }

  auto decode_modrm_addr = [&](std::uint8_t modrm,
                               std::uint64_t& out_addr,
                               std::size_t trailing_imm_bytes = 0) -> std::expected<void, CpuError> {
    const std::uint8_t mod = (modrm >> 6U) & 0x3U;
    const std::uint8_t rm = modrm & 0x7U;

    std::uint64_t base_val = 0;
    bool has_base = true;
    std::uint64_t index_val = 0;
    std::uint8_t scale = 1;
    std::uint8_t base_reg = static_cast<std::uint8_t>(rm | (rex_b ? 8U : 0U));

    if (rm == 4U) {
      auto sib_res = fetch_u8(cursor);
      if (!sib_res.has_value()) {
        return std::unexpected(sib_res.error());
      }
      const std::uint8_t sib = *sib_res;
      scale = static_cast<std::uint8_t>(1U << ((sib >> 6U) & 0x3U));
      const std::uint8_t idx_reg = static_cast<std::uint8_t>(((sib >> 3U) & 0x7U) | (rex_x ? 8U : 0U));
      base_reg = static_cast<std::uint8_t>((sib & 0x7U) | (rex_b ? 8U : 0U));
      if (idx_reg != 4U) {
        index_val = regs.gpr[idx_reg];
      }
      if (mod == 0U && (base_reg & 0x7U) == 5U) {
        has_base = false;
      } else {
        base_val = regs.gpr[base_reg];
      }
    } else if (mod == 0U && rm == 5U) {
      auto disp_res = fetch_u32(cursor);
      if (!disp_res.has_value()) {
        return std::unexpected(disp_res.error());
      }
      const std::int64_t disp = static_cast<std::int32_t>(*disp_res);
      out_addr = seg_base +
                 static_cast<std::uint64_t>(static_cast<std::int64_t>(cursor + trailing_imm_bytes) + disp);
      return {};
    } else {
      base_val = regs.gpr[base_reg];
    }

    std::int64_t disp = 0;
    if (mod == 1U) {
      auto d8 = fetch_u8(cursor);
      if (!d8.has_value()) {
        return std::unexpected(d8.error());
      }
      disp = static_cast<std::int8_t>(*d8);
    } else if (mod == 2U || (mod == 0U && !has_base)) {
      auto d32 = fetch_u32(cursor);
      if (!d32.has_value()) {
        return std::unexpected(d32.error());
      }
      disp = static_cast<std::int32_t>(*d32);
    }

    out_addr = seg_base + static_cast<std::uint64_t>(
        static_cast<std::int64_t>((has_base ? base_val : 0ULL) + index_val * scale) + disp);
    return {};
  };

  auto read_rm = [&](std::uint8_t modrm,
                     std::uint64_t& cached_addr,
                     std::size_t width_bytes,
                     std::size_t trailing_imm_bytes = 0) -> std::expected<std::uint64_t, CpuError> {
    const std::uint8_t mod = (modrm >> 6U) & 0x3U;
    if (mod == 3U) {
      const std::uint8_t rm_idx = static_cast<std::uint8_t>((modrm & 0x7U) | (rex_b ? 8U : 0U));
      const std::uint64_t v = regs.gpr[rm_idx];
      if (width_bytes == 1) {
        return v & 0xFFULL;
      }
      if (width_bytes == 2) {
        return v & 0xFFFFULL;
      }
      if (width_bytes == 4) {
        return v & 0xFFFFFFFFULL;
      }
      return v;
    }
    if (auto ok = decode_modrm_addr(modrm, cached_addr, trailing_imm_bytes); !ok.has_value()) {
      return std::unexpected(ok.error());
    }
    if (width_bytes == 1) {
      auto v = memory.read_u8(cached_addr);
      return v.has_value() ? std::expected<std::uint64_t, CpuError>(*v) : std::unexpected(v.error());
    }
    if (width_bytes == 2) {
      auto v = memory.read_u16(cached_addr);
      return v.has_value() ? std::expected<std::uint64_t, CpuError>(*v) : std::unexpected(v.error());
    }
    if (width_bytes == 4) {
      auto v = memory.read_u32(cached_addr);
      return v.has_value() ? std::expected<std::uint64_t, CpuError>(*v) : std::unexpected(v.error());
    }
    return memory.read_u64(cached_addr);
  };

  auto write_rm = [&](std::uint8_t modrm, std::uint64_t cached_addr, std::uint64_t val, std::size_t width_bytes)
      -> std::expected<void, CpuError> {
    const std::uint8_t mod = (modrm >> 6U) & 0x3U;
    if (mod == 3U) {
      const std::uint8_t rm_idx = static_cast<std::uint8_t>((modrm & 0x7U) | (rex_b ? 8U : 0U));
      if (width_bytes == 1) {
        regs.gpr[rm_idx] = (regs.gpr[rm_idx] & ~0xFFULL) | (val & 0xFFULL);
      } else if (width_bytes == 2) {
        regs.gpr[rm_idx] = (regs.gpr[rm_idx] & ~0xFFFFULL) | (val & 0xFFFFULL);
      } else if (width_bytes == 4) {
        regs.gpr[rm_idx] = val & 0xFFFFFFFFULL;
      } else {
        regs.gpr[rm_idx] = val;
      }
      return {};
    }
    if (width_bytes == 1) {
      return memory.write_u8(cached_addr, static_cast<std::uint8_t>(val));
    }
    if (width_bytes == 2) {
      return memory.write_u16(cached_addr, static_cast<std::uint16_t>(val));
    }
    if (width_bytes == 4) {
      return memory.write_u32(cached_addr, static_cast<std::uint32_t>(val));
    }
    return memory.write_u64(cached_addr, val);
  };

  const std::size_t op_width = rex_w ? 8U : (op_size_16 ? 2U : 4U);

  switch (op) {
    case 0x90U:  // NOP / 66 90
      regs.rip = cursor;
      return HaltReason::Running;

    case 0xF4U:  // HLT
      regs.rip = cursor;
      return HaltReason::Halted;

    case 0xCCU:  // INT3
      regs.rip = cursor;
      return HaltReason::Breakpoint;

    case 0xC3U: {  // RET
      auto ret = memory.read_u64(regs.gpr[RSP]);
      if (!ret.has_value()) {
        return std::unexpected(ret.error());
      }
      regs.gpr[RSP] += 8;
      regs.rip = *ret;
      return (regs.rip == kSentinelReturnAddr) ? HaltReason::ReturnedToHost : HaltReason::Running;
    }

    case 0x50U: case 0x51U: case 0x52U: case 0x53U:
    case 0x54U: case 0x55U: case 0x56U: case 0x57U: {
      const std::uint8_t r = static_cast<std::uint8_t>((op - 0x50U) | (rex_b ? 8U : 0U));
      const std::uint64_t val = regs.gpr[r];
      regs.gpr[RSP] -= 8;
      if (auto w = memory.write_u64(regs.gpr[RSP], val); !w.has_value()) {
        return std::unexpected(w.error());
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x58U: case 0x59U: case 0x5AU: case 0x5BU:
    case 0x5CU: case 0x5DU: case 0x5EU: case 0x5FU: {
      const std::uint8_t r = static_cast<std::uint8_t>((op - 0x58U) | (rex_b ? 8U : 0U));
      auto val = memory.read_u64(regs.gpr[RSP]);
      if (!val.has_value()) {
        return std::unexpected(val.error());
      }
      regs.gpr[RSP] += 8;
      regs.gpr[r] = *val;
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x86U: case 0x87U: {  // XCHG r/m, r
      const std::size_t w = (op == 0x86U) ? 1U : op_width;
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      std::uint64_t addr = 0;
      auto rm_res = read_rm(modrm, addr, w);
      if (!rm_res.has_value()) {
        return std::unexpected(rm_res.error());
      }
      const std::uint64_t mask = (w == 8U) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
      const std::uint64_t reg_v = regs.gpr[r] & mask;
      const std::uint64_t rm_v = (*rm_res) & mask;
      if (auto wr = write_rm(modrm, addr, reg_v, w); !wr.has_value()) {
        return std::unexpected(wr.error());
      }
      regs.gpr[r] = (w == 8U || w == 4U) ? rm_v : ((regs.gpr[r] & ~mask) | rm_v);
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xB0U: case 0xB1U: case 0xB2U: case 0xB3U:
    case 0xB4U: case 0xB5U: case 0xB6U: case 0xB7U: {
      const std::uint8_t r = static_cast<std::uint8_t>((op - 0xB0U) | (rex_b ? 8U : 0U));
      auto imm = fetch_u8(cursor);
      if (!imm.has_value()) {
        return std::unexpected(imm.error());
      }
      regs.gpr[r] = (regs.gpr[r] & ~0xFFULL) | static_cast<std::uint64_t>(*imm);
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xB8U: case 0xB9U: case 0xBAU: case 0xBBU:
    case 0xBCU: case 0xBDU: case 0xBEU: case 0xBFU: {
      const std::uint8_t r = static_cast<std::uint8_t>((op - 0xB8U) | (rex_b ? 8U : 0U));
      if (rex_w) {
        auto imm = fetch_u64(cursor);
        if (!imm.has_value()) {
          return std::unexpected(imm.error());
        }
        regs.gpr[r] = *imm;
      } else {
        auto imm = fetch_u32(cursor);
        if (!imm.has_value()) {
          return std::unexpected(imm.error());
        }
        regs.gpr[r] = static_cast<std::uint64_t>(*imm);
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x63U: {  // MOVSXD r64, r/m32
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      std::uint64_t addr = 0;
      auto val = read_rm(modrm, addr, 4);
      if (!val.has_value()) {
        return std::unexpected(val.error());
      }
      regs.gpr[r] = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(*val)));
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x88U: case 0x89U: {  // MOV r/m, r
      const std::size_t w = (op == 0x88U) ? 1U : op_width;
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      std::uint64_t addr = 0;
      if (((modrm >> 6U) & 0x3U) != 3U) {
        if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
      }
      if (auto wr = write_rm(modrm, addr, regs.gpr[r], w); !wr.has_value()) {
        return std::unexpected(wr.error());
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x8AU: case 0x8BU: {  // MOV r, r/m
      const std::size_t w = (op == 0x8AU) ? 1U : op_width;
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      std::uint64_t addr = 0;
      auto val = read_rm(modrm, addr, w);
      if (!val.has_value()) {
        return std::unexpected(val.error());
      }
      if (w == 1) {
        regs.gpr[r] = (regs.gpr[r] & ~0xFFULL) | (*val & 0xFFULL);
      } else if (w == 2) {
        regs.gpr[r] = (regs.gpr[r] & ~0xFFFFULL) | (*val & 0xFFFFULL);
      } else {
        regs.gpr[r] = *val;
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x8DU: {  // LEA r64, m
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      if (((modrm >> 6U) & 0x3U) == 3U) {
        return std::unexpected(CpuError::InvalidOperand);
      }
      const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      std::uint64_t addr = 0;
      if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
        return std::unexpected(ok.error());
      }
      regs.gpr[r] = rex_w ? addr : static_cast<std::uint32_t>(addr);
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xC6U: {  // MOV r/m8, imm8
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      if (((modrm >> 3U) & 0x7U) != 0U) {
        return std::unexpected(CpuError::UnsupportedOpcode);
      }
      std::uint64_t addr = 0;
      if (((modrm >> 6U) & 0x3U) != 3U) {
        if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
      }
      auto imm8 = fetch_u8(cursor);
      if (!imm8.has_value()) {
        return std::unexpected(imm8.error());
      }
      if (auto w = write_rm(modrm, addr, *imm8, 1U); !w.has_value()) {
        return std::unexpected(w.error());
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xC7U: {  // MOV r/m, imm16/32
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      if (((modrm >> 3U) & 0x7U) != 0U) {
        return std::unexpected(CpuError::UnsupportedOpcode);
      }
      std::uint64_t addr = 0;
      const std::size_t imm_bytes = (op_width == 2U) ? 2U : 4U;
      if (((modrm >> 6U) & 0x3U) != 3U) {
        if (auto ok = decode_modrm_addr(modrm, addr, imm_bytes); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
      }
      std::uint64_t val = 0;
      if (op_width == 2U) {
        auto imm16 = fetch_u16(cursor);
        if (!imm16.has_value()) {
          return std::unexpected(imm16.error());
        }
        val = *imm16;
      } else {
        auto imm32 = fetch_u32(cursor);
        if (!imm32.has_value()) {
          return std::unexpected(imm32.error());
        }
        val = rex_w ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(*imm32)))
                    : static_cast<std::uint64_t>(*imm32);
      }
      if (auto w = write_rm(modrm, addr, val, op_width); !w.has_value()) {
        return std::unexpected(w.error());
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x84U: case 0x85U: {  // TEST r/m, r
      const std::size_t w = (op == 0x84U) ? 1U : op_width;
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      std::uint64_t addr = 0;
      auto lhs_res = read_rm(modrm, addr, w);
      if (!lhs_res.has_value()) {
        return std::unexpected(lhs_res.error());
      }
      const std::uint64_t mask = (w == 8) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
      const std::uint64_t res = (*lhs_res) & (regs.gpr[r] & mask);
      update_flags_logic64(w == 4 ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(res)))
                                  : res);
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x00U: case 0x01U: case 0x02U: case 0x03U:
    case 0x08U: case 0x09U: case 0x0AU: case 0x0BU:
    case 0x10U: case 0x11U: case 0x12U: case 0x13U:
    case 0x18U: case 0x19U: case 0x1AU: case 0x1BU:
    case 0x20U: case 0x21U: case 0x22U: case 0x23U:
    case 0x28U: case 0x29U: case 0x2AU: case 0x2BU:
    case 0x30U: case 0x31U: case 0x32U: case 0x33U:
    case 0x38U: case 0x39U: case 0x3AU: case 0x3BU: {
      const std::size_t w = ((op & 0x01U) == 0U) ? 1U : op_width;
      const bool dir_reg_dst = (op & 0x02U) != 0U;
      const std::uint8_t base_op = op & 0xFCU;
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      std::uint64_t addr = 0;
      auto rm_res = read_rm(modrm, addr, w);
      if (!rm_res.has_value()) {
        return std::unexpected(rm_res.error());
      }
      const std::uint64_t mask = (w == 8) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
      const std::uint64_t reg_v = regs.gpr[r] & mask;
      const std::uint64_t lhs = dir_reg_dst ? reg_v : *rm_res;
      const std::uint64_t rhs = dir_reg_dst ? *rm_res : reg_v;

      std::uint64_t out = 0;
      bool write_back = true;
      if (base_op == 0x00U) {
        out = (lhs + rhs) & mask;
        update_flags_add64(lhs, rhs, out);
      } else if (base_op == 0x08U) {
        out = (lhs | rhs) & mask;
        update_flags_logic64(out);
      } else if (base_op == 0x10U) {
        const std::uint64_t cf = (regs.rflags & 1ULL);
        out = (lhs + rhs + cf) & mask;
        update_flags_add64(lhs, rhs + cf, out);
        if (cf != 0ULL && rhs == mask) {
          regs.rflags |= 1ULL;
        }
      } else if (base_op == 0x18U) {
        const std::uint64_t cf = (regs.rflags & 1ULL);
        out = (lhs - rhs - cf) & mask;
        update_flags_sub64(lhs, rhs + cf, out);
        if (cf != 0ULL && lhs <= rhs) {
          regs.rflags |= 1ULL;
        }
      } else if (base_op == 0x20U) {
        out = (lhs & rhs) & mask;
        update_flags_logic64(out);
      } else if (base_op == 0x28U) {
        out = (lhs - rhs) & mask;
        update_flags_sub64(lhs, rhs, out);
      } else if (base_op == 0x30U) {
        out = (lhs ^ rhs) & mask;
        update_flags_logic64(out);
      } else {
        update_flags_sub64(lhs, rhs, (lhs - rhs) & mask);
        write_back = false;
      }

      if (write_back) {
        if (dir_reg_dst) {
          regs.gpr[r] = (w == 8 || w == 4) ? out : ((regs.gpr[r] & ~mask) | out);
        } else if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x80U: case 0x81U: case 0x83U: {
      const std::size_t w = (op == 0x80U) ? 1U : op_width;
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t subop = (modrm >> 3U) & 0x7U;
      std::uint64_t addr = 0;
      const std::size_t imm_bytes = (op == 0x80U || op == 0x83U) ? 1U : 4U;
      auto lhs_res = read_rm(modrm, addr, w, imm_bytes);
      if (!lhs_res.has_value()) {
        return std::unexpected(lhs_res.error());
      }
      std::uint64_t imm = 0;
      if (op == 0x80U || op == 0x83U) {
        auto i8 = fetch_u8(cursor);
        if (!i8.has_value()) {
          return std::unexpected(i8.error());
        }
        imm = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(*i8)));
      } else {
        auto i32 = fetch_u32(cursor);
        if (!i32.has_value()) {
          return std::unexpected(i32.error());
        }
        imm = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(*i32)));
      }

      const std::uint64_t mask = (w == 8) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
      const std::uint64_t lhs = *lhs_res;
      const std::uint64_t rhs = imm & mask;
      if (subop == 0U) {
        const std::uint64_t out = (lhs + rhs) & mask;
        update_flags_add64(lhs, rhs, out);
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 1U) {
        const std::uint64_t out = (lhs | rhs) & mask;
        update_flags_logic64(out);
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 2U) {
        const std::uint64_t cf = (regs.rflags & 1ULL);
        const std::uint64_t out = (lhs + rhs + cf) & mask;
        update_flags_add64(lhs, rhs + cf, out);
        if (cf != 0ULL && rhs == mask) {
          regs.rflags |= 1ULL;
        }
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 3U) {
        const std::uint64_t cf = (regs.rflags & 1ULL);
        const std::uint64_t out = (lhs - rhs - cf) & mask;
        update_flags_sub64(lhs, rhs + cf, out);
        if (cf != 0ULL && lhs <= rhs) {
          regs.rflags |= 1ULL;
        }
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 4U) {
        const std::uint64_t out = (lhs & rhs) & mask;
        update_flags_logic64(out);
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 5U) {
        const std::uint64_t out = (lhs - rhs) & mask;
        update_flags_sub64(lhs, rhs, out);
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 6U) {
        const std::uint64_t out = (lhs ^ rhs) & mask;
        update_flags_logic64(out);
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 7U) {
        update_flags_sub64(lhs, rhs, (lhs - rhs) & mask);
      } else {
        return std::unexpected(CpuError::UnsupportedOpcode);
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xFFU: {  // INC/DEC/CALL/JMP/PUSH r/m64
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t subop = (modrm >> 3U) & 0x7U;
      const std::size_t w = (subop == 2U || subop == 4U || subop == 6U) ? 8U : op_width;
      std::uint64_t addr = 0;
      auto val_res = read_rm(modrm, addr, w);
      if (!val_res.has_value()) {
        return std::unexpected(val_res.error());
      }
      if (subop == 0U || subop == 1U) {
        const std::uint64_t mask = (w == 8U) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
        const std::uint64_t lhs = (*val_res) & mask;
        const std::uint64_t out = (subop == 0U) ? ((lhs + 1U) & mask) : ((lhs - 1U) & mask);
        const std::uint64_t sign_bit = 1ULL << (w * 8U - 1U);
        std::uint64_t flags = regs.rflags & ~((1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
        if (out == 0U) {
          flags |= (1ULL << 6U);  // ZF
        }
        if ((out & sign_bit) != 0U) {
          flags |= (1ULL << 7U);  // SF
        }
        const bool of_set = (subop == 0U) ? (lhs == (sign_bit - 1U)) : (lhs == sign_bit);
        if (of_set) {
          flags |= (1ULL << 11U);  // OF
        }
        regs.rflags = flags;
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
        regs.rip = cursor;
      } else if (subop == 2U) {
        regs.gpr[RSP] -= 8;
        if (auto wr = memory.write_u64(regs.gpr[RSP], cursor); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
        regs.rip = *val_res;
      } else if (subop == 4U) {
        regs.rip = *val_res;
      } else if (subop == 6U) {
        regs.gpr[RSP] -= 8;
        if (auto wr = memory.write_u64(regs.gpr[RSP], *val_res); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
        regs.rip = cursor;
      } else {
        return std::unexpected(CpuError::UnsupportedOpcode);
      }
      return HaltReason::Running;
    }

    case 0xE8U: {  // CALL rel32
      auto rel = fetch_u32(cursor);
      if (!rel.has_value()) {
        return std::unexpected(rel.error());
      }
      regs.gpr[RSP] -= 8;
      if (auto w = memory.write_u64(regs.gpr[RSP], cursor); !w.has_value()) {
        return std::unexpected(w.error());
      }
      regs.rip = static_cast<std::uint64_t>(
          static_cast<std::int64_t>(cursor) + static_cast<std::int32_t>(*rel));
      return HaltReason::Running;
    }

    case 0xE9U: {  // JMP rel32
      auto rel = fetch_u32(cursor);
      if (!rel.has_value()) {
        return std::unexpected(rel.error());
      }
      regs.rip = static_cast<std::uint64_t>(
          static_cast<std::int64_t>(cursor) + static_cast<std::int32_t>(*rel));
      return HaltReason::Running;
    }

    case 0xEBU: {  // JMP rel8
      auto rel = fetch_u8(cursor);
      if (!rel.has_value()) {
        return std::unexpected(rel.error());
      }
      regs.rip = static_cast<std::uint64_t>(
          static_cast<std::int64_t>(cursor) + static_cast<std::int8_t>(*rel));
      return HaltReason::Running;
    }

    case 0x70U: case 0x71U: case 0x72U: case 0x73U:
    case 0x74U: case 0x75U: case 0x76U: case 0x77U:
    case 0x78U: case 0x79U: case 0x7AU: case 0x7BU:
    case 0x7CU: case 0x7DU: case 0x7EU: case 0x7FU: {  // Jcc rel8
      auto rel = fetch_u8(cursor);
      if (!rel.has_value()) {
        return std::unexpected(rel.error());
      }
      regs.rip = eval_cc(op & 0xFU)
                     ? static_cast<std::uint64_t>(
                           static_cast<std::int64_t>(cursor) + static_cast<std::int8_t>(*rel))
                     : cursor;
      return HaltReason::Running;
    }

    case 0x0FU: {
      auto op2 = fetch_u8(cursor);
      if (!op2.has_value()) {
        return std::unexpected(op2.error());
      }
      if (*op2 == 0x0BU) {  // UD2
        regs.rip = cursor;
        return HaltReason::Halted;
      }
      if (*op2 == 0x1FU) {  // Multi-byte NOP
        auto modrm_res = fetch_u8(cursor);
        if (!modrm_res.has_value()) {
          return std::unexpected(modrm_res.error());
        }
        std::uint64_t dummy = 0;
        if (((*modrm_res >> 6U) & 0x3U) != 3U) {
          if (auto ok = decode_modrm_addr(*modrm_res, dummy); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }
      if (*op2 >= 0x40U && *op2 <= 0x4FU) {  // CMOVcc r, r/m
        auto modrm_res = fetch_u8(cursor);
        if (!modrm_res.has_value()) {
          return std::unexpected(modrm_res.error());
        }
        const std::uint8_t modrm = *modrm_res;
        const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
        std::uint64_t addr = 0;
        auto val = read_rm(modrm, addr, op_width);
        if (!val.has_value()) {
          return std::unexpected(val.error());
        }
        if (eval_cc(*op2 & 0xFU)) {
          if (op_width == 2U) {
            regs.gpr[r] = (regs.gpr[r] & ~0xFFFFULL) | (*val & 0xFFFFULL);
          } else {
            regs.gpr[r] = *val;
          }
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }
      if (*op2 == 0xA3U || *op2 == 0xABU || *op2 == 0xB3U || *op2 == 0xBBU || *op2 == 0xBAU) {
        // BT/BTS/BTR/BTC: reg (A3/AB/B3/BB) or imm8 (BA subop 4/5/6/7)
        auto modrm_res = fetch_u8(cursor);
        if (!modrm_res.has_value()) {
          return std::unexpected(modrm_res.error());
        }
        const std::uint8_t modrm = *modrm_res;
        const std::uint8_t mod = (modrm >> 6U) & 0x3U;
        const std::uint8_t reg_field = (modrm >> 3U) & 0x7U;
        const bool is_imm = (*op2 == 0xBAU);
        if (is_imm && reg_field < 4U) {
          return std::unexpected(CpuError::UnsupportedOpcode);
        }
        const std::uint8_t kind = is_imm ? static_cast<std::uint8_t>(reg_field - 4U)
                                         : static_cast<std::uint8_t>(((*op2) >> 3U) & 0x3U);  // 0=BT,1=BTS,2=BTR,3=BTC? wait: A3->4&3=0, AB->5&3=1, B3->6&3=2, BB->7&3=3!
        const unsigned bits = static_cast<unsigned>(op_width * 8U);
        std::uint64_t addr = 0;
        if (mod != 3U) {
          if (auto ok = decode_modrm_addr(modrm, addr, is_imm ? 1U : 0U); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
        }
        std::int64_t bit_idx = 0;
        if (is_imm) {
          auto imm_res = fetch_u8(cursor);
          if (!imm_res.has_value()) {
            return std::unexpected(imm_res.error());
          }
          bit_idx = static_cast<std::int64_t>((*imm_res) & (bits - 1U));
        } else {
          const std::uint8_t r = static_cast<std::uint8_t>(reg_field | (rex_r ? 8U : 0U));
          bit_idx = rex_w ? static_cast<std::int64_t>(regs.gpr[r])
                          : ((op_width == 2U)
                                 ? static_cast<std::int64_t>(static_cast<std::int16_t>(regs.gpr[r]))
                                 : static_cast<std::int64_t>(static_cast<std::int32_t>(regs.gpr[r])));
        }
        if (mod == 3U) {
          const unsigned shift = static_cast<unsigned>(bit_idx) & (bits - 1U);
          const std::uint8_t rm_idx = static_cast<std::uint8_t>((modrm & 0x7U) | (rex_b ? 8U : 0U));
          const std::uint64_t mask = (op_width == 8U) ? ~0ULL : ((1ULL << bits) - 1ULL);
          std::uint64_t v = regs.gpr[rm_idx] & mask;
          const bool cf = ((v >> shift) & 1ULL) != 0ULL;
          regs.rflags = (regs.rflags & ~1ULL) | (cf ? 1ULL : 0ULL);
          if (kind == 1U) {
            v |= (1ULL << shift);
          } else if (kind == 2U) {
            v &= ~(1ULL << shift);
          } else if (kind == 3U) {
            v ^= (1ULL << shift);
          }
          if (kind != 0U) {
            regs.gpr[rm_idx] = (op_width == 2U) ? ((regs.gpr[rm_idx] & ~0xFFFFULL) | v) : v;
          }
        } else {
          const std::int64_t byte_off = (bit_idx >= 0) ? (bit_idx >> 3) : -(((-bit_idx) + 7) >> 3);
          const unsigned bit_in_byte = static_cast<unsigned>(bit_idx - byte_off * 8);
          const std::uint64_t byte_addr =
              static_cast<std::uint64_t>(static_cast<std::int64_t>(addr) + byte_off);
          auto bv = memory.read_u8(byte_addr);
          if (!bv.has_value()) {
            return std::unexpected(bv.error());
          }
          std::uint8_t b = *bv;
          const bool cf = ((b >> bit_in_byte) & 1U) != 0U;
          regs.rflags = (regs.rflags & ~1ULL) | (cf ? 1ULL : 0ULL);
          if (kind == 1U) {
            b |= static_cast<std::uint8_t>(1U << bit_in_byte);
          } else if (kind == 2U) {
            b &= static_cast<std::uint8_t>(~(1U << bit_in_byte));
          } else if (kind == 3U) {
            b ^= static_cast<std::uint8_t>(1U << bit_in_byte);
          }
          if (kind != 0U) {
            if (auto wr = memory.write_u8(byte_addr, b); !wr.has_value()) {
              return std::unexpected(wr.error());
            }
          }
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }
      if (*op2 == 0xB0U || *op2 == 0xB1U || *op2 == 0xC0U || *op2 == 0xC1U) {
        // CMPXCHG (B0/B1) and XADD (C0/C1)
        const std::size_t w = ((*op2 & 0x01U) == 0U) ? 1U : op_width;
        auto modrm_res = fetch_u8(cursor);
        if (!modrm_res.has_value()) {
          return std::unexpected(modrm_res.error());
        }
        const std::uint8_t modrm = *modrm_res;
        const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
        std::uint64_t addr = 0;
        auto rm_res = read_rm(modrm, addr, w);
        if (!rm_res.has_value()) {
          return std::unexpected(rm_res.error());
        }
        const std::uint64_t mask = (w == 8U) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
        const std::uint64_t dst_v = (*rm_res) & mask;
        const std::uint64_t src_v = regs.gpr[r] & mask;
        if (*op2 <= 0xB1U) {  // CMPXCHG
          const std::uint64_t acc = regs.gpr[RAX] & mask;
          update_flags_sub64(acc, dst_v, (acc - dst_v) & mask);
          if (acc == dst_v) {
            if (auto wr = write_rm(modrm, addr, src_v, w); !wr.has_value()) {
              return std::unexpected(wr.error());
            }
          } else {
            regs.gpr[RAX] = (w == 8U || w == 4U) ? dst_v : ((regs.gpr[RAX] & ~mask) | dst_v);
          }
        } else {  // XADD
          const std::uint64_t sum = (dst_v + src_v) & mask;
          update_flags_add64(dst_v, src_v, sum);
          if (auto wr = write_rm(modrm, addr, sum, w); !wr.has_value()) {
            return std::unexpected(wr.error());
          }
          regs.gpr[r] = (w == 8U || w == 4U) ? dst_v : ((regs.gpr[r] & ~mask) | dst_v);
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }
      if (*op2 == 0xB8U || *op2 == 0xBCU || *op2 == 0xBDU) {
        // POPCNT (F3 0F B8), BSF/TZCNT (0F BC / F3 0F BC), BSR/LZCNT (0F BD / F3 0F BD)
        auto modrm_res = fetch_u8(cursor);
        if (!modrm_res.has_value()) {
          return std::unexpected(modrm_res.error());
        }
        const std::uint8_t modrm = *modrm_res;
        const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
        std::uint64_t addr = 0;
        auto val_res = read_rm(modrm, addr, op_width);
        if (!val_res.has_value()) {
          return std::unexpected(val_res.error());
        }
        const unsigned bits = static_cast<unsigned>(op_width * 8U);
        const std::uint64_t mask = (op_width == 8U) ? ~0ULL : ((1ULL << bits) - 1ULL);
        const std::uint64_t v = (*val_res) & mask;
        std::uint64_t out = 0;
        regs.rflags &= ~((1ULL << 0U) | (1ULL << 6U));
        if (*op2 == 0xB8U) {
          out = static_cast<std::uint64_t>(std::popcount(v));
          if (out == 0ULL) {
            regs.rflags |= (1ULL << 6U);
          }
        } else if (*op2 == 0xBCU) {
          if (v == 0ULL) {
            regs.rflags |= (1ULL << 6U);
            if (rep_prefix) {
              regs.rflags |= (1ULL << 0U);
              out = bits;
            } else {
              out = regs.gpr[r] & mask;
            }
          } else {
            out = static_cast<std::uint64_t>(std::countr_zero(v));
          }
        } else {
          if (v == 0ULL) {
            regs.rflags |= (1ULL << 6U);
            if (rep_prefix) {
              regs.rflags |= (1ULL << 0U);
              out = bits;
            } else {
              out = regs.gpr[r] & mask;
            }
          } else {
            const unsigned clz = static_cast<unsigned>(std::countl_zero(v)) - (64U - bits);
            out = rep_prefix ? static_cast<std::uint64_t>(clz)
                             : static_cast<std::uint64_t>(bits - 1U - clz);
            if (out == 0ULL && rep_prefix) {
              regs.rflags |= (1ULL << 6U);
            }
          }
        }
        regs.gpr[r] = (op_width == 2U) ? ((regs.gpr[r] & ~0xFFFFULL) | out) : out;
        regs.rip = cursor;
        return HaltReason::Running;
      }
      if (*op2 == 0xAFU) {  // IMUL r, r/m
        auto modrm_res = fetch_u8(cursor);
        if (!modrm_res.has_value()) {
          return std::unexpected(modrm_res.error());
        }
        const std::uint8_t modrm = *modrm_res;
        const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
        std::uint64_t addr = 0;
        auto rhs_res = read_rm(modrm, addr, op_width);
        if (!rhs_res.has_value()) {
          return std::unexpected(rhs_res.error());
        }
        if (op_width == 8U) {
          regs.gpr[r] = static_cast<std::uint64_t>(
              static_cast<std::int64_t>(regs.gpr[r]) * static_cast<std::int64_t>(*rhs_res));
        } else if (op_width == 4U) {
          const std::int32_t prod =
              static_cast<std::int32_t>(regs.gpr[r]) * static_cast<std::int32_t>(*rhs_res);
          regs.gpr[r] = static_cast<std::uint32_t>(prod);
        } else {
          const std::int16_t prod =
              static_cast<std::int16_t>(regs.gpr[r]) * static_cast<std::int16_t>(*rhs_res);
          regs.gpr[r] = (regs.gpr[r] & ~0xFFFFULL) | static_cast<std::uint16_t>(prod);
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }
      if (*op2 >= 0x90U && *op2 <= 0x9FU) {  // SETcc r/m8
        auto modrm_res = fetch_u8(cursor);
        if (!modrm_res.has_value()) {
          return std::unexpected(modrm_res.error());
        }
        const std::uint8_t modrm = *modrm_res;
        std::uint64_t addr = 0;
        if (((modrm >> 6U) & 0x3U) != 3U) {
          if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
        }
        if (auto wr = write_rm(modrm, addr, eval_cc(*op2 & 0xFU) ? 1ULL : 0ULL, 1U); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }
      if (*op2 >= 0x80U && *op2 <= 0x8FU) {
        auto rel = fetch_u32(cursor);
        if (!rel.has_value()) {
          return std::unexpected(rel.error());
        }
        regs.rip = eval_cc(*op2 & 0xFU)
                       ? static_cast<std::uint64_t>(
                             static_cast<std::int64_t>(cursor) + static_cast<std::int32_t>(*rel))
                       : cursor;
        return HaltReason::Running;
      }
      if (*op2 == 0xB6U || *op2 == 0xB7U || *op2 == 0xBEU || *op2 == 0xBFU) {  // MOVZX / MOVSX
        const std::size_t src_w = (*op2 == 0xB6U || *op2 == 0xBEU) ? 1U : 2U;
        const bool sign_ext = (*op2 == 0xBEU || *op2 == 0xBFU);
        auto modrm_res = fetch_u8(cursor);
        if (!modrm_res.has_value()) {
          return std::unexpected(modrm_res.error());
        }
        const std::uint8_t modrm = *modrm_res;
        const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
        std::uint64_t addr = 0;
        auto val = read_rm(modrm, addr, src_w);
        if (!val.has_value()) {
          return std::unexpected(val.error());
        }
        if (sign_ext) {
          regs.gpr[r] = (src_w == 1U)
                            ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(*val)))
                            : static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int16_t>(*val)));
        } else {
          regs.gpr[r] = *val;
        }
        if (!rex_w) {
          regs.gpr[r] = static_cast<std::uint32_t>(regs.gpr[r]);
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }
      if (*op2 == 0x05U) {  // SYSCALL
        if (custom_cb_ == nullptr) {
          return std::unexpected(CpuError::HleDispatchFailed);
        }
        const auto res = custom_cb_(custom_user_data_, regs.gpr[RAX], regs, memory);
        if (!res.has_value()) {
          return std::unexpected(CpuError::HleDispatchFailed);
        }
        regs.gpr[RAX] = static_cast<std::uint64_t>(*res);
        regs.rip = cursor;
        return HaltReason::Running;
      }
      return std::unexpected(CpuError::UnsupportedOpcode);
    }

    case 0xA8U: case 0xA9U: {  // TEST AL/EAX/RAX, imm
      const std::size_t w = (op == 0xA8U) ? 1U : op_width;
      std::uint64_t imm = 0;
      if (w == 1U) {
        auto v = fetch_u8(cursor);
        if (!v.has_value()) {
          return std::unexpected(v.error());
        }
        imm = *v;
      } else if (w == 2U) {
        auto v = fetch_u16(cursor);
        if (!v.has_value()) {
          return std::unexpected(v.error());
        }
        imm = *v;
      } else {
        auto v = fetch_u32(cursor);
        if (!v.has_value()) {
          return std::unexpected(v.error());
        }
        imm = rex_w ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(*v)))
                    : static_cast<std::uint64_t>(*v);
      }
      const std::uint64_t mask = (w == 8U) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
      update_flags_logic64((regs.gpr[RAX] & imm) & mask);
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xA4U: {  // MOVSB / REP MOVSB
      const std::uint64_t count = rep_prefix ? regs.gpr[RCX] : 1ULL;
      for (std::uint64_t k = 0; k < count; ++k) {
        auto b = memory.read_u8(regs.gpr[RSI]);
        if (!b.has_value()) {
          return std::unexpected(b.error());
        }
        if (auto wr = memory.write_u8(regs.gpr[RDI], *b); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
        regs.gpr[RSI] += 1;
        regs.gpr[RDI] += 1;
      }
      if (rep_prefix) {
        regs.gpr[RCX] = 0;
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xAAU: case 0xABU: {  // STOSB / STOSD / STOSQ (with optional REP)
      const std::size_t w = (op == 0xAAU) ? 1U : (rex_w ? 8U : (op_size_16 ? 2U : 4U));
      const std::uint64_t count = rep_prefix ? regs.gpr[RCX] : 1ULL;
      for (std::uint64_t k = 0; k < count; ++k) {
        std::expected<void, CpuError> wr;
        if (w == 1U) {
          wr = memory.write_u8(regs.gpr[RDI], static_cast<std::uint8_t>(regs.gpr[RAX]));
        } else if (w == 2U) {
          wr = memory.write_u16(regs.gpr[RDI], static_cast<std::uint16_t>(regs.gpr[RAX]));
        } else if (w == 4U) {
          wr = memory.write_u32(regs.gpr[RDI], static_cast<std::uint32_t>(regs.gpr[RAX]));
        } else {
          wr = memory.write_u64(regs.gpr[RDI], regs.gpr[RAX]);
        }
        if (!wr.has_value()) {
          return std::unexpected(wr.error());
        }
        regs.gpr[RDI] += w;
      }
      if (rep_prefix) {
        regs.gpr[RCX] = 0;
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xC0U: case 0xC1U: case 0xD0U: case 0xD1U: case 0xD2U: case 0xD3U: {  // Shifts/rotates
      const std::size_t w = (op == 0xC0U || op == 0xD0U || op == 0xD2U) ? 1U : op_width;
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t subop = (modrm >> 3U) & 0x7U;
      std::uint64_t addr = 0;
      const std::size_t shift_imm_bytes = (op == 0xC0U || op == 0xC1U) ? 1U : 0U;
      auto lhs_res = read_rm(modrm, addr, w, shift_imm_bytes);
      if (!lhs_res.has_value()) {
        return std::unexpected(lhs_res.error());
      }
      std::uint8_t shift = 1U;
      if (op == 0xC0U || op == 0xC1U) {
        auto imm8 = fetch_u8(cursor);
        if (!imm8.has_value()) {
          return std::unexpected(imm8.error());
        }
        shift = *imm8;
      } else if (op == 0xD2U || op == 0xD3U) {
        shift = static_cast<std::uint8_t>(regs.gpr[RCX]);
      }
      const std::uint8_t eff_shift = static_cast<std::uint8_t>(shift & ((w == 8U) ? 63U : 31U));
      const std::uint64_t mask = (w == 8U) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
      const std::uint64_t lhs = (*lhs_res) & mask;
      std::uint64_t out = lhs;
      if (eff_shift != 0U) {
        if (subop == 4U) {  // SHL
          out = (lhs << eff_shift) & mask;
          update_flags_logic64(out);
        } else if (subop == 5U) {  // SHR
          out = (lhs >> eff_shift) & mask;
          update_flags_logic64(out);
        } else if (subop == 7U) {  // SAR
          const std::int64_t signed_lhs =
              (w == 1U) ? static_cast<std::int64_t>(static_cast<std::int8_t>(lhs))
                        : (w == 2U ? static_cast<std::int64_t>(static_cast<std::int16_t>(lhs))
                                   : (w == 4U ? static_cast<std::int64_t>(static_cast<std::int32_t>(lhs))
                                              : static_cast<std::int64_t>(lhs)));
          out = static_cast<std::uint64_t>(signed_lhs >> eff_shift) & mask;
          update_flags_logic64(out);
        } else {
          return std::unexpected(CpuError::UnsupportedOpcode);
        }
      }
      if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
        return std::unexpected(wr.error());
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xF6U: case 0xF7U: {  // TEST/NOT/NEG r/m
      const std::size_t w = (op == 0xF6U) ? 1U : op_width;
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t subop = (modrm >> 3U) & 0x7U;
      std::uint64_t addr = 0;
      const std::size_t imm_bytes =
          (subop == 0U || subop == 1U) ? ((w == 1U) ? 1U : ((w == 2U) ? 2U : 4U)) : 0U;
      auto lhs_res = read_rm(modrm, addr, w, imm_bytes);
      if (!lhs_res.has_value()) {
        return std::unexpected(lhs_res.error());
      }
      const std::uint64_t mask = (w == 8) ? ~0ULL : ((1ULL << (w * 8U)) - 1ULL);
      if (subop == 0U || subop == 1U) {
        std::uint64_t imm = 0;
        if (w == 1U) {
          auto v = fetch_u8(cursor);
          if (!v.has_value()) {
            return std::unexpected(v.error());
          }
          imm = *v;
        } else if (w == 2U) {
          auto v = fetch_u16(cursor);
          if (!v.has_value()) {
            return std::unexpected(v.error());
          }
          imm = *v;
        } else {
          auto v = fetch_u32(cursor);
          if (!v.has_value()) {
            return std::unexpected(v.error());
          }
          imm = rex_w ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(*v)))
                      : static_cast<std::uint64_t>(*v);
        }
        update_flags_logic64(((*lhs_res) & imm) & mask);
      } else if (subop == 2U) {
        if (auto wr = write_rm(modrm, addr, (~(*lhs_res)) & mask, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 3U) {
        const std::uint64_t out = (0ULL - (*lhs_res)) & mask;
        update_flags_sub64(0ULL, *lhs_res, out);
        if (auto wr = write_rm(modrm, addr, out, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
      } else if (subop == 4U || subop == 5U) {  // MUL / IMUL (RDX:RAX = RAX * r/m)
        const bool is_signed = (subop == 5U);
        if (w == 1U) {
          const std::uint16_t res =
              is_signed ? static_cast<std::uint16_t>(static_cast<std::int16_t>(static_cast<std::int8_t>(regs.gpr[RAX])) *
                                                     static_cast<std::int16_t>(static_cast<std::int8_t>(*lhs_res)))
                        : static_cast<std::uint16_t>((regs.gpr[RAX] & 0xFFULL) * ((*lhs_res) & 0xFFULL));
          regs.gpr[RAX] = (regs.gpr[RAX] & ~0xFFFFULL) | res;
        } else {
          const unsigned bits = static_cast<unsigned>(w * 8U);
          if (is_signed) {
            __extension__ using i128 = __int128;
            const auto sext = [&](std::uint64_t v) -> i128 {
              if (w == 2U) { return static_cast<std::int16_t>(v); }
              if (w == 4U) { return static_cast<std::int32_t>(v); }
              return static_cast<std::int64_t>(v);
            };
            const i128 prod = sext(regs.gpr[RAX]) * sext(*lhs_res);
            const std::uint64_t lo = static_cast<std::uint64_t>(prod) & mask;
            const std::uint64_t hi = static_cast<std::uint64_t>(prod >> bits) & mask;
            regs.gpr[RAX] = (w == 2U) ? ((regs.gpr[RAX] & ~0xFFFFULL) | lo) : lo;
            regs.gpr[RDX] = (w == 2U) ? ((regs.gpr[RDX] & ~0xFFFFULL) | hi) : hi;
          } else {
            __extension__ using u128 = unsigned __int128;
            const u128 prod =
                static_cast<u128>(regs.gpr[RAX] & mask) * static_cast<u128>((*lhs_res) & mask);
            const std::uint64_t lo = static_cast<std::uint64_t>(prod) & mask;
            const std::uint64_t hi = static_cast<std::uint64_t>(prod >> bits) & mask;
            regs.gpr[RAX] = (w == 2U) ? ((regs.gpr[RAX] & ~0xFFFFULL) | lo) : lo;
            regs.gpr[RDX] = (w == 2U) ? ((regs.gpr[RDX] & ~0xFFFFULL) | hi) : hi;
          }
        }
      } else if (subop == 6U || subop == 7U) {  // DIV / IDIV (quot->RAX, rem->RDX)
        const bool is_signed = (subop == 7U);
        const std::uint64_t div_u = (*lhs_res) & mask;
        if (div_u == 0ULL) {
          return std::unexpected(CpuError::UnsupportedOpcode);
        }
        if (w == 1U) {
          if (is_signed) {
            const std::int16_t num = static_cast<std::int16_t>(regs.gpr[RAX] & 0xFFFFULL);
            const std::int8_t den = static_cast<std::int8_t>(div_u);
            const std::uint16_t q = static_cast<std::uint8_t>(num / den);
            const std::uint16_t r = static_cast<std::uint8_t>(num % den);
            regs.gpr[RAX] = (regs.gpr[RAX] & ~0xFFFFULL) | q | (r << 8U);
          } else {
            const std::uint16_t num = static_cast<std::uint16_t>(regs.gpr[RAX] & 0xFFFFULL);
            const std::uint16_t q = static_cast<std::uint8_t>(num / static_cast<std::uint8_t>(div_u));
            const std::uint16_t r = static_cast<std::uint8_t>(num % static_cast<std::uint8_t>(div_u));
            regs.gpr[RAX] = (regs.gpr[RAX] & ~0xFFFFULL) | q | (r << 8U);
          }
        } else {
          const unsigned bits = static_cast<unsigned>(w * 8U);
          if (is_signed) {
            __extension__ using i128 = __int128;
            const i128 num = (static_cast<i128>(
                                  (w == 2U) ? static_cast<std::int64_t>(static_cast<std::int16_t>(regs.gpr[RDX]))
                                            : ((w == 4U)
                                                   ? static_cast<std::int64_t>(static_cast<std::int32_t>(regs.gpr[RDX]))
                                                   : static_cast<std::int64_t>(regs.gpr[RDX])))
                              << bits) |
                             static_cast<i128>(regs.gpr[RAX] & mask);
            const std::int64_t den =
                (w == 2U) ? static_cast<std::int64_t>(static_cast<std::int16_t>(div_u))
                          : ((w == 4U) ? static_cast<std::int64_t>(static_cast<std::int32_t>(div_u))
                                       : static_cast<std::int64_t>(div_u));
            const std::uint64_t q = static_cast<std::uint64_t>(num / den) & mask;
            const std::uint64_t r = static_cast<std::uint64_t>(num % den) & mask;
            regs.gpr[RAX] = (w == 2U) ? ((regs.gpr[RAX] & ~0xFFFFULL) | q) : q;
            regs.gpr[RDX] = (w == 2U) ? ((regs.gpr[RDX] & ~0xFFFFULL) | r) : r;
          } else {
            __extension__ using u128 = unsigned __int128;
            const u128 num =
                (static_cast<u128>(regs.gpr[RDX] & mask) << bits) |
                static_cast<u128>(regs.gpr[RAX] & mask);
            const std::uint64_t q = static_cast<std::uint64_t>(num / div_u) & mask;
            const std::uint64_t r = static_cast<std::uint64_t>(num % div_u) & mask;
            regs.gpr[RAX] = (w == 2U) ? ((regs.gpr[RAX] & ~0xFFFFULL) | q) : q;
            regs.gpr[RDX] = (w == 2U) ? ((regs.gpr[RDX] & ~0xFFFFULL) | r) : r;
          }
        }
      } else {
        return std::unexpected(CpuError::UnsupportedOpcode);
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0xC4U: case 0xC5U: {  // VEX 3-byte / 2-byte AVX
      std::uint8_t map = 1;
      std::uint8_t vvvv = 0;
      std::uint8_t vex_l = 0;
      std::uint8_t pp = 0;
      if (op == 0xC5U) {
        auto b1_res = fetch_u8(cursor);
        if (!b1_res.has_value()) {
          return std::unexpected(b1_res.error());
        }
        const std::uint8_t b1 = *b1_res;
        rex_r = ((b1 >> 7U) & 1U) == 0U;
        vvvv = static_cast<std::uint8_t>((~(b1 >> 3U)) & 0xFU);
        vex_l = (b1 >> 2U) & 1U;
        pp = b1 & 0x3U;
      } else {
        auto b1_res = fetch_u8(cursor);
        auto b2_res = fetch_u8(cursor);
        if (!b1_res.has_value()) {
          return std::unexpected(b1_res.error());
        }
        if (!b2_res.has_value()) {
          return std::unexpected(b2_res.error());
        }
        const std::uint8_t b1 = *b1_res;
        const std::uint8_t b2 = *b2_res;
        rex_r = ((b1 >> 7U) & 1U) == 0U;
        rex_x = ((b1 >> 6U) & 1U) == 0U;
        rex_b = ((b1 >> 5U) & 1U) == 0U;
        map = b1 & 0x1FU;
        rex_w = ((b2 >> 7U) & 1U) != 0U;
        vvvv = static_cast<std::uint8_t>((~(b2 >> 3U)) & 0xFU);
        vex_l = (b2 >> 2U) & 1U;
        pp = b2 & 0x3U;
      }

      auto vex_op_res = fetch_u8(cursor);
      if (!vex_op_res.has_value()) {
        return std::unexpected(vex_op_res.error());
      }
      const std::uint8_t vex_op = *vex_op_res;
      const std::size_t vec_bytes = (vex_l != 0U) ? 32U : 16U;

      if (map == 1U && vex_op == 0x77U) {  // VZEROUPPER / VZEROALL
        for (auto& y : regs.ymm) {
          const std::size_t start = (vex_l != 0U) ? 0U : 16U;
          std::memset(y.data() + start, 0, 32U - start);
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t mod = (modrm >> 6U) & 0x3U;
      const std::uint8_t reg_idx = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      const std::uint8_t rm_idx = static_cast<std::uint8_t>((modrm & 0x7U) | (rex_b ? 8U : 0U));

      auto load_vec_rm = [&](std::span<std::uint8_t> out) -> std::expected<void, CpuError> {
        if (mod == 3U) {
          std::memcpy(out.data(), regs.ymm[rm_idx].data(), out.size());
          return {};
        }
        std::uint64_t addr = 0;
        if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        return memory.read_bytes(addr, out);
      };

      if (map == 2U && pp == 1U &&
          ((vex_op >= 0x20U && vex_op <= 0x25U) || (vex_op >= 0x30U && vex_op <= 0x35U))) {
        // VPMOVSX* (0x20..0x25) and VPMOVZX* (0x30..0x35)
        const bool is_signed = (vex_op < 0x30U);
        const std::uint8_t sub = vex_op & 0x0FU;  // 0:BW, 1:BD, 2:BQ, 3:WD, 4:WQ, 5:DQ
        const std::size_t src_sz = (sub <= 2U) ? 1U : ((sub <= 4U) ? 2U : 4U);
        const std::size_t dst_sz =
            (sub == 0U) ? 2U : ((sub == 1U || sub == 3U) ? 4U : 8U);
        const std::size_t count = vec_bytes / dst_sz;
        const std::size_t mem_read_sz = count * src_sz;
        std::array<std::uint8_t, 32> src_buf{};
        if (mod == 3U) {
          std::memcpy(src_buf.data(), regs.ymm[rm_idx].data(), mem_read_sz);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(src_buf.data(), mem_read_sz));
              !rd.has_value()) {
            return std::unexpected(rd.error());
          }
        }
        std::array<std::uint8_t, 32> out{};
        for (std::size_t k = 0; k < count; ++k) {
          std::uint64_t uv = 0;
          std::memcpy(&uv, src_buf.data() + k * src_sz, src_sz);
          if (is_signed) {
            const std::int64_t sv = (src_sz == 1U)
                                        ? static_cast<std::int64_t>(static_cast<std::int8_t>(uv))
                                        : ((src_sz == 2U)
                                               ? static_cast<std::int64_t>(static_cast<std::int16_t>(uv))
                                               : static_cast<std::int64_t>(static_cast<std::int32_t>(uv)));
            uv = static_cast<std::uint64_t>(sv);
          }
          std::memcpy(out.data() + k * dst_sz, &uv, dst_sz);
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 2U && pp == 1U &&
          ((vex_op >= 0x98U && vex_op <= 0x9FU) ||
           (vex_op >= 0xA8U && vex_op <= 0xAFU) ||
           (vex_op >= 0xB8U && vex_op <= 0xBFU))) {
        // FMA3: VFMADD (x8/x9), VFMSUB (xA/xB), VFNMADD (xC/xD), VFNMSUB (xE/xF)
        // Form: 132 (0x9x), 213 (0xAx), 231 (0xBx); scalar when bit 0 == 1, double when rex_w
        const bool is_scalar = (vex_op & 0x01U) != 0U;
        const bool is_f64 = rex_w;
        const std::size_t elem_sz = is_f64 ? 8U : 4U;
        const std::size_t read_sz = is_scalar ? elem_sz : vec_bytes;

        std::array<std::uint8_t, 32> rm_bytes{};
        if (mod == 3U) {
          std::memcpy(rm_bytes.data(), regs.ymm[rm_idx].data(), read_sz);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(rm_bytes.data(), read_sz));
              !rd.has_value()) {
            return std::unexpected(rd.error());
          }
        }

        const std::uint8_t form = (vex_op >> 4U) & 0x0FU;  // 9=132, A=213, B=231
        const std::uint8_t fn = vex_op & 0x0EU;            // 8=MADD, A=MSUB, C=NMADD, E=NMSUB
        const bool neg_prod = (fn == 0x0CU || fn == 0x0EU);
        const bool sub_addend = (fn == 0x0AU || fn == 0x0EU);

        auto pick_src = [&](std::size_t slot) -> const std::uint8_t* {
          // 0 -> reg_idx, 1 -> vvvv, 2 -> rm_bytes
          if (form == 0x9U) {
            return (slot == 0U) ? regs.ymm[reg_idx].data()
                                : ((slot == 1U) ? rm_bytes.data() : regs.ymm[vvvv].data());
          }
          if (form == 0xAU) {
            return (slot == 0U) ? regs.ymm[vvvv].data()
                                : ((slot == 1U) ? regs.ymm[reg_idx].data() : rm_bytes.data());
          }
          return (slot == 0U) ? regs.ymm[vvvv].data()
                              : ((slot == 1U) ? rm_bytes.data() : regs.ymm[reg_idx].data());
        };

        std::array<std::uint8_t, 32> out{};
        if (is_scalar) {
          std::memcpy(out.data(), regs.ymm[reg_idx].data(), 16U);
        }
        const std::size_t count = is_scalar ? 1U : (vec_bytes / elem_sz);
        const std::uint8_t* p0 = pick_src(0U);
        const std::uint8_t* p1 = pick_src(1U);
        const std::uint8_t* p2 = pick_src(2U);
        for (std::size_t k = 0; k < count; ++k) {
          const std::size_t off = k * elem_sz;
          if (is_f64) {
            double a = 0, b = 0, c = 0;
            std::memcpy(&a, p0 + off, 8U);
            std::memcpy(&b, p1 + off, 8U);
            std::memcpy(&c, p2 + off, 8U);
            if (neg_prod) { a = -a; }
            if (sub_addend) { c = -c; }
            const double res = std::fma(a, b, c);
            std::memcpy(out.data() + off, &res, 8U);
          } else {
            float a = 0, b = 0, c = 0;
            std::memcpy(&a, p0 + off, 4U);
            std::memcpy(&b, p1 + off, 4U);
            std::memcpy(&c, p2 + off, 4U);
            if (neg_prod) { a = -a; }
            if (sub_addend) { c = -c; }
            const float res = std::fma(a, b, c);
            std::memcpy(out.data() + off, &res, 4U);
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 2U && vex_op == 0xF5U && pp == 0U) {  // BMI2 BZHI r, r/m, vvvv
        const std::size_t w = rex_w ? 8U : 4U;
        std::uint64_t addr = 0;
        auto val_res = read_rm(modrm, addr, w);
        if (!val_res.has_value()) {
          return std::unexpected(val_res.error());
        }
        const unsigned bits = rex_w ? 64U : 32U;
        const std::uint64_t mask = rex_w ? ~0ULL : 0xFFFFFFFFULL;
        const unsigned idx = static_cast<unsigned>(regs.gpr[vvvv] & 0xFFULL);
        std::uint64_t out = (*val_res) & mask;
        bool cf = false;
        if (idx >= bits) {
          cf = true;
        } else {
          const std::uint64_t keep = (idx == 0U) ? 0ULL : ((1ULL << idx) - 1ULL);
          out &= keep;
        }
        regs.gpr[reg_idx] = out;
        update_flags_logic64(rex_w ? out : static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(out))));
        if (cf) {
          regs.rflags |= 1ULL;
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 2U && vex_op == 0xF7U && pp <= 3U) {
        // BMI2: BEXTR (pp=0), SHLX (pp=1), SARX (pp=2), SHRX (pp=3)
        const std::size_t w = rex_w ? 8U : 4U;
        std::uint64_t addr = 0;
        auto val_res = read_rm(modrm, addr, w);
        if (!val_res.has_value()) {
          return std::unexpected(val_res.error());
        }
        const std::uint64_t mask = rex_w ? ~0ULL : 0xFFFFFFFFULL;
        const std::uint64_t src_v = (*val_res) & mask;
        std::uint64_t out = src_v;
        if (pp == 0U) {  // BEXTR: start=[7:0], len=[15:8]
          const unsigned start = static_cast<unsigned>(regs.gpr[vvvv] & 0xFFULL);
          const unsigned len = static_cast<unsigned>((regs.gpr[vvvv] >> 8U) & 0xFFULL);
          const unsigned max_bits = rex_w ? 64U : 32U;
          if (start >= max_bits || len == 0U) {
            out = 0ULL;
          } else {
            const unsigned eff_len = std::min(len, max_bits - start);
            const std::uint64_t len_mask = (eff_len >= 64U) ? ~0ULL : ((1ULL << eff_len) - 1ULL);
            out = (src_v >> start) & len_mask;
          }
          update_flags_logic64(rex_w ? out : static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(out))));
        } else {
          const std::uint8_t shift = static_cast<std::uint8_t>(regs.gpr[vvvv] & (rex_w ? 63ULL : 31ULL));
          if (pp == 1U) {
            out = (src_v << shift) & mask;
          } else if (pp == 3U) {
            out = (src_v >> shift) & mask;
          } else {
            const std::int64_t sv = rex_w ? static_cast<std::int64_t>(src_v)
                                          : static_cast<std::int64_t>(static_cast<std::int32_t>(src_v));
            out = static_cast<std::uint64_t>(sv >> shift) & mask;
          }
        }
        regs.gpr[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 2U && vex_op == 0xF2U && pp == 0U) {  // BMI1 ANDN r, vvvv, r/m
        const std::size_t w = rex_w ? 8U : 4U;
        std::uint64_t addr = 0;
        auto rhs = read_rm(modrm, addr, w);
        if (!rhs.has_value()) {
          return std::unexpected(rhs.error());
        }
        const std::uint64_t mask = rex_w ? ~0ULL : 0xFFFFFFFFULL;
        const std::uint64_t out = ((~regs.gpr[vvvv]) & (*rhs)) & mask;
        regs.gpr[reg_idx] = out;
        update_flags_logic64(rex_w ? out : static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(out))));
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && vex_op == 0xF0U && pp == 3U) {  // BMI2 RORX r, r/m, imm8
        const std::size_t w = rex_w ? 8U : 4U;
        std::uint64_t addr = 0;
        auto rhs = read_rm(modrm, addr, w, 1U);
        if (!rhs.has_value()) {
          return std::unexpected(rhs.error());
        }
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        const unsigned bits = rex_w ? 64U : 32U;
        const unsigned rot = (*imm_res) & (bits - 1U);
        const std::uint64_t mask = rex_w ? ~0ULL : 0xFFFFFFFFULL;
        const std::uint64_t v = (*rhs) & mask;
        const std::uint64_t out = (rot == 0U) ? v : (((v >> rot) | (v << (bits - rot))) & mask);
        regs.gpr[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (vex_op == 0x51U || vex_op == 0x52U || vex_op == 0x53U)) {
        // VSQRT PS/PD/SS/SD (51), VRSQRT PS/SS (52), VRCP PS/SS (53)
        if (pp == 2U || pp == 3U) {
          const std::size_t elem_sz = (pp == 2U) ? 4U : 8U;
          std::array<std::uint8_t, 8> rhs_b{};
          if (mod == 3U) {
            std::memcpy(rhs_b.data(), regs.ymm[rm_idx].data(), elem_sz);
          } else {
            std::uint64_t addr = 0;
            if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
              return std::unexpected(ok.error());
            }
            if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(rhs_b.data(), elem_sz));
                !rd.has_value()) {
              return std::unexpected(rd.error());
            }
          }
          std::array<std::uint8_t, 32> out{};
          std::memcpy(out.data(), regs.ymm[vvvv].data(), 16U);
          if (pp == 2U) {
            float b = 0.0f;
            std::memcpy(&b, rhs_b.data(), 4U);
            const float res = (vex_op == 0x51U) ? std::sqrt(b)
                              : ((vex_op == 0x52U) ? (1.0f / std::sqrt(b)) : (1.0f / b));
            std::memcpy(out.data(), &res, 4U);
          } else {
            double b = 0.0;
            std::memcpy(&b, rhs_b.data(), 8U);
            const double res = std::sqrt(b);
            std::memcpy(out.data(), &res, 8U);
          }
          regs.ymm[reg_idx] = out;
        } else {
          std::array<std::uint8_t, 32> rhs{};
          if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          std::array<std::uint8_t, 32> out{};
          if (pp == 0U) {
            for (std::size_t off = 0; off < vec_bytes; off += 4U) {
              float b = 0.0f;
              std::memcpy(&b, rhs.data() + off, 4U);
              const float res = (vex_op == 0x51U) ? std::sqrt(b)
                                : ((vex_op == 0x52U) ? (1.0f / std::sqrt(b)) : (1.0f / b));
              std::memcpy(out.data() + off, &res, 4U);
            }
          } else {
            for (std::size_t off = 0; off < vec_bytes; off += 8U) {
              double b = 0.0;
              std::memcpy(&b, rhs.data() + off, 8U);
              const double res = std::sqrt(b);
              std::memcpy(out.data() + off, &res, 8U);
            }
          }
          regs.ymm[reg_idx] = out;
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (pp == 0U || pp == 1U) &&
          (vex_op == 0x12U || vex_op == 0x13U || vex_op == 0x16U || vex_op == 0x17U)) {
        // VMOVLPS/D (0x12/0x13) and VMOVHPS/D (0x16/0x17)
        const bool is_high = (vex_op == 0x16U || vex_op == 0x17U);
        const bool is_store = (vex_op == 0x13U || vex_op == 0x17U);
        if (is_store) {
          std::uint64_t addr = 0;
          if (mod == 3U || !decode_modrm_addr(modrm, addr).has_value()) {
            return std::unexpected(CpuError::UnsupportedOpcode);
          }
          const std::size_t off = is_high ? 8U : 0U;
          if (auto wr = memory.write_bytes(
                  addr, std::span<const std::uint8_t>(regs.ymm[reg_idx].data() + off, 8U));
              !wr.has_value()) {
            return std::unexpected(wr.error());
          }
        } else {
          std::array<std::uint8_t, 32> out{};
          std::memcpy(out.data(), regs.ymm[vvvv].data(), 16U);
          if (mod == 3U) {  // VMOVHLPS / VMOVLHPS
            if (is_high) {
              std::memcpy(out.data() + 8U, regs.ymm[rm_idx].data(), 8U);
            } else {
              std::memcpy(out.data(), regs.ymm[rm_idx].data() + 8U, 8U);
            }
          } else {
            std::uint64_t addr = 0;
            if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
              return std::unexpected(ok.error());
            }
            const std::size_t off = is_high ? 8U : 0U;
            if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(out.data() + off, 8U));
                !rd.has_value()) {
              return std::unexpected(rd.error());
            }
          }
          regs.ymm[reg_idx] = out;
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (vex_op == 0x10U || vex_op == 0x11U) && (pp == 2U || pp == 3U)) {
        // VMOVSS (pp=2) / VMOVSD (pp=3)
        const std::size_t scalar_bytes = (pp == 2U) ? 4U : 8U;
        if (vex_op == 0x10U) {
          if (mod == 3U) {
            std::array<std::uint8_t, 32> out{};
            std::memcpy(out.data(), regs.ymm[vvvv].data(), 16U);
            std::memcpy(out.data(), regs.ymm[rm_idx].data(), scalar_bytes);
            regs.ymm[reg_idx] = out;
          } else {
            std::array<std::uint8_t, 32> out{};
            std::uint64_t addr = 0;
            if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
              return std::unexpected(ok.error());
            }
            if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(out.data(), scalar_bytes));
                !rd.has_value()) {
              return std::unexpected(rd.error());
            }
            regs.ymm[reg_idx] = out;
          }
        } else {
          if (mod == 3U) {
            std::memcpy(regs.ymm[rm_idx].data(), regs.ymm[vvvv].data(), 16U);
            std::memcpy(regs.ymm[rm_idx].data(), regs.ymm[reg_idx].data(), scalar_bytes);
            std::memset(regs.ymm[rm_idx].data() + 16U, 0, 16U);
          } else {
            std::uint64_t addr = 0;
            if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
              return std::unexpected(ok.error());
            }
            if (auto wr = memory.write_bytes(
                    addr, std::span<const std::uint8_t>(regs.ymm[reg_idx].data(), scalar_bytes));
                !wr.has_value()) {
              return std::unexpected(wr.error());
            }
          }
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0x12U && pp == 3U) {  // VMOVDDUP xmm/ymm, xmm/m64/m256
        std::array<std::uint8_t, 32> out{};
        if (vec_bytes == 16U) {
          std::array<std::uint8_t, 8> elem{};
          if (mod == 3U) {
            std::memcpy(elem.data(), regs.ymm[rm_idx].data(), 8U);
          } else {
            std::uint64_t addr = 0;
            if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
              return std::unexpected(ok.error());
            }
            if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(elem.data(), 8U)); !rd.has_value()) {
              return std::unexpected(rd.error());
            }
          }
          std::memcpy(out.data() + 0U, elem.data(), 8U);
          std::memcpy(out.data() + 8U, elem.data(), 8U);
        } else {
          if (auto ok = load_vec_rm(std::span<std::uint8_t>(out.data(), 32U)); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          std::memcpy(out.data() + 8U, out.data() + 0U, 8U);
          std::memcpy(out.data() + 24U, out.data() + 16U, 8U);
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (vex_op == 0x12U || vex_op == 0x16U) && pp == 2U) {  // VMOVSLDUP / VMOVSHDUP
        std::array<std::uint8_t, 32> src{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(src.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        const std::size_t pick = (vex_op == 0x16U) ? 4U : 0U;
        for (std::size_t base = 0; base < vec_bytes; base += 8U) {
          std::memcpy(out.data() + base + 0U, src.data() + base + pick, 4U);
          std::memcpy(out.data() + base + 4U, src.data() + base + pick, 4U);
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (vex_op == 0x10U || vex_op == 0x28U || vex_op == 0x6FU)) {
        // VMOVUPS / VMOVUPD / VMOVAPS / VMOVDQA / VMOVDQU load
        std::array<std::uint8_t, 32> tmp{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(tmp.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        regs.ymm[reg_idx] = tmp;  // Upper 128 bits zeroed automatically when vec_bytes == 16
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (vex_op == 0x11U || vex_op == 0x29U || vex_op == 0x7FU)) {
        // VMOVUPS / VMOVUPD / VMOVAPS / VMOVDQA / VMOVDQU store
        if (mod == 3U) {
          std::memcpy(regs.ymm[rm_idx].data(), regs.ymm[reg_idx].data(), vec_bytes);
          if (vec_bytes == 16U) {
            std::memset(regs.ymm[rm_idx].data() + 16U, 0, 16U);
          }
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto wr = memory.write_bytes(
                  addr, std::span<const std::uint8_t>(regs.ymm[reg_idx].data(), vec_bytes));
              !wr.has_value()) {
            return std::unexpected(wr.error());
          }
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (vex_op == 0x57U || vex_op == 0xEFU ||
                        vex_op == 0x54U || vex_op == 0xDBU ||
                        vex_op == 0x56U || vex_op == 0xEBU)) {
        // VXORPS/D, VPXOR, VANDPS/D, VPAND, VORPS/D, VPOR
        std::array<std::uint8_t, 32> rhs{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        for (std::size_t i = 0; i < vec_bytes; ++i) {
          const std::uint8_t a = regs.ymm[vvvv][i];
          const std::uint8_t b = rhs[i];
          if (vex_op == 0x57U || vex_op == 0xEFU) {
            out[i] = static_cast<std::uint8_t>(a ^ b);
          } else if (vex_op == 0x54U || vex_op == 0xDBU) {
            out[i] = static_cast<std::uint8_t>(a & b);
          } else {
            out[i] = static_cast<std::uint8_t>(a | b);
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0x6EU && pp == 1U) {  // VMOVD / VMOVQ xmm, r/m
        const std::size_t w = rex_w ? 8U : 4U;
        std::uint64_t addr = 0;
        auto val = read_rm(modrm, addr, w);
        if (!val.has_value()) {
          return std::unexpected(val.error());
        }
        regs.ymm[reg_idx].fill(0);
        std::memcpy(regs.ymm[reg_idx].data(), &(*val), w);
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0x7EU && pp == 1U) {  // VMOVD / VMOVQ r/m, xmm
        const std::size_t w = rex_w ? 8U : 4U;
        std::uint64_t val = 0;
        std::memcpy(&val, regs.ymm[reg_idx].data(), w);
        std::uint64_t addr = 0;
        if (mod != 3U) {
          if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
        }
        if (auto wr = write_rm(modrm, addr, val, w); !wr.has_value()) {
          return std::unexpected(wr.error());
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0x7EU && pp == 2U) {  // VMOVQ xmm, xmm/m64
        std::array<std::uint8_t, 32> out{};
        if (mod == 3U) {
          std::memcpy(out.data(), regs.ymm[rm_idx].data(), 8U);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(out.data(), 8U)); !rd.has_value()) {
            return std::unexpected(rd.error());
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0xD6U && pp == 1U) {  // VMOVQ xmm/m64, xmm
        if (mod == 3U) {
          std::array<std::uint8_t, 32> out{};
          std::memcpy(out.data(), regs.ymm[reg_idx].data(), 8U);
          regs.ymm[rm_idx] = out;
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto wr = memory.write_bytes(
                  addr, std::span<const std::uint8_t>(regs.ymm[reg_idx].data(), 8U));
              !wr.has_value()) {
            return std::unexpected(wr.error());
          }
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 2U && (vex_op == 0x18U || vex_op == 0x19U || vex_op == 0x1AU || vex_op == 0x5AU ||
                        vex_op == 0x78U || vex_op == 0x79U || vex_op == 0x58U || vex_op == 0x59U)) {
        // VPBROADCASTB/W/D/Q + VBROADCASTSS/SD/F128/I128
        const std::size_t elem_sz =
            (vex_op == 0x78U) ? 1U
            : (vex_op == 0x79U ? 2U
               : ((vex_op == 0x18U || vex_op == 0x58U) ? 4U
                  : ((vex_op == 0x19U || vex_op == 0x59U) ? 8U : 16U)));
        std::array<std::uint8_t, 16> elem{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(elem.data(), elem_sz)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        regs.ymm[reg_idx].fill(0);
        for (std::size_t off = 0; off < vec_bytes; off += elem_sz) {
          std::memcpy(regs.ymm[reg_idx].data() + off, elem.data(), elem_sz);
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 2U && vex_op == 0x00U && pp == 1U) {  // VPSHUFB
        std::array<std::uint8_t, 32> mask{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(mask.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        for (std::size_t lane = 0; lane < vec_bytes; lane += 16U) {
          for (std::size_t j = 0; j < 16U; ++j) {
            const std::uint8_t m = mask[lane + j];
            out[lane + j] = ((m & 0x80U) != 0U) ? 0U : regs.ymm[vvvv][lane + (m & 0x0FU)];
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && pp == 1U &&
          (vex_op == 0x74U || vex_op == 0x75U || vex_op == 0x76U ||
           vex_op == 0x64U || vex_op == 0x65U || vex_op == 0x66U)) {
        // VPCMPEQB/W/D (74..76) and VPCMPGTB/W/D (64..66)
        std::array<std::uint8_t, 32> rhs{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        const bool is_gt = (vex_op < 0x70U);
        const std::uint8_t sz_code = vex_op & 0x03U;
        const std::size_t elem_sz = (sz_code == 0U) ? 1U : ((sz_code == 1U) ? 2U : 4U);
        std::array<std::uint8_t, 32> out{};
        for (std::size_t i = 0; i < vec_bytes; i += elem_sz) {
          bool res = false;
          if (!is_gt) {
            res = std::memcmp(regs.ymm[vvvv].data() + i, rhs.data() + i, elem_sz) == 0;
          } else if (elem_sz == 1U) {
            res = static_cast<std::int8_t>(regs.ymm[vvvv][i]) > static_cast<std::int8_t>(rhs[i]);
          } else if (elem_sz == 2U) {
            std::int16_t a = 0, b = 0;
            std::memcpy(&a, regs.ymm[vvvv].data() + i, 2U);
            std::memcpy(&b, rhs.data() + i, 2U);
            res = a > b;
          } else {
            std::int32_t a = 0, b = 0;
            std::memcpy(&a, regs.ymm[vvvv].data() + i, 4U);
            std::memcpy(&b, rhs.data() + i, 4U);
            res = a > b;
          }
          std::memset(out.data() + i, res ? 0xFF : 0x00, elem_sz);
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 2U && pp == 1U &&
          (vex_op == 0x40U || vex_op == 0x28U || vex_op == 0x29U || vex_op == 0x37U ||
           (vex_op >= 0x38U && vex_op <= 0x3FU) || (vex_op >= 0x1CU && vex_op <= 0x1EU))) {
        std::array<std::uint8_t, 32> rhs{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        if (vex_op == 0x40U) {  // VPMULLD
          for (std::size_t off = 0; off < vec_bytes; off += 4U) {
            const auto a = read_le<std::int32_t>(regs.ymm[vvvv].data() + off);
            const auto b = read_le<std::int32_t>(rhs.data() + off);
            write_le<std::uint32_t>(out.data() + off, static_cast<std::uint32_t>(static_cast<std::int64_t>(a) * b));
          }
        } else if (vex_op == 0x28U) {  // VPMULDQ
          for (std::size_t off = 0; off < vec_bytes; off += 8U) {
            const auto a = read_le<std::int32_t>(regs.ymm[vvvv].data() + off);
            const auto b = read_le<std::int32_t>(rhs.data() + off);
            write_le<std::int64_t>(out.data() + off, static_cast<std::int64_t>(a) * static_cast<std::int64_t>(b));
          }
        } else if (vex_op == 0x29U || vex_op == 0x37U) {  // VPCMPEQQ / VPCMPGTQ
          for (std::size_t off = 0; off < vec_bytes; off += 8U) {
            const auto a = read_le<std::int64_t>(regs.ymm[vvvv].data() + off);
            const auto b = read_le<std::int64_t>(rhs.data() + off);
            const bool res = (vex_op == 0x29U) ? (a == b) : (a > b);
            write_le<std::uint64_t>(out.data() + off, res ? ~0ULL : 0ULL);
          }
        } else if (vex_op >= 0x38U && vex_op <= 0x3FU) {  // VPMIN*/VPMAX* (SB/SD/UW/UD)
          const bool is_max = (vex_op >= 0x3CU);
          const std::uint8_t mode = vex_op & 0x03U;  // 0:SB, 1:SD, 2:UW, 3:UD
          const std::size_t step_b = (mode == 0U) ? 1U : ((mode == 2U) ? 2U : 4U);
          for (std::size_t off = 0; off < vec_bytes; off += step_b) {
            if (mode == 0U) {
              const auto a = static_cast<std::int8_t>(regs.ymm[vvvv][off]);
              const auto b = static_cast<std::int8_t>(rhs[off]);
              out[off] = static_cast<std::uint8_t>(is_max ? (a > b ? a : b) : (a < b ? a : b));
            } else if (mode == 1U) {
              const auto a = read_le<std::int32_t>(regs.ymm[vvvv].data() + off);
              const auto b = read_le<std::int32_t>(rhs.data() + off);
              write_le<std::int32_t>(out.data() + off, is_max ? (a > b ? a : b) : (a < b ? a : b));
            } else if (mode == 2U) {
              const auto a = read_le<std::uint16_t>(regs.ymm[vvvv].data() + off);
              const auto b = read_le<std::uint16_t>(rhs.data() + off);
              write_le<std::uint16_t>(out.data() + off, is_max ? (a > b ? a : b) : (a < b ? a : b));
            } else {
              const auto a = read_le<std::uint32_t>(regs.ymm[vvvv].data() + off);
              const auto b = read_le<std::uint32_t>(rhs.data() + off);
              write_le<std::uint32_t>(out.data() + off, is_max ? (a > b ? a : b) : (a < b ? a : b));
            }
          }
        } else {  // VPABSB (0x1C), VPABSW (0x1D), VPABSD (0x1E)
          const std::size_t elem_sz = (vex_op == 0x1CU) ? 1U : ((vex_op == 0x1DU) ? 2U : 4U);
          for (std::size_t off = 0; off < vec_bytes; off += elem_sz) {
            if (elem_sz == 1U) {
              const auto v = static_cast<std::int8_t>(rhs[off]);
              out[off] = static_cast<std::uint8_t>(v < 0 ? -static_cast<int>(v) : static_cast<int>(v));
            } else if (elem_sz == 2U) {
              const auto v = read_le<std::int16_t>(rhs.data() + off);
              write_le<std::uint16_t>(out.data() + off,
                                      static_cast<std::uint16_t>(v < 0 ? -static_cast<int>(v) : static_cast<int>(v)));
            } else {
              const auto v = read_le<std::int32_t>(rhs.data() + off);
              write_le<std::uint32_t>(out.data() + off,
                                      static_cast<std::uint32_t>(v < 0 ? -static_cast<std::int64_t>(v) : v));
            }
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && pp == 1U &&
          (vex_op == 0xD5U || vex_op == 0xE4U || vex_op == 0xE5U || vex_op == 0xF4U ||
           vex_op == 0xDAU || vex_op == 0xDEU || vex_op == 0xEAU || vex_op == 0xEEU)) {
        // VPMULLW/VPMULHUW/VPMULHW/VPMULUDQ/VPMINUB/VPMAXUB/VPMINSW/VPMAXSW
        std::array<std::uint8_t, 32> rhs{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        if (vex_op == 0xF4U) {  // VPMULUDQ
          for (std::size_t off = 0; off < vec_bytes; off += 8U) {
            const auto a = read_le<std::uint32_t>(regs.ymm[vvvv].data() + off);
            const auto b = read_le<std::uint32_t>(rhs.data() + off);
            write_le<std::uint64_t>(out.data() + off, static_cast<std::uint64_t>(a) * b);
          }
        } else if (vex_op == 0xDAU || vex_op == 0xDEU) {  // VPMINUB / VPMAXUB
          const bool is_max = (vex_op == 0xDEU);
          for (std::size_t off = 0; off < vec_bytes; ++off) {
            const std::uint8_t a = regs.ymm[vvvv][off], b = rhs[off];
            out[off] = is_max ? (a > b ? a : b) : (a < b ? a : b);
          }
        } else {
          for (std::size_t off = 0; off < vec_bytes; off += 2U) {
            if (vex_op == 0xE4U) {  // VPMULHUW
              const std::uint32_t a = read_le<std::uint16_t>(regs.ymm[vvvv].data() + off);
              const std::uint32_t b = read_le<std::uint16_t>(rhs.data() + off);
              write_le<std::uint16_t>(out.data() + off, static_cast<std::uint16_t>((a * b) >> 16U));
            } else {
              const auto a = read_le<std::int16_t>(regs.ymm[vvvv].data() + off);
              const auto b = read_le<std::int16_t>(rhs.data() + off);
              if (vex_op == 0xD5U) {
                write_le<std::int16_t>(out.data() + off, static_cast<std::int16_t>(a * b));
              } else if (vex_op == 0xE5U) {
                write_le<std::int16_t>(
                    out.data() + off,
                    static_cast<std::int16_t>((static_cast<std::int32_t>(a) * static_cast<std::int32_t>(b)) >> 16));
              } else if (vex_op == 0xEAU) {
                write_le<std::int16_t>(out.data() + off, a < b ? a : b);
              } else {  // 0xEEU VPMAXSW
                write_le<std::int16_t>(out.data() + off, a > b ? a : b);
              }
            }
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0xD7U && pp == 1U && mod == 3U) {  // VPMOVMSKB r32, xmm/ymm
        std::uint32_t m = 0;
        for (std::size_t i = 0; i < vec_bytes; ++i) {
          if ((regs.ymm[rm_idx][i] & 0x80U) != 0U) {
            m |= (1U << i);
          }
        }
        regs.gpr[reg_idx] = m;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 2U && vex_op == 0x17U && pp == 1U) {  // VPTEST xmm/ymm, xmm/ymm/m
        std::array<std::uint8_t, 32> rhs{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        bool zf = true;
        bool cf = true;
        for (std::size_t i = 0; i < vec_bytes; ++i) {
          const std::uint8_t lhs_b = regs.ymm[reg_idx][i];
          const std::uint8_t rhs_b = rhs[i];
          if ((lhs_b & rhs_b) != 0U) {
            zf = false;
          }
          if ((static_cast<std::uint8_t>(~lhs_b) & rhs_b) != 0U) {
            cf = false;
          }
        }
        regs.rflags &= ~((1ULL << 0U) | (1ULL << 2U) | (1ULL << 4U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
        if (zf) {
          regs.rflags |= (1ULL << 6U);
        }
        if (cf) {
          regs.rflags |= (1ULL << 0U);
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U &&
          ((pp == 1U &&
            (vex_op == 0x60U || vex_op == 0x61U || vex_op == 0x62U || vex_op == 0x68U ||
             vex_op == 0x69U || vex_op == 0x6AU || vex_op == 0x6CU || vex_op == 0x6DU)) ||
           ((pp == 0U || pp == 1U) && (vex_op == 0x14U || vex_op == 0x15U)))) {
        // VPUNPCKL/H BW/WD/DQ/QDQ and VUNPCKL/H PS/PD (0x14/0x15)
        std::array<std::uint8_t, 32> rhs{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        const bool is_high = (vex_op == 0x68U || vex_op == 0x69U || vex_op == 0x6AU ||
                              vex_op == 0x6DU || vex_op == 0x15U);
        const std::size_t elem_sz =
            (vex_op == 0x60U || vex_op == 0x68U) ? 1U
            : ((vex_op == 0x61U || vex_op == 0x69U) ? 2U
               : ((vex_op == 0x62U || vex_op == 0x6AU ||
                   ((vex_op == 0x14U || vex_op == 0x15U) && pp == 0U))
                      ? 4U
                      : 8U));
        std::array<std::uint8_t, 32> out{};
        for (std::size_t lane = 0; lane < vec_bytes; lane += 16U) {
          const std::size_t src_base = lane + (is_high ? 8U : 0U);
          const std::size_t pairs = 8U / elem_sz;
          for (std::size_t p = 0; p < pairs; ++p) {
            std::memcpy(out.data() + lane + p * 2U * elem_sz,
                        regs.ymm[vvvv].data() + src_base + p * elem_sz, elem_sz);
            std::memcpy(out.data() + lane + p * 2U * elem_sz + elem_sz,
                        rhs.data() + src_base + p * elem_sz, elem_sz);
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && pp == 1U &&
          (vex_op == 0xF8U || vex_op == 0xF9U || vex_op == 0xFAU || vex_op == 0xFBU ||
           vex_op == 0xFCU || vex_op == 0xFDU || vex_op == 0xFEU || vex_op == 0xD4U)) {
        // VPSUBB/W/D/Q (F8..FB) and VPADDB/W/D/Q (FC..FE, D4)
        std::array<std::uint8_t, 32> rhs{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        const bool is_sub = (vex_op >= 0xF8U && vex_op <= 0xFBU);
        const std::size_t elem_sz =
            (vex_op == 0xF8U || vex_op == 0xFCU) ? 1U
            : ((vex_op == 0xF9U || vex_op == 0xFDU) ? 2U
               : ((vex_op == 0xFAU || vex_op == 0xFEU) ? 4U : 8U));
        std::array<std::uint8_t, 32> out{};
        for (std::size_t i = 0; i < vec_bytes; i += elem_sz) {
          std::uint64_t a = 0;
          std::uint64_t b = 0;
          std::memcpy(&a, regs.ymm[vvvv].data() + i, elem_sz);
          std::memcpy(&b, rhs.data() + i, elem_sz);
          const std::uint64_t res = is_sub ? (a - b) : (a + b);
          std::memcpy(out.data() + i, &res, elem_sz);
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (pp == 0U || pp == 1U) &&
          (vex_op == 0x58U || vex_op == 0x59U || vex_op == 0x5CU || vex_op == 0x5EU ||
           vex_op == 0x7CU || vex_op == 0x7DU)) {
        // Packed FP: VADDPS/D (58), VMULPS/D (59), VSUBPS/D (5C), VDIVPS/D (5E), VHADDPS/D (7C), VHSUBPS/D (7D)
        std::array<std::uint8_t, 32> rhs{};
        if (auto ok = load_vec_rm(std::span<std::uint8_t>(rhs.data(), vec_bytes)); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        auto apply_f32 = [&](float a, float b) -> float {
          if (vex_op == 0x58U || vex_op == 0x7CU) { return a + b; }
          if (vex_op == 0x5CU || vex_op == 0x7DU) { return a - b; }
          if (vex_op == 0x59U) { return a * b; }
          return a / b;
        };
        auto apply_f64 = [&](double a, double b) -> double {
          if (vex_op == 0x58U || vex_op == 0x7CU) { return a + b; }
          if (vex_op == 0x5CU || vex_op == 0x7DU) { return a - b; }
          if (vex_op == 0x59U) { return a * b; }
          return a / b;
        };
        if (vex_op == 0x7CU || vex_op == 0x7DU) {
          for (std::size_t lane = 0; lane < vec_bytes; lane += 16U) {
            if (pp == 1U) {
              double a0 = 0, a1 = 0, b0 = 0, b1 = 0;
              std::memcpy(&a0, regs.ymm[vvvv].data() + lane + 0U, 8U);
              std::memcpy(&a1, regs.ymm[vvvv].data() + lane + 8U, 8U);
              std::memcpy(&b0, rhs.data() + lane + 0U, 8U);
              std::memcpy(&b1, rhs.data() + lane + 8U, 8U);
              const double r0 = apply_f64(a0, a1);
              const double r1 = apply_f64(b0, b1);
              std::memcpy(out.data() + lane + 0U, &r0, 8U);
              std::memcpy(out.data() + lane + 8U, &r1, 8U);
            } else {
              for (std::size_t k = 0; k < 2U; ++k) {
                float a0 = 0, a1 = 0, b0 = 0, b1 = 0;
                std::memcpy(&a0, regs.ymm[vvvv].data() + lane + k * 8U, 4U);
                std::memcpy(&a1, regs.ymm[vvvv].data() + lane + k * 8U + 4U, 4U);
                std::memcpy(&b0, rhs.data() + lane + k * 8U, 4U);
                std::memcpy(&b1, rhs.data() + lane + k * 8U + 4U, 4U);
                const float ra = apply_f32(a0, a1);
                const float rb = apply_f32(b0, b1);
                std::memcpy(out.data() + lane + k * 4U, &ra, 4U);
                std::memcpy(out.data() + lane + 8U + k * 4U, &rb, 4U);
              }
            }
          }
        } else if (pp == 0U) {
          for (std::size_t off = 0; off < vec_bytes; off += 4U) {
            float a = 0, b = 0;
            std::memcpy(&a, regs.ymm[vvvv].data() + off, 4U);
            std::memcpy(&b, rhs.data() + off, 4U);
            const float r = apply_f32(a, b);
            std::memcpy(out.data() + off, &r, 4U);
          }
        } else {
          for (std::size_t off = 0; off < vec_bytes; off += 8U) {
            double a = 0, b = 0;
            std::memcpy(&a, regs.ymm[vvvv].data() + off, 8U);
            std::memcpy(&b, rhs.data() + off, 8U);
            const double r = apply_f64(a, b);
            std::memcpy(out.data() + off, &r, 8U);
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (pp == 2U || pp == 3U) &&
          (vex_op == 0x2AU || vex_op == 0x2CU || vex_op == 0x2DU)) {
        // VCVTSI2SS/D (2A), VCVTTSS/D2SI (2C), VCVTSS/D2SI (2D)
        if (vex_op == 0x2AU) {
          const std::size_t int_w = rex_w ? 8U : 4U;
          std::uint64_t addr = 0;
          auto val_res = read_rm(modrm, addr, int_w);
          if (!val_res.has_value()) {
            return std::unexpected(val_res.error());
          }
          const std::int64_t sv = rex_w ? static_cast<std::int64_t>(*val_res)
                                        : static_cast<std::int64_t>(static_cast<std::int32_t>(*val_res));
          std::array<std::uint8_t, 32> out{};
          std::memcpy(out.data(), regs.ymm[vvvv].data(), 16U);
          if (pp == 2U) {
            const float f = static_cast<float>(sv);
            std::memcpy(out.data(), &f, 4U);
          } else {
            const double d = static_cast<double>(sv);
            std::memcpy(out.data(), &d, 8U);
          }
          regs.ymm[reg_idx] = out;
        } else {
          const std::size_t fp_w = (pp == 2U) ? 4U : 8U;
          std::array<std::uint8_t, 8> fp_bytes{};
          if (mod == 3U) {
            std::memcpy(fp_bytes.data(), regs.ymm[rm_idx].data(), fp_w);
          } else {
            std::uint64_t addr = 0;
            if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
              return std::unexpected(ok.error());
            }
            if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(fp_bytes.data(), fp_w));
                !rd.has_value()) {
              return std::unexpected(rd.error());
            }
          }
          double dv = 0.0;
          if (pp == 2U) {
            float fv = 0.0f;
            std::memcpy(&fv, fp_bytes.data(), 4U);
            dv = static_cast<double>(fv);
          } else {
            std::memcpy(&dv, fp_bytes.data(), 8U);
          }
          if (rex_w) {
            regs.gpr[reg_idx] = static_cast<std::uint64_t>(static_cast<std::int64_t>(dv));
          } else {
            regs.gpr[reg_idx] = static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(dv)));
          }
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && (pp == 2U || pp == 3U) &&
          (vex_op == 0x58U || vex_op == 0x59U || vex_op == 0x5AU || vex_op == 0x5CU || vex_op == 0x5EU)) {
        // Scalar FP: VADDSS/SD (58), VMULSS/SD (59), VCVTSS2SD/VCVTSD2SS (5A), VSUBSS/SD (5C), VDIVSS/SD (5E)
        const std::size_t elem_sz = (pp == 2U) ? 4U : 8U;
        std::array<std::uint8_t, 8> rhs_bytes{};
        if (mod == 3U) {
          std::memcpy(rhs_bytes.data(), regs.ymm[rm_idx].data(), elem_sz);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(rhs_bytes.data(), elem_sz));
              !rd.has_value()) {
            return std::unexpected(rd.error());
          }
        }
        std::array<std::uint8_t, 32> out{};
        std::memcpy(out.data(), regs.ymm[vvvv].data(), 16U);
        if (pp == 2U) {
          float a = 0.0f;
          float b = 0.0f;
          std::memcpy(&a, regs.ymm[vvvv].data(), 4U);
          std::memcpy(&b, rhs_bytes.data(), 4U);
          if (vex_op == 0x5AU) {
            const double d = static_cast<double>(b);
            std::memcpy(out.data(), &d, 8U);
          } else {
            const float res = (vex_op == 0x58U) ? (a + b)
                              : ((vex_op == 0x5CU) ? (a - b) : ((vex_op == 0x59U) ? (a * b) : (a / b)));
            std::memcpy(out.data(), &res, 4U);
          }
        } else {
          double a = 0.0;
          double b = 0.0;
          std::memcpy(&a, regs.ymm[vvvv].data(), 8U);
          std::memcpy(&b, rhs_bytes.data(), 8U);
          if (vex_op == 0x5AU) {
            const float f = static_cast<float>(b);
            std::memcpy(out.data(), &f, 4U);
          } else {
            const double res = (vex_op == 0x58U) ? (a + b)
                               : ((vex_op == 0x5CU) ? (a - b) : ((vex_op == 0x59U) ? (a * b) : (a / b)));
            std::memcpy(out.data(), &res, 8U);
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && pp == 1U &&
          (vex_op == 0x71U || vex_op == 0x72U || vex_op == 0x73U) && mod == 3U) {
        // Vector shift by imm8: dst = vvvv, src = rm_idx
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        const std::uint8_t subop = (modrm >> 3U) & 0x7U;
        const std::uint8_t count = *imm_res;
        std::array<std::uint8_t, 32> out{};
        if (vex_op == 0x73U && (subop == 3U || subop == 7U)) {  // VPSRLDQ / VPSLLDQ (per 128-bit lane)
          const std::size_t bytes_shift = std::min<std::size_t>(count, 16U);
          for (std::size_t lane = 0; lane < vec_bytes; lane += 16U) {
            if (bytes_shift < 16U) {
              if (subop == 7U) {  // LL
                std::memcpy(out.data() + lane + bytes_shift,
                            regs.ymm[rm_idx].data() + lane, 16U - bytes_shift);
              } else {  // RL
                std::memcpy(out.data() + lane,
                            regs.ymm[rm_idx].data() + lane + bytes_shift, 16U - bytes_shift);
              }
            }
          }
        } else {
          const std::size_t elem_sz = (vex_op == 0x71U) ? 2U : ((vex_op == 0x72U) ? 4U : 8U);
          const unsigned bits = static_cast<unsigned>(elem_sz * 8U);
          for (std::size_t off = 0; off < vec_bytes; off += elem_sz) {
            std::uint64_t val = 0;
            std::memcpy(&val, regs.ymm[rm_idx].data() + off, elem_sz);
            std::uint64_t res = 0;
            if (count < bits) {
              if (subop == 6U) {  // SLL
                res = val << count;
              } else if (subop == 2U) {  // SRL
                res = val >> count;
              } else if (subop == 4U && elem_sz != 8U) {  // SRA
                const std::int64_t sv =
                    (elem_sz == 2U) ? static_cast<std::int64_t>(static_cast<std::int16_t>(val))
                                    : static_cast<std::int64_t>(static_cast<std::int32_t>(val));
                res = static_cast<std::uint64_t>(sv >> count);
              } else {
                return std::unexpected(CpuError::UnsupportedOpcode);
              }
            } else if (subop == 4U && elem_sz != 8U) {
              const std::int64_t sv =
                  (elem_sz == 2U) ? static_cast<std::int64_t>(static_cast<std::int16_t>(val))
                                  : static_cast<std::int64_t>(static_cast<std::int32_t>(val));
              res = (sv < 0) ? ~0ULL : 0ULL;
            }
            std::memcpy(out.data() + off, &res, elem_sz);
          }
        }
        regs.ymm[vvvv] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0x70U && (pp == 1U || pp == 2U || pp == 3U)) {
        // VPSHUFD (pp=1), VPSHUFHW (pp=2), VPSHUFLW (pp=3)
        std::array<std::uint8_t, 32> src{};
        if (mod == 3U) {
          std::memcpy(src.data(), regs.ymm[rm_idx].data(), vec_bytes);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(src.data(), vec_bytes)); !rd.has_value()) {
            return std::unexpected(rd.error());
          }
        }
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        const std::uint8_t ord = *imm_res;
        std::array<std::uint8_t, 32> out{};
        for (std::size_t lane = 0; lane < vec_bytes; lane += 16U) {
          if (pp == 1U) {  // VPSHUFD: 4 x 32-bit dwords
            for (std::size_t d = 0; d < 4U; ++d) {
              const std::size_t s = (ord >> (d * 2U)) & 0x3U;
              std::memcpy(out.data() + lane + d * 4U, src.data() + lane + s * 4U, 4U);
            }
          } else if (pp == 2U) {  // VPSHUFHW: copy low 64 bits, shuffle high 4 x 16-bit
            std::memcpy(out.data() + lane, src.data() + lane, 8U);
            for (std::size_t w = 0; w < 4U; ++w) {
              const std::size_t s = (ord >> (w * 2U)) & 0x3U;
              std::memcpy(out.data() + lane + 8U + w * 2U, src.data() + lane + 8U + s * 2U, 2U);
            }
          } else {  // VPSHUFLW: shuffle low 4 x 16-bit, copy high 64 bits
            for (std::size_t w = 0; w < 4U; ++w) {
              const std::size_t s = (ord >> (w * 2U)) & 0x3U;
              std::memcpy(out.data() + lane + w * 2U, src.data() + lane + s * 2U, 2U);
            }
            std::memcpy(out.data() + lane + 8U, src.data() + lane + 8U, 8U);
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0xC6U && (pp == 0U || pp == 1U)) {  // VSHUFPS (pp=0) / VSHUFPD (pp=1), imm8
        std::array<std::uint8_t, 32> rhs{};
        if (mod == 3U) {
          std::memcpy(rhs.data(), regs.ymm[rm_idx].data(), vec_bytes);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(rhs.data(), vec_bytes)); !rd.has_value()) {
            return std::unexpected(rd.error());
          }
        }
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        const std::uint8_t imm8 = *imm_res;
        std::array<std::uint8_t, 32> out{};
        for (std::size_t lane = 0; lane < vec_bytes; lane += 16U) {
          if (pp == 0U) {
            for (std::size_t i = 0; i < 2U; ++i) {
              const std::size_t s = (imm8 >> (i * 2U)) & 0x3U;
              std::memcpy(out.data() + lane + i * 4U, regs.ymm[vvvv].data() + lane + s * 4U, 4U);
            }
            for (std::size_t i = 2U; i < 4U; ++i) {
              const std::size_t s = (imm8 >> (i * 2U)) & 0x3U;
              std::memcpy(out.data() + lane + i * 4U, rhs.data() + lane + s * 4U, 4U);
            }
          } else {
            const std::size_t s0 = ((imm8 >> (lane == 0U ? 0U : 2U)) & 1U) * 8U;
            const std::size_t s1 = ((imm8 >> (lane == 0U ? 1U : 3U)) & 1U) * 8U;
            std::memcpy(out.data() + lane + 0U, regs.ymm[vvvv].data() + lane + s0, 8U);
            std::memcpy(out.data() + lane + 8U, rhs.data() + lane + s1, 8U);
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 1U && vex_op == 0xC4U && pp == 1U) {  // VPINSRW xmm, xmm, r32/m16, imm8
        std::uint16_t val = 0;
        if (mod == 3U) {
          val = static_cast<std::uint16_t>(regs.gpr[rm_idx] & 0xFFFFU);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          auto v = memory.read_u16(addr);
          if (!v.has_value()) {
            return std::unexpected(v.error());
          }
          val = *v;
        }
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        const std::size_t lane = static_cast<std::size_t>(*imm_res) & 7U;
        regs.ymm[reg_idx] = regs.ymm[vvvv];
        std::memset(regs.ymm[reg_idx].data() + 16U, 0, 16U);
        std::memcpy(regs.ymm[reg_idx].data() + lane * 2U, &val, 2U);
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && pp == 1U &&
          (vex_op == 0x18U || vex_op == 0x19U || vex_op == 0x38U || vex_op == 0x39U)) {
        // VINSERTF128/I128 (0x18/0x38) and VEXTRACTF128/I128 (0x19/0x39), imm8
        const bool is_extract = (vex_op == 0x19U || vex_op == 0x39U);
        if (is_extract) {
          std::uint64_t addr = 0;
          if (mod != 3U) {
            if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
              return std::unexpected(ok.error());
            }
          }
          auto imm_res = fetch_u8(cursor);
          if (!imm_res.has_value()) {
            return std::unexpected(imm_res.error());
          }
          const std::size_t off = ((*imm_res) & 1U) * 16U;
          if (mod == 3U) {
            std::array<std::uint8_t, 32> out{};
            std::memcpy(out.data(), regs.ymm[reg_idx].data() + off, 16U);
            regs.ymm[rm_idx] = out;
          } else {
            if (auto wr = memory.write_bytes(
                    addr, std::span<const std::uint8_t>(regs.ymm[reg_idx].data() + off, 16U));
                !wr.has_value()) {
              return std::unexpected(wr.error());
            }
          }
        } else {
          std::array<std::uint8_t, 16> lane_src{};
          if (mod == 3U) {
            std::memcpy(lane_src.data(), regs.ymm[rm_idx].data(), 16U);
          } else {
            std::uint64_t addr = 0;
            if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
              return std::unexpected(ok.error());
            }
            if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(lane_src.data(), 16U));
                !rd.has_value()) {
              return std::unexpected(rd.error());
            }
          }
          auto imm_res = fetch_u8(cursor);
          if (!imm_res.has_value()) {
            return std::unexpected(imm_res.error());
          }
          const std::size_t off = ((*imm_res) & 1U) * 16U;
          regs.ymm[reg_idx] = regs.ymm[vvvv];
          std::memcpy(regs.ymm[reg_idx].data() + off, lane_src.data(), 16U);
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && vex_op == 0x21U && pp == 1U) {  // VINSERTPS xmm1, xmm2, xmm3/m32, imm8
        std::array<std::uint8_t, 16> src2{};
        std::memcpy(src2.data(), regs.ymm[vvvv].data(), 16U);
        std::uint32_t sel_u32 = 0;
        std::uint64_t addr = 0;
        if (mod != 3U) {
          if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
        }
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        const std::uint8_t imm8 = *imm_res;
        if (mod == 3U) {
          const std::size_t count_s = (imm8 >> 6U) & 0x3U;
          std::memcpy(&sel_u32, regs.ymm[rm_idx].data() + count_s * 4U, 4U);
        } else {
          auto v = memory.read_u32(addr);
          if (!v.has_value()) {
            return std::unexpected(v.error());
          }
          sel_u32 = *v;
        }
        const std::size_t count_d = (imm8 >> 4U) & 0x3U;
        std::memcpy(src2.data() + count_d * 4U, &sel_u32, 4U);
        for (std::size_t k = 0; k < 4U; ++k) {
          if (((imm8 >> k) & 1U) != 0U) {
            std::memset(src2.data() + k * 4U, 0, 4U);
          }
        }
        regs.ymm[reg_idx].fill(0);
        std::memcpy(regs.ymm[reg_idx].data(), src2.data(), 16U);
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && (vex_op == 0x20U || vex_op == 0x22U) && pp == 1U) {
        // VPINSRB (0x20) / VPINSRD (0x22, W=0) / VPINSRQ (0x22, W=1)
        const std::size_t elem_w = (vex_op == 0x20U) ? 1U : (rex_w ? 8U : 4U);
        const std::size_t rm_w = (vex_op == 0x20U) ? 4U : elem_w;
        std::uint64_t val = 0;
        if (mod == 3U) {
          val = regs.gpr[rm_idx];
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (elem_w == 1U) {
            auto v = memory.read_u8(addr);
            if (!v.has_value()) { return std::unexpected(v.error()); }
            val = *v;
          } else if (elem_w == 4U) {
            auto v = memory.read_u32(addr);
            if (!v.has_value()) { return std::unexpected(v.error()); }
            val = *v;
          } else {
            auto v = memory.read_u64(addr);
            if (!v.has_value()) { return std::unexpected(v.error()); }
            val = *v;
          }
        }
        (void)rm_w;
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        const std::size_t lane = static_cast<std::size_t>(*imm_res) & ((16U / elem_w) - 1U);
        regs.ymm[reg_idx] = regs.ymm[vvvv];
        std::memset(regs.ymm[reg_idx].data() + 16U, 0, 16U);
        std::memcpy(regs.ymm[reg_idx].data() + lane * elem_w, &val, elem_w);
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && vex_op == 0x63U && pp == 1U) {  // VPCMPISTRI xmm1, xmm2/m128, imm8
        std::array<std::uint8_t, 16> lhs_b{};
        std::array<std::uint8_t, 16> rhs_b{};
        std::memcpy(lhs_b.data(), regs.ymm[reg_idx].data(), 16U);
        if (mod == 3U) {
          std::memcpy(rhs_b.data(), regs.ymm[rm_idx].data(), 16U);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(rhs_b.data(), 16U)); !rd.has_value()) {
            return std::unexpected(rd.error());
          }
        }
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        const std::uint8_t imm8 = *imm_res;
        const bool is_word = (imm8 & 0x01U) != 0U;
        const bool is_signed = (imm8 & 0x02U) != 0U;
        const std::uint8_t agg = (imm8 >> 2U) & 0x03U;
        const std::uint8_t pol = (imm8 >> 4U) & 0x03U;
        const bool msb_index = (imm8 & 0x40U) != 0U;
        const std::uint32_t max_elems = is_word ? 8U : 16U;

        auto get_elem = [&](const std::array<std::uint8_t, 16>& buf, std::uint32_t idx) -> std::int32_t {
          if (is_word) {
            const std::uint16_t v = static_cast<std::uint16_t>(buf[idx * 2U]) |
                                    (static_cast<std::uint16_t>(buf[idx * 2U + 1U]) << 8U);
            return is_signed ? static_cast<std::int32_t>(static_cast<std::int16_t>(v))
                             : static_cast<std::int32_t>(v);
          }
          const std::uint8_t v = buf[idx];
          return is_signed ? static_cast<std::int32_t>(static_cast<std::int8_t>(v))
                           : static_cast<std::int32_t>(v);
        };

        std::uint32_t len1 = 0;
        while (len1 < max_elems && get_elem(lhs_b, len1) != 0) {
          ++len1;
        }
        std::uint32_t len2 = 0;
        while (len2 < max_elems && get_elem(rhs_b, len2) != 0) {
          ++len2;
        }

        std::uint32_t int_res1 = 0;
        for (std::uint32_t j = 0; j < max_elems; ++j) {
          const bool j_valid = j < len2;
          bool bit = false;
          if (agg == 0U) {  // Equal any
            if (j_valid) {
              const auto rv = get_elem(rhs_b, j);
              for (std::uint32_t i = 0; i < len1; ++i) {
                if (get_elem(lhs_b, i) == rv) {
                  bit = true;
                  break;
                }
              }
            }
          } else if (agg == 1U) {  // Ranges
            if (j_valid) {
              const auto rv = get_elem(rhs_b, j);
              for (std::uint32_t i = 0; i + 1U < len1; i += 2U) {
                if (rv >= get_elem(lhs_b, i) && rv <= get_elem(lhs_b, i + 1U)) {
                  bit = true;
                  break;
                }
              }
            }
          } else if (agg == 2U) {  // Equal each
            const bool i_valid = j < len1;
            if (!i_valid && !j_valid) {
              bit = true;
            } else if (i_valid && j_valid && get_elem(lhs_b, j) == get_elem(rhs_b, j)) {
              bit = true;
            }
          } else {  // Equal ordered
            if (j_valid) {
              bit = true;
              for (std::uint32_t i = 0; i < len1; ++i) {
                if (j + i >= len2) {
                  bit = false;
                  break;
                }
                if (get_elem(lhs_b, i) != get_elem(rhs_b, j + i)) {
                  bit = false;
                  break;
                }
              }
            } else if (len1 == 0U) {
              bit = true;
            }
          }
          if (bit) {
            int_res1 |= (1U << j);
          }
        }

        const std::uint32_t all_mask = (1U << max_elems) - 1U;
        const std::uint32_t valid2_mask = (len2 == max_elems) ? all_mask : ((1U << len2) - 1U);
        std::uint32_t int_res2 = int_res1;
        if (pol == 1U) {
          int_res2 = (~int_res1) & all_mask;
        } else if (pol == 3U) {
          int_res2 = (int_res1 ^ valid2_mask) & all_mask;
        }

        std::uint32_t out_idx = max_elems;
        if (int_res2 != 0U) {
          if (msb_index) {
            for (std::uint32_t b = max_elems; b > 0U; --b) {
              if ((int_res2 & (1U << (b - 1U))) != 0U) {
                out_idx = b - 1U;
                break;
              }
            }
          } else {
            for (std::uint32_t b = 0U; b < max_elems; ++b) {
              if ((int_res2 & (1U << b)) != 0U) {
                out_idx = b;
                break;
              }
            }
          }
        }
        regs.gpr[RCX] = out_idx;
        regs.rflags &= ~((1ULL << 0U) | (1ULL << 2U) | (1ULL << 4U) | (1ULL << 6U) | (1ULL << 7U) | (1ULL << 11U));
        if (int_res2 != 0U) {
          regs.rflags |= (1ULL << 0U);  // CF
        }
        if (len2 < max_elems) {
          regs.rflags |= (1ULL << 6U);  // ZF
        }
        if (len1 < max_elems) {
          regs.rflags |= (1ULL << 7U);  // SF
        }
        if ((int_res2 & 1U) != 0U) {
          regs.rflags |= (1ULL << 11U);  // OF
        }
        regs.rip = cursor;
        return HaltReason::Running;
      }

      auto load_vec_rm_imm8 = [&](std::array<std::uint8_t, 32>& out_rhs,
                                  std::uint8_t& out_imm8) -> std::expected<void, CpuError> {
        if (mod == 3U) {
          std::memcpy(out_rhs.data(), regs.ymm[rm_idx].data(), vec_bytes);
        } else {
          std::uint64_t addr = 0;
          if (auto ok = decode_modrm_addr(modrm, addr, 1U); !ok.has_value()) {
            return std::unexpected(ok.error());
          }
          if (auto rd = memory.read_bytes(addr, std::span<std::uint8_t>(out_rhs.data(), vec_bytes)); !rd.has_value()) {
            return std::unexpected(rd.error());
          }
        }
        auto imm_res = fetch_u8(cursor);
        if (!imm_res.has_value()) {
          return std::unexpected(imm_res.error());
        }
        out_imm8 = *imm_res;
        return {};
      };

      if (map == 3U && pp == 1U && (vex_op == 0x4AU || vex_op == 0x4BU || vex_op == 0x4CU)) {
        // VBLENDVPS (0x4A), VBLENDVPD (0x4B), VPBLENDVB (0x4C)
        std::array<std::uint8_t, 32> rhs{};
        std::uint8_t imm8 = 0;
        if (auto ok = load_vec_rm_imm8(rhs, imm8); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        const std::uint8_t mask_reg = (imm8 >> 4U) & 0x0FU;
        const std::size_t elem_sz = (vex_op == 0x4AU) ? 4U : ((vex_op == 0x4BU) ? 8U : 1U);
        std::array<std::uint8_t, 32> out{};
        for (std::size_t off = 0; off < vec_bytes; off += elem_sz) {
          const bool take_rhs = (regs.ymm[mask_reg][off + elem_sz - 1U] & 0x80U) != 0U;
          const std::uint8_t* src = take_rhs ? (rhs.data() + off) : (regs.ymm[vvvv].data() + off);
          std::memcpy(out.data() + off, src, elem_sz);
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && pp == 1U &&
          ((vex_op == 0x02U && !rex_w) || vex_op == 0x0CU || vex_op == 0x0DU || vex_op == 0x0EU)) {
        // VPBLENDD (0x02), VBLENDPS (0x0C), VBLENDPD (0x0D), VPBLENDW (0x0E)
        std::array<std::uint8_t, 32> rhs{};
        std::uint8_t imm8 = 0;
        if (auto ok = load_vec_rm_imm8(rhs, imm8); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        const std::size_t elem_sz = (vex_op == 0x0DU) ? 8U : ((vex_op == 0x0EU) ? 2U : 4U);
        std::array<std::uint8_t, 32> out{};
        for (std::size_t off = 0; off < vec_bytes; off += elem_sz) {
          const std::size_t bit_idx = (vex_op == 0x0EU) ? ((off % 16U) / 2U) : (off / elem_sz);
          const bool take_rhs = ((imm8 >> bit_idx) & 1U) != 0U;
          const std::uint8_t* src = take_rhs ? (rhs.data() + off) : (regs.ymm[vvvv].data() + off);
          std::memcpy(out.data() + off, src, elem_sz);
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && pp == 1U && vex_op == 0x0FU) {  // VPALIGNR ymm1, ymm2, ymm3/m, imm8
        std::array<std::uint8_t, 32> rhs{};
        std::uint8_t imm8 = 0;
        if (auto ok = load_vec_rm_imm8(rhs, imm8); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        for (std::size_t lane = 0; lane < vec_bytes; lane += 16U) {
          std::array<std::uint8_t, 32> concat{};
          std::memcpy(concat.data(), rhs.data() + lane, 16U);
          std::memcpy(concat.data() + 16U, regs.ymm[vvvv].data() + lane, 16U);
          for (std::size_t i = 0; i < 16U; ++i) {
            const std::size_t idx = static_cast<std::size_t>(imm8) + i;
            out[lane + i] = (idx < 32U) ? concat[idx] : 0U;
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && pp == 1U && vec_bytes == 32U && (vex_op == 0x06U || vex_op == 0x46U)) {
        // VPERM2F128 (0x06) / VPERM2I128 (0x46)
        std::array<std::uint8_t, 32> rhs{};
        std::uint8_t imm8 = 0;
        if (auto ok = load_vec_rm_imm8(rhs, imm8); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        for (std::size_t lane_idx = 0; lane_idx < 2U; ++lane_idx) {
          const std::uint8_t ctrl = (imm8 >> (lane_idx * 4U)) & 0x0FU;
          if ((ctrl & 0x08U) == 0U) {
            const std::uint8_t sel = ctrl & 0x03U;
            const std::uint8_t* src = (sel < 2U) ? (regs.ymm[vvvv].data() + sel * 16U)
                                                 : (rhs.data() + (sel - 2U) * 16U);
            std::memcpy(out.data() + lane_idx * 16U, src, 16U);
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && pp == 1U && rex_w && vec_bytes == 32U && (vex_op == 0x00U || vex_op == 0x01U)) {
        // VPERMQ (0x00) / VPERMPD (0x01) ymm1, ymm2/m256, imm8
        std::array<std::uint8_t, 32> rhs{};
        std::uint8_t imm8 = 0;
        if (auto ok = load_vec_rm_imm8(rhs, imm8); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        for (std::size_t k = 0; k < 4U; ++k) {
          const std::size_t src_q = (imm8 >> (k * 2U)) & 0x3U;
          std::memcpy(out.data() + k * 8U, rhs.data() + src_q * 8U, 8U);
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      if (map == 3U && pp == 1U && !rex_w && (vex_op == 0x04U || vex_op == 0x05U)) {
        // VPERMILPS (0x04) / VPERMILPD (0x05) imm8
        std::array<std::uint8_t, 32> rhs{};
        std::uint8_t imm8 = 0;
        if (auto ok = load_vec_rm_imm8(rhs, imm8); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        std::array<std::uint8_t, 32> out{};
        for (std::size_t lane = 0; lane < vec_bytes; lane += 16U) {
          if (vex_op == 0x04U) {
            for (std::size_t k = 0; k < 4U; ++k) {
              const std::size_t s = (imm8 >> (k * 2U)) & 0x3U;
              std::memcpy(out.data() + lane + k * 4U, rhs.data() + lane + s * 4U, 4U);
            }
          } else {
            for (std::size_t k = 0; k < 2U; ++k) {
              const std::size_t s = (imm8 >> ((lane / 8U) + k)) & 0x1U;
              std::memcpy(out.data() + lane + k * 8U, rhs.data() + lane + s * 8U, 8U);
            }
          }
        }
        regs.ymm[reg_idx] = out;
        regs.rip = cursor;
        return HaltReason::Running;
      }

      return std::unexpected(CpuError::UnsupportedOpcode);
    }

    case 0x04U: case 0x0CU: case 0x24U: case 0x2CU: case 0x34U: case 0x3CU: {
      // ADD/OR/AND/SUB/XOR/CMP al, imm8
      auto imm_res = fetch_u8(cursor);
      if (!imm_res.has_value()) {
        return std::unexpected(imm_res.error());
      }
      const std::uint64_t lhs = regs.gpr[RAX] & 0xFFULL;
      const std::uint64_t rhs = *imm_res;
      std::uint64_t out = lhs;
      bool write_al = true;
      if (op == 0x04U) {
        out = (lhs + rhs) & 0xFFULL;
        update_flags_add64(lhs, rhs, out);
      } else if (op == 0x0CU) {
        out = (lhs | rhs) & 0xFFULL;
        update_flags_logic64(out);
      } else if (op == 0x24U) {
        out = (lhs & rhs) & 0xFFULL;
        update_flags_logic64(out);
      } else if (op == 0x2CU) {
        out = (lhs - rhs) & 0xFFULL;
        update_flags_sub64(lhs, rhs, out);
      } else if (op == 0x34U) {
        out = (lhs ^ rhs) & 0xFFULL;
        update_flags_logic64(out);
      } else {  // 0x3CU CMP
        update_flags_sub64(lhs, rhs, (lhs - rhs) & 0xFFULL);
        write_al = false;
      }
      if (write_al) {
        regs.gpr[RAX] = (regs.gpr[RAX] & ~0xFFULL) | out;
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x05U: case 0x0DU: case 0x25U: case 0x2DU: case 0x35U: case 0x3DU: {
      // ADD/OR/AND/SUB/XOR/CMP rax/eax/ax, imm16/32
      std::uint64_t imm = 0;
      if (op_width == 2U) {
        auto v = fetch_u16(cursor);
        if (!v.has_value()) {
          return std::unexpected(v.error());
        }
        imm = *v;
      } else {
        auto v = fetch_u32(cursor);
        if (!v.has_value()) {
          return std::unexpected(v.error());
        }
        imm = rex_w ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(*v)))
                    : static_cast<std::uint64_t>(*v);
      }
      const std::uint64_t mask = (op_width == 8U) ? ~0ULL : ((1ULL << (op_width * 8U)) - 1ULL);
      const std::uint64_t lhs = regs.gpr[RAX] & mask;
      const std::uint64_t rhs = imm & mask;
      std::uint64_t out = lhs;
      bool write_ax = true;
      if (op == 0x05U) {
        out = (lhs + rhs) & mask;
        update_flags_add64(lhs, rhs, out);
      } else if (op == 0x0DU) {
        out = (lhs | rhs) & mask;
        update_flags_logic64(out);
      } else if (op == 0x25U) {
        out = (lhs & rhs) & mask;
        update_flags_logic64(out);
      } else if (op == 0x2DU) {
        out = (lhs - rhs) & mask;
        update_flags_sub64(lhs, rhs, out);
      } else if (op == 0x35U) {
        out = (lhs ^ rhs) & mask;
        update_flags_logic64(out);
      } else {  // 0x3DU CMP
        update_flags_sub64(lhs, rhs, (lhs - rhs) & mask);
        write_ax = false;
      }
      if (write_ax) {
        regs.gpr[RAX] = (op_width == 8U || op_width == 4U) ? out : ((regs.gpr[RAX] & ~mask) | out);
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    case 0x69U: case 0x6BU: {  // IMUL r, r/m, imm16/32 (0x69) / imm8 (0x6B)
      auto modrm_res = fetch_u8(cursor);
      if (!modrm_res.has_value()) {
        return std::unexpected(modrm_res.error());
      }
      const std::uint8_t modrm = *modrm_res;
      const std::uint8_t r = static_cast<std::uint8_t>(((modrm >> 3U) & 0x7U) | (rex_r ? 8U : 0U));
      const std::size_t imm_bytes = (op == 0x6BU) ? 1U : ((op_width == 2U) ? 2U : 4U);
      std::uint64_t addr = 0;
      auto rhs_res = read_rm(modrm, addr, op_width, imm_bytes);
      if (!rhs_res.has_value()) {
        return std::unexpected(rhs_res.error());
      }
      std::int64_t imm = 0;
      if (op == 0x6BU) {
        auto v = fetch_u8(cursor);
        if (!v.has_value()) {
          return std::unexpected(v.error());
        }
        imm = static_cast<std::int8_t>(*v);
      } else if (op_width == 2U) {
        auto v = fetch_u16(cursor);
        if (!v.has_value()) {
          return std::unexpected(v.error());
        }
        imm = static_cast<std::int16_t>(*v);
      } else {
        auto v = fetch_u32(cursor);
        if (!v.has_value()) {
          return std::unexpected(v.error());
        }
        imm = static_cast<std::int32_t>(*v);
      }
      if (op_width == 8U) {
        regs.gpr[r] = static_cast<std::uint64_t>(static_cast<std::int64_t>(*rhs_res) * imm);
      } else if (op_width == 4U) {
        const std::int32_t prod =
            static_cast<std::int32_t>(*rhs_res) * static_cast<std::int32_t>(imm);
        regs.gpr[r] = static_cast<std::uint32_t>(prod);
      } else {
        const std::int16_t prod =
            static_cast<std::int16_t>(*rhs_res) * static_cast<std::int16_t>(imm);
        regs.gpr[r] = (regs.gpr[r] & ~0xFFFFULL) | static_cast<std::uint16_t>(prod);
      }
      regs.rip = cursor;
      return HaltReason::Running;
    }

    default:
      return std::unexpected(CpuError::UnsupportedOpcode);
  }
}

std::expected<ExecutionResult, CpuError> X86Interpreter::run(std::uint64_t max_steps) noexcept {
  ExecutionResult result;
  for (std::uint64_t s = 0; s < max_steps; ++s) {
    auto reason = step();
    if (!reason.has_value()) {
      return std::unexpected(reason.error());
    }
    ++result.steps_executed;
    result.last_rip = regs.rip;
    if (*reason != HaltReason::Running) {
      result.reason = *reason;
      result.exit_rax = regs.gpr[RAX];
      return result;
    }
  }
  return std::unexpected(CpuError::StepLimitExceeded);
}

}  // namespace ps5::cpu_x86
