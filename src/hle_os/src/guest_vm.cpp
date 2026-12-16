#include "ps5/hle_os/guest_vm.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>
#include <mach/mach_vm.h>

namespace ps5::hle_os {
namespace {

constexpr std::uint64_t page_size = 0x4000;

bool valid_range(std::uint64_t address, std::uint64_t size, bool fixed,
                 std::uint64_t alignment) {
  return size && size % page_size == 0 && alignment >= page_size &&
         (alignment & (alignment - 1)) == 0 &&
         (!fixed || (address >= page_size && address % alignment == 0 && size <= UINT64_MAX - address));
}

}  // namespace

GuestVm::~GuestVm() {
  for (const auto& range : ranges_)
    mach_vm_deallocate(mach_task_self(), range.base, range.size);
  for (const auto& entry : backing_)
    mach_port_deallocate(mach_task_self(), entry.object);
}

// R287 (logging only, default OFF): PS5_CLASSC_WATCH="0xADDR:LEN,..." logs every guest VM map/remap/unmap
// whose range overlaps a watched range ([r287-vm]).
static void r287_vm_watch(const char* op, std::uint64_t base, std::uint64_t size, int flags) noexcept {
  static const std::vector<std::pair<std::uint64_t, std::uint64_t>> rs = [] {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> r;
    const char* e = std::getenv("PS5_CLASSC_WATCH");
    while (e != nullptr && *e != '\0') {
      char* endp = nullptr;
      const std::uint64_t a = std::strtoull(e, &endp, 16);
      std::uint64_t l = 16ULL;
      if (endp != nullptr && *endp == ':') l = std::strtoull(endp + 1, &endp, 0);
      if (a != 0ULL) r.emplace_back(a, a + l);
      if (endp == nullptr || *endp != ',') break;
      e = endp + 1;
    }
    return r;
  }();
  for (const auto& r : rs) {
    if (base < r.second && base + size > r.first) {
      std::fprintf(stderr, "[r287-vm] op=%s base=%#llx size=%#llx flags=%#x watch=%#llx\n", op,
                   static_cast<unsigned long long>(base), static_cast<unsigned long long>(size), flags,
                   static_cast<unsigned long long>(r.first));
      return;
    }
  }
}

bool GuestVm::reserve(std::uint64_t& address, std::uint64_t size, bool fixed,
                      std::uint64_t alignment) noexcept {
  if (!alignment) alignment = page_size;
  if (!valid_range(address, size, fixed, alignment)) return false;
  mach_vm_address_t start = fixed ? address : 0;
  static const bool kReserveOverwrite = (std::getenv("PS5_VM_RESERVE_OVERWRITE") != nullptr &&
                                         std::atoi(std::getenv("PS5_VM_RESERVE_OVERWRITE")) != 0);
  const int vflags = fixed ? (VM_FLAGS_FIXED | (kReserveOverwrite ? VM_FLAGS_OVERWRITE : 0)) : VM_FLAGS_ANYWHERE;
  const auto result = mach_vm_map(mach_task_self(), &start, size, alignment - 1,
      vflags, MEMORY_OBJECT_NULL, 0, false,
      VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
  if (result != KERN_SUCCESS) return false;
  r287_vm_watch("reserve", start, size, vflags);
  ranges_.push_back({start, size});
  address = start;
  return true;
}

bool GuestVm::map_direct(std::uint64_t& address, std::uint64_t size, unsigned protection,
                         bool fixed, std::uint64_t alignment, std::uint64_t allocation,
                         std::uint64_t allocation_size, std::uint64_t offset) noexcept {
  if (!alignment) alignment = page_size;
  if (!valid_range(address, size, fixed, alignment) || offset % page_size ||
      size > allocation_size || offset > allocation_size - size) return false;
  auto backing = std::find_if(backing_.begin(), backing_.end(),
      [allocation](const Backing& entry) { return entry.allocation == allocation; });
  if (backing == backing_.end()) {
    memory_object_size_t entry_size = allocation_size;
    mach_port_t object = MACH_PORT_NULL;
    if (mach_make_memory_entry_64(mach_task_self(), &entry_size, 0,
          MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE, &object,
          MACH_PORT_NULL) != KERN_SUCCESS) return false;
    backing_.push_back({allocation, object});
    backing = backing_.end() - 1;
  }

  const bool reserved = fixed && std::any_of(ranges_.begin(), ranges_.end(),
      [&](const Range& r) {
        return size <= r.size && address >= r.base && address - r.base <= r.size - size;
      });
  int flags = fixed ? VM_FLAGS_FIXED : VM_FLAGS_ANYWHERE;
  if (reserved) flags |= VM_FLAGS_OVERWRITE;
  vm_prot_t prot = VM_PROT_NONE;
  if ((protection & 0x113U) != 0U) prot |= VM_PROT_READ;
  if ((protection & 0x222U) != 0U) prot |= VM_PROT_READ | VM_PROT_WRITE;
  mach_vm_address_t start = fixed ? address : 0;
  if (mach_vm_map(mach_task_self(), &start, size, alignment - 1, flags, backing->object,
        offset, false, prot, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE) != KERN_SUCCESS)
    return false;
  r287_vm_watch("map_direct", start, size, flags);
  if (!reserved) ranges_.push_back({start, size});
  direct_ranges_.push_back({start, size});
  address = start;
  return true;
}

bool GuestVm::map_anonymous_fixed(std::uint64_t address, std::uint64_t size) noexcept {
  if (!valid_range(address, size, true, page_size)) return false;
  mach_vm_address_t start = address;
  if (mach_vm_map(mach_task_self(), &start, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
        MEMORY_OBJECT_NULL, 0, false, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
        VM_INHERIT_NONE) != KERN_SUCCESS)
    return false;
  r287_vm_watch("map_anon_fixed", start, size, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE);
  direct_ranges_.push_back({start, size});
  return true;
}

bool GuestVm::unmap_to_reserved(std::uint64_t address, std::uint64_t size,
                                std::uint64_t allocation) noexcept {
  if (!valid_range(address, size, true, page_size)) return false;
  mach_vm_address_t start = address;
  if (mach_vm_map(mach_task_self(), &start, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
        MEMORY_OBJECT_NULL, 0, false, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE,
        VM_INHERIT_NONE) != KERN_SUCCESS)
    return false;
  r287_vm_watch("unmap_to_reserved", start, size, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE);
  direct_ranges_.erase(std::remove_if(direct_ranges_.begin(), direct_ranges_.end(),
      [&](const Range& r) { return r.base >= address && r.base - address < size; }),
      direct_ranges_.end());
  if (allocation != UINT64_MAX) {
    auto it = std::find_if(backing_.begin(), backing_.end(),
        [allocation](const Backing& entry) { return entry.allocation == allocation; });
    if (it != backing_.end()) {
      mach_port_deallocate(mach_task_self(), it->object);
      backing_.erase(it);
    }
  }
  return true;
}

bool GuestVm::is_direct_address(std::uint64_t address) const noexcept {
  return std::any_of(direct_ranges_.begin(), direct_ranges_.end(), [address](const Range& r) {
    return address >= r.base && (address - r.base) < r.size;
  });
}

bool GuestVm::amm_ranges(std::uint64_t (&ranges)[4]) noexcept {
  constexpr std::uint64_t primary = 256ull << 30, multimap = 32ull << 30;
  constexpr std::uint64_t preferred_amm_base = 0xB000000000ULL;
  if (amm_base_ == 0) {
    std::uint64_t candidate = preferred_amm_base;
    if (!reserve(candidate, primary + multimap, true, 64ull << 30)) {
      candidate = 0;
      if (!reserve(candidate, primary + multimap, false, 64ull << 30)) return false;
    }
    amm_base_ = candidate;
  }
  ranges[0] = amm_base_;
  ranges[1] = ranges[2] = amm_base_ + primary;
  ranges[3] = ranges[2] + multimap;
  return true;
}

}  // namespace ps5::hle_os
