#pragma once

#include <cstdint>
#include <vector>
#include <mach/mach.h>

namespace ps5::hle_os {

// Host virtual ranges owned by this guest. A reservation has no CPU access
// until pages are mapped. Mapping the same physical allocation twice aliases it.
class GuestVm {
 public:
  GuestVm() = default;
  ~GuestVm();
  GuestVm(const GuestVm&) = delete;
  GuestVm& operator=(const GuestVm&) = delete;

  bool reserve(std::uint64_t& address, std::uint64_t size, bool fixed,
               std::uint64_t alignment) noexcept;
  bool map_direct(std::uint64_t& address, std::uint64_t size, unsigned protection,
                  bool fixed, std::uint64_t alignment, std::uint64_t allocation,
                  std::uint64_t allocation_size, std::uint64_t offset) noexcept;
  bool amm_ranges(std::uint64_t (&ranges)[4]) noexcept;
  // iter25 (AMM streaming): map fresh zero-filled RW anonymous pages over [address, address+size)
  // (fallback when the direct-memory budget is exhausted), and return a range to a PROT_NONE
  // reservation, dropping the physical backing of `allocation` (UINT64_MAX = none).
  bool map_anonymous_fixed(std::uint64_t address, std::uint64_t size) noexcept;
  bool unmap_to_reserved(std::uint64_t address, std::uint64_t size, std::uint64_t allocation) noexcept;
  [[nodiscard]] bool is_direct_address(std::uint64_t address) const noexcept;

 private:
  struct Range { std::uint64_t base, size; };
  struct Backing { std::uint64_t allocation; mach_port_t object; };
  std::vector<Range> ranges_;
  std::vector<Range> direct_ranges_;
  std::vector<Backing> backing_;
  std::uint64_t amm_base_ = 0;
};

}  // namespace ps5::hle_os
