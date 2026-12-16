#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>

namespace ps5::hle_os {

// Internal outcomes, deliberately NOT guest error numbers. The AudioOut2 full-queue
// ABI must be verified before an HLE adapter maps Full to a guest return value.
enum class AudioOut2QueueResult { Ok, Full, Empty, Busy, InvalidHandle, InvalidConfig,
                                 InvalidPcm, NoCapacity, NoMemory };

struct AudioOut2QueueConfig {
  std::uint32_t depth = 1;
  std::uint32_t frames = 256;
  std::uint32_t sample_rate = 48000;
  // Aggregate bytes captured from the context's ports per grain. Zero means a
  // silent context. The adapter owns port format validation and guest reads.
  std::size_t pcm_bytes = 0;
};

struct AudioOut2QueueLevel {
  std::uint32_t queued = 0;
  std::uint32_t available = 0;
};

// A bounded, silent AudioOut2 hardware-queue model. Callers supply monotonic
// nanoseconds, allowing deterministic tests without changing the process clock.
// Push, advance and level neither allocate nor wait for a mutex/condition/timer.
// Contention is reported as Busy; the adapter must not spin retrying under a
// guest lock. There are no guest signals or host playback threads here.
class AudioOut2Queues {
 public:
  static constexpr std::size_t kMaxContexts = 32;
  static constexpr std::uint32_t kMaxDepth = 64;
  static constexpr std::uint32_t kMaxFrames = 65536;
  static constexpr std::size_t kMaxPcmPerContext = 4 * 1024 * 1024;
  using Handle = std::uint64_t;

  [[nodiscard]] AudioOut2QueueResult create(const AudioOut2QueueConfig& config,
                                           Handle& out) noexcept;
  [[nodiscard]] AudioOut2QueueResult destroy(Handle handle) noexcept;
  [[nodiscard]] AudioOut2QueueResult push(Handle handle, std::uint64_t now_ns,
                                         std::span<const std::byte> pcm) noexcept;
  [[nodiscard]] AudioOut2QueueResult advance(Handle handle,
                                            std::uint64_t now_ns) noexcept;
  [[nodiscard]] AudioOut2QueueResult level(Handle handle, std::uint64_t now_ns,
                                          AudioOut2QueueLevel& out) noexcept;
  // Deadline of the oldest queued grain (now when empty), rounded up to ns.
  [[nodiscard]] AudioOut2QueueResult next_completion(Handle handle, std::uint64_t now_ns,
                                                    std::uint64_t& out) noexcept;
  // Inspection/capture consumer: copies the oldest grain without removing it.
  // Playback completion is driven only by time, not by inspecting the PCM.
  [[nodiscard]] AudioOut2QueueResult copy_front(Handle handle, std::uint64_t now_ns,
                                               std::span<std::byte> out) noexcept;

 private:
  struct Context {
    Handle handle = 0;
    AudioOut2QueueConfig config;
    std::unique_ptr<std::byte[]> pcm;
    std::uint32_t head = 0;
    std::uint32_t queued = 0;
    std::uint64_t head_ns = 0;
    std::uint64_t last_ns = 0;
    // Exact fractional nanoseconds: head time = head_ns + remainder / rate.
    std::uint32_t remainder = 0;
    bool clock_started = false;
  };
  [[nodiscard]] Context* find(Handle handle) noexcept;
  static void drain(Context& context, std::uint64_t now_ns) noexcept;
  std::mutex mutex_;
  std::array<Context, kMaxContexts> contexts_{};
  Handle next_handle_ = 1;
};

}  // namespace ps5::hle_os
