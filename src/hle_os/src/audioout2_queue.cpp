#include "ps5/hle_os/audioout2_queue.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace ps5::hle_os {
using Result = AudioOut2QueueResult;

AudioOut2Queues::Context* AudioOut2Queues::find(Handle handle) noexcept {
  if (handle == 0) return nullptr;
  for (auto& context : contexts_) {
    if (context.handle == handle) return &context;
  }
  return nullptr;
}

Result AudioOut2Queues::create(const AudioOut2QueueConfig& config, Handle& out) noexcept {
  if (config.depth == 0 || config.depth > kMaxDepth || config.frames == 0 ||
      config.frames > kMaxFrames || config.sample_rate == 0 ||
      config.sample_rate > 384000 || config.pcm_bytes > kMaxPcmPerContext / config.depth)
    return Result::InvalidConfig;
  std::unique_lock guard(mutex_, std::try_to_lock);
  if (!guard.owns_lock()) return Result::Busy;
  if (next_handle_ == 0) return Result::NoCapacity;  // Never recycle stale handles.
  for (auto& context : contexts_) {
    if (context.handle != 0) continue;
    std::unique_ptr<std::byte[]> pcm;
    if (config.pcm_bytes != 0) {
      pcm.reset(new (std::nothrow) std::byte[config.pcm_bytes * config.depth]);
      if (!pcm) return Result::NoMemory;
    }
    context = Context{};
    context.config = config;
    context.pcm = std::move(pcm);
    context.handle = next_handle_++;
    out = context.handle;
    return Result::Ok;
  }
  return Result::NoCapacity;
}

Result AudioOut2Queues::destroy(Handle handle) noexcept {
  std::unique_lock guard(mutex_, std::try_to_lock);
  if (!guard.owns_lock()) return Result::Busy;
  auto* context = find(handle);
  if (!context) return Result::InvalidHandle;
  *context = Context{};
  return Result::Ok;
}

void AudioOut2Queues::drain(Context& context, std::uint64_t now_ns) noexcept {
  // Clock regressions cannot replay audio or create extra queue capacity.
  now_ns = std::max(now_ns, context.last_ns);
  context.last_ns = now_ns;
  if (context.queued == 0) return;
  const auto elapsed = static_cast<__uint128_t>(now_ns - context.head_ns) *
                       context.config.sample_rate;
  if (elapsed < context.remainder) return;
  const auto grain = static_cast<std::uint64_t>(context.config.frames) * 1000000000ULL;
  const auto completed = (elapsed - context.remainder) / grain;
  const auto count = static_cast<std::uint32_t>(std::min<__uint128_t>(completed, context.queued));
  if (count == 0) return;
  context.head = (context.head + count) % context.config.depth;
  context.queued -= count;
  const auto advance = static_cast<std::uint64_t>(count) * grain + context.remainder;
  context.head_ns += advance / context.config.sample_rate;
  context.remainder = static_cast<std::uint32_t>(advance % context.config.sample_rate);
}

Result AudioOut2Queues::push(Handle handle, std::uint64_t now_ns,
                            std::span<const std::byte> pcm) noexcept {
  std::unique_lock guard(mutex_, std::try_to_lock);
  if (!guard.owns_lock()) return Result::Busy;
  auto* context = find(handle);
  if (!context) return Result::InvalidHandle;
  if (pcm.size() != context->config.pcm_bytes) return Result::InvalidPcm;
  drain(*context, now_ns);
  if (context->queued == context->config.depth) return Result::Full;
  const auto tail = (context->head + context->queued) % context->config.depth;
  if (!pcm.empty()) {
    std::memcpy(context->pcm.get() + tail * context->config.pcm_bytes, pcm.data(), pcm.size());
  }
  // Keep the exact completion time across short feeder delays. Evaluate idle
  // time at refill because a level query may have drained the last grain.
  const auto rate = context->config.sample_rate;
  const auto grain = static_cast<std::uint64_t>(context->config.frames) * 1000000000ULL;
  const bool idle = context->queued == 0 &&
      static_cast<__uint128_t>(context->last_ns - context->head_ns) * rate >=
          grain + context->remainder;
  if (!context->clock_started || idle) {
    context->head_ns = context->last_ns;
    context->remainder = 0;
    context->clock_started = true;
  }
  ++context->queued;
  return Result::Ok;
}

Result AudioOut2Queues::advance(Handle handle, std::uint64_t now_ns) noexcept {
  std::unique_lock guard(mutex_, std::try_to_lock);
  if (!guard.owns_lock()) return Result::Busy;
  auto* context = find(handle);
  if (!context) return Result::InvalidHandle;
  drain(*context, now_ns);
  return Result::Ok;  // Advance is not a second submission of the same grain.
}

Result AudioOut2Queues::level(Handle handle, std::uint64_t now_ns,
                             AudioOut2QueueLevel& out) noexcept {
  std::unique_lock guard(mutex_, std::try_to_lock);
  if (!guard.owns_lock()) return Result::Busy;
  auto* context = find(handle);
  if (!context) return Result::InvalidHandle;
  drain(*context, now_ns);
  out = {context->queued, context->config.depth - context->queued};
  return Result::Ok;
}

Result AudioOut2Queues::next_completion(Handle handle, std::uint64_t now_ns,
                                       std::uint64_t& out) noexcept {
  std::unique_lock guard(mutex_, std::try_to_lock);
  if (!guard.owns_lock()) return Result::Busy;
  auto* context = find(handle);
  if (!context) return Result::InvalidHandle;
  drain(*context, now_ns);
  if (context->queued == 0) { out = context->last_ns; return Result::Ok; }
  const auto duration = static_cast<std::uint64_t>(context->config.frames) * 1000000000ULL +
                        context->remainder;
  const auto delta = (duration + context->config.sample_rate - 1) / context->config.sample_rate;
  out = delta > UINT64_MAX - context->head_ns ? UINT64_MAX : context->head_ns + delta;
  return Result::Ok;
}

Result AudioOut2Queues::copy_front(Handle handle, std::uint64_t now_ns,
                                  std::span<std::byte> out) noexcept {
  std::unique_lock guard(mutex_, std::try_to_lock);
  if (!guard.owns_lock()) return Result::Busy;
  auto* context = find(handle);
  if (!context) return Result::InvalidHandle;
  if (out.size() != context->config.pcm_bytes) return Result::InvalidPcm;
  drain(*context, now_ns);
  if (context->queued == 0) return Result::Empty;
  if (!out.empty()) {
    std::memcpy(out.data(), context->pcm.get() + context->head * context->config.pcm_bytes, out.size());
  }
  return Result::Ok;
}
}  // namespace ps5::hle_os
