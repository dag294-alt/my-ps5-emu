#include "ps5/hle_os/audioout2_hle.hpp"
#include "ps5/hle_os/stubs.hpp"
#include "audioout2_mac_bridge.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>
#include <mach/mach.h>
#include <mach/mach_vm.h>

namespace ps5::hle_os {
namespace {
bool read_guest(HleRuntime& rt, std::uint64_t addr, void* out, std::size_t size) noexcept {
  if (!addr || size > UINT64_MAX - addr) return false;
  if (rt.guest_buffer_hook) {
    auto* src = rt.guest_buffer_hook(rt.guest_mem_user_data, addr, size);
    if (!src) return false;
    std::memcpy(out, src, size); return true;
  }
  mach_vm_size_t copied = 0;
  return rt.host_pointers_valid && mach_vm_read_overwrite(mach_task_self(), addr, size,
      reinterpret_cast<mach_vm_address_t>(out), &copied) == KERN_SUCCESS && copied == size;
}
bool write_guest(HleRuntime& rt, std::uint64_t addr, const void* in, std::size_t size) noexcept {
  if (!addr || size > UINT64_MAX - addr) return false;
  if (rt.guest_buffer_hook) {
    auto* dst = rt.guest_buffer_hook(rt.guest_mem_user_data, addr, size);
    if (!dst) return false;
    std::memcpy(dst, in, size); return true;
  }
  return rt.host_pointers_valid && mach_vm_write(mach_task_self(), addr,
      reinterpret_cast<vm_offset_t>(in), static_cast<mach_msg_type_number_t>(size)) == KERN_SUCCESS;
}
std::int32_t result(AudioOut2QueueResult value) noexcept {
  switch (value) {
    case AudioOut2QueueResult::Ok: return 0;
    case AudioOut2QueueResult::Full:
    case AudioOut2QueueResult::Busy: return kAudio2Again;
    case AudioOut2QueueResult::InvalidHandle: return kAudio2BadHandle;
    case AudioOut2QueueResult::NoMemory:
    case AudioOut2QueueResult::NoCapacity: return kAudio2NoMemory;
    default: return kAudio2Invalid;
  }
}
}
AudioOut2Hle::Context* AudioOut2Hle::find(std::uint64_t handle) noexcept {
  if (!handle) return nullptr;
  for (auto& context : contexts_) if (context.handle == handle) return &context;
  return nullptr;
}
std::uint64_t AudioOut2Hle::now() const noexcept {
  if (clock_hook) return clock_hook(clock_user);
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}
std::int32_t AudioOut2Hle::capture(HleRuntime& rt, Context& context) noexcept {
  context.captured = 0;
  for (const auto& port : context.ports) {
    if (!port.handle || !port.data) continue;
    const auto bytes = static_cast<std::size_t>(context.params.num_grains) *
                       port.channels * port.bytes_per_sample;
    if (bytes > context.capture_capacity - context.captured) return kAudio2NoMemory;
    const std::size_t offset_before = context.captured;
    if (!read_guest(rt, port.data, context.capture.get() + offset_before, bytes)) {
      context.captured = 0; return kAudio2Fault;
    }
    ps5audio::OnPortGrain(static_cast<std::uint32_t>(port.handle),
                          context.capture.get() + offset_before,
                          static_cast<std::uint32_t>(context.params.num_grains));
    context.captured += bytes;
  }
  return 0;
}
std::size_t AudioOut2Hle::copy_last_capture(std::uint64_t handle,
                                          std::span<std::byte> out) noexcept {
  std::lock_guard lock(mutex_);
  auto* context = find(handle);
  if (!context || out.size() < context->captured) return 0;
  if (context->captured) std::memcpy(out.data(), context->capture.get(), context->captured);
  return context->captured;
}
std::int64_t AudioOut2Hle::invoke(HleRuntime& rt, HleStubId id,
                                 std::uint64_t a0, std::uint64_t a1,
                                 std::uint64_t a2, std::uint64_t a3) noexcept {
  // Brief state serialization only. The sole pacing wait is an explicitly
  // blocking Push; condition_variable releases this lock while waiting.
  std::unique_lock lock(mutex_);
  if (id == HleStubId::AudioOut2Terminate) {
    for (auto& context : contexts_) {
      if (context.handle) (void)queues_.destroy(context.handle);
      context = Context{};
    }
    changed_.notify_all(); return 0;
  }
  if (id == HleStubId::AudioOut2ContextResetParam) {
    const AudioOut2ContextParam defaults{};
    return write_guest(rt, a0, &defaults, sizeof(defaults)) ? 0 : kAudio2Fault;
  }
  if (id == HleStubId::AudioOut2ContextCreate || id == HleStubId::AudioOut2ContextQueryMemory) {
    AudioOut2ContextParam params;
    if (!read_guest(rt, a0, &params, sizeof(params))) return kAudio2Fault;
    const auto ports = static_cast<std::uint64_t>(params.max_ports) + params.max_object_ports;
    // grokie iter23: Wolverine asks max_ports=16 + max_object_ports=256 (=272); the old
    // `ports > 256` check made QueryMemory fail -> guest "Audio device initialization failed!
    // Aborting..." (m3:0x4028b09). Accept up to 4096; host slots are capped at kMaxPortSlots.
    if (ports == 0 || ports > 4096 || params.queue_depth == 0 ||
        params.queue_depth > AudioOut2Queues::kMaxDepth || params.num_grains == 0 ||
        params.num_grains > AudioOut2Queues::kMaxFrames) return kAudio2Invalid;
    const auto capacity = std::min<std::uint64_t>(ports, kMaxPortSlots) * params.num_grains * 12 * sizeof(float);
    if (capacity > 16 * 1024 * 1024) return kAudio2NoMemory;
    // Guest backing storage remains opaque: this silent HLE owns host storage.
    if (id == HleStubId::AudioOut2ContextQueryMemory) {
      const std::uint64_t memory = 0x10000;
      return write_guest(rt, a1, &memory, sizeof(memory)) ? 0 : kAudio2Fault;
    }
    auto it = std::find_if(contexts_.begin(), contexts_.end(), [](const auto& c) { return c.handle == 0; });
    if (it == contexts_.end()) return kAudio2NoMemory;
    auto pcm = std::unique_ptr<std::byte[]>(new (std::nothrow) std::byte[capacity]);
    if (!pcm) return kAudio2NoMemory;
    std::uint64_t handle = 0;
    const auto rc = result(queues_.create({params.queue_depth, params.num_grains, 48000, 0}, handle));
    if (rc) return rc;
    if (!write_guest(rt, a3, &handle, sizeof(handle))) {
      (void)queues_.destroy(handle); return kAudio2Fault;
    }
    it->handle = handle; it->params = params; it->capture = std::move(pcm);
    it->capture_capacity = capacity;
    return 0;
  }
  if (id == HleStubId::AudioOut2PortDestroy || id == HleStubId::AudioOut2PortSetAttributes ||
      id == HleStubId::AudioOut2PortGetState) {
    Context* owner = nullptr; Port* port = nullptr;
    for (auto& context : contexts_) for (auto& candidate : context.ports) {
      if (a0 && candidate.handle == a0) { owner = &context; port = &candidate; break; }
    }
    if (!owner || !port) return kAudio2BadHandle;
    if (id == HleStubId::AudioOut2PortDestroy) { *port = Port{}; return 0; }
    if (id == HleStubId::AudioOut2PortGetState) {
      struct State {
        std::uint16_t output = 1;
        std::uint8_t channels = 0, pad = 0;
        std::int16_t volume = 127;
        std::uint16_t reroute = 0;
        std::uint32_t flags = 0, pad2 = 0;
        std::uint64_t reserved[6]{};
      } state;
      static_assert(sizeof(State) == 64);
      state.channels = static_cast<std::uint8_t>(port->channels);
      return write_guest(rt, a1, &state, sizeof(state)) ? 0 : kAudio2Fault;
    }
    if (a2 > 64) return kAudio2Invalid;
    std::array<AudioOut2Attribute, 64> attrs{};
    if (a2 && !read_guest(rt, a1, attrs.data(), a2 * sizeof(AudioOut2Attribute))) return kAudio2Fault;
    auto data = port->data;
    for (std::size_t i = 0; i < a2; ++i) {
      if (attrs[i].id != 0) continue; // Gain/spatial metadata: no host output yet.
      if (attrs[i].size != sizeof(data)) return kAudio2Invalid;
      if (!read_guest(rt, attrs[i].value, &data, sizeof(data))) return kAudio2Fault;
    }
    port->data = data; return 0;
  }
  auto* context = find(a0);
  if (!context) return kAudio2BadHandle;
  if (id == HleStubId::AudioOut2ContextDestroy) {
    (void)queues_.destroy(a0); *context = Context{}; changed_.notify_all(); return 0;
  }
  if (id == HleStubId::AudioOut2PortCreate) {
    AudioOut2PortParam param;
    if (!read_guest(rt, a1, &param, sizeof(param))) return kAudio2Fault;
    const auto channels = (param.format >> 8) & 15;
    const auto type = param.format & 127;
    if (!channels || channels > 12 || type > 1 || (param.sample_rate && param.sample_rate != 48000))
      return kAudio2Invalid;
    const auto limit = std::min<std::size_t>(static_cast<std::size_t>(context->params.max_ports) +
                                             context->params.max_object_ports, context->ports.size());
    auto end = context->ports.begin() + limit;
    auto slot = std::find_if(context->ports.begin(), end, [](const auto& p) { return p.handle == 0; });
    if (slot == end || next_port_ == 0) return kAudio2NoMemory;
    const auto handle = next_port_++;
    if (!write_guest(rt, a2, &handle, sizeof(handle))) return kAudio2Fault;
    *slot = {handle, 0, channels, type == 1 ? 2U : 4U};
    ps5audio::OnPortCreated(static_cast<std::uint32_t>(handle), param.type, channels,
                            (type == 1 ? ps5audio::SampleType::Int16 : ps5audio::SampleType::Float32),
                            param.sample_rate ? param.sample_rate : 48000U);
    return 0;
  }
  AudioOut2QueueLevel level;
  auto rc = result(queues_.level(a0, now(), level));
  if (rc) return rc;
  if (id == HleStubId::AudioOut2ContextGetQueueLevel) {
    const auto used = std::min(context->params.queue_depth, level.queued + context->pending);
    const auto available = context->params.queue_depth - used;
    if ((a1 && !write_guest(rt, a1, &used, sizeof(used))) ||
        (a2 && !write_guest(rt, a2, &available, sizeof(available)))) return kAudio2Fault;
    return 0;
  }
  if (id == HleStubId::AudioOut2ContextAdvance) {
    if (level.queued + context->pending >= context->params.queue_depth) return kAudio2Again;
    rc = capture(rt, *context);
    if (rc) return rc;
    ++context->pending; // Rendered, not submitted twice by the following Push.
    return 0;
  }
  if (id != HleStubId::AudioOut2ContextPush || a1 > 1) return kAudio2Invalid;
  bool submitted = false;
  for (;;) {
    context = find(a0);
    if (!context) return kAudio2BadHandle; // Destroy/terminate may wake a blocked caller.
    rc = result(queues_.level(a0, now(), level));
    if (rc) return rc;
    if (!submitted && level.available) {
      if (context->pending == 0) {
        rc = capture(rt, *context); // Direct Push without an Advance is also valid.
        if (rc) return rc;
      }
      rc = result(queues_.push(a0, now(), {}));
      if (rc) return rc;
      if (context->pending) --context->pending;
      submitted = true;
      (void)queues_.level(a0, now(), level);
    }
    if (submitted && (a1 == 0 || level.available)) return 0;
    if (a1 == 0 || clock_hook) return kAudio2Again;
    std::uint64_t deadline = 0;
    rc = result(queues_.next_completion(a0, now(), deadline));
    if (rc) return rc;
    // The target's dedicated AudioOutThread requests blocking=1 at 0x1ddb89,
    // outside the AudioMgr mutex. Return with a free slot so its eventflag wake
    // lets AudioMgr render again. Advance/GetQueueLevel NEVER enter this wait.
    changed_.wait_until(lock, std::chrono::steady_clock::time_point(std::chrono::nanoseconds(deadline)));
  }
}
} // namespace ps5::hle_os
