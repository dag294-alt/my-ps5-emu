#pragma once
#include "ps5/hle_os/audioout2_queue.hpp"
#include <condition_variable>

namespace ps5::hle_os {
struct HleRuntime;
enum class HleStubId : std::uint16_t;

// ABI layouts cross-checked against the local AnyPS5 AudioOut2 headers.
struct AudioOut2ContextParam {
  std::uint32_t max_ports = 256, max_object_ports = 0, guarantee_object_ports = 0;
  std::uint32_t queue_depth = 1, num_grains = 256, flags = 0;
  std::uint32_t reserved[10]{};
};
struct AudioOut2PortParam {
  std::uint16_t type = 0, pad = 0;
  std::uint32_t format = 0x200, sample_rate = 48000, flags = 0;
  std::uint64_t user = 0;
  std::uint32_t reserved[10]{};
};
struct AudioOut2Attribute {
  std::uint32_t id = 0, reserved = 0;
  std::uint64_t value = 0, size = 0;
};
static_assert(sizeof(AudioOut2ContextParam) == 64);
static_assert(sizeof(AudioOut2PortParam) == 64);
static_assert(sizeof(AudioOut2Attribute) == 24);

// Compatibility errors are documented kernel errors, NOT guessed AudioOut2
// error numbers. In particular 0x80260507 in AnyPS5 is explicitly unverified.
inline constexpr std::int32_t kAudio2Again = static_cast<std::int32_t>(0x80020023U);
inline constexpr std::int32_t kAudio2Invalid = static_cast<std::int32_t>(0x80020016U);
inline constexpr std::int32_t kAudio2Fault = static_cast<std::int32_t>(0x8002000eU);
inline constexpr std::int32_t kAudio2NoMemory = static_cast<std::int32_t>(0x8002000cU);
inline constexpr std::int32_t kAudio2BadHandle = static_cast<std::int32_t>(0x80020009U);

inline constexpr std::size_t kMaxPortSlots = 512;  // host port slots per context

class AudioOut2Hle {
 public:
  using ClockHook = std::uint64_t (*)(void*) noexcept;
  // Test clock only, configured before calls start. Blocking Push with a fake
  // clock returns EAGAIN instead of waiting for a real-time deadline.
  ClockHook clock_hook = nullptr;
  void* clock_user = nullptr;
  [[nodiscard]] std::int64_t invoke(HleRuntime& runtime, HleStubId id,
                                   std::uint64_t a0, std::uint64_t a1,
                                   std::uint64_t a2, std::uint64_t a3) noexcept;
  [[nodiscard]] std::size_t copy_last_capture(std::uint64_t context,
                                             std::span<std::byte> out) noexcept;
 private:
  struct Port {
    std::uint64_t handle = 0, data = 0;
    std::uint32_t channels = 0, bytes_per_sample = 0;
  };
  struct Context {
    std::uint64_t handle = 0;
    AudioOut2ContextParam params;
    std::array<Port, kMaxPortSlots> ports{};
    // Silent sink: snapshot PCM before the guest reuses it, discard older PCM.
    // Timing retains every grain separately in pending + the hardware queue.
    std::unique_ptr<std::byte[]> capture;
    std::size_t capture_capacity = 0, captured = 0;
    std::uint32_t pending = 0;
  };
  [[nodiscard]] Context* find(std::uint64_t handle) noexcept;
  [[nodiscard]] std::uint64_t now() const noexcept;
  [[nodiscard]] std::int32_t capture(HleRuntime& runtime, Context& context) noexcept;
  std::mutex mutex_;
  std::condition_variable changed_;
  AudioOut2Queues queues_;
  std::array<Context, AudioOut2Queues::kMaxContexts> contexts_{};
  std::uint64_t next_port_ = 1;
};
} // namespace ps5::hle_os
