#include "ps5/hle_os/stubs.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <thread>
#include <sys/mman.h>
#include <unistd.h>

using namespace ps5::hle_os;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (false)
static std::uint64_t ptr(const void* p) { return reinterpret_cast<std::uintptr_t>(p); }
static std::uint64_t clock_ns(void* p) noexcept { return *static_cast<std::uint64_t*>(p); }
static std::uint8_t* memory_hook(void*, std::uint64_t p, std::size_t size) noexcept {
  if (!p || p < 4096 || size > UINT64_MAX - p) return nullptr;
  return reinterpret_cast<std::uint8_t*>(p);
}
int main() {
  HleRuntime rt;
  CHECK(rt.initialize() == 0);
  rt.host_pointers_valid = true;
  std::uint64_t now = 0;
  rt.audio_out2->clock_hook = clock_ns; rt.audio_out2->clock_user = &now;
  auto invoke = [&](std::string_view name, std::uint64_t a0=0, std::uint64_t a1=0,
                    std::uint64_t a2=0, std::uint64_t a3=0) {
    const auto id = rt.resolve_nid("libSceAudioOut2", compute_ps5_nid(name));
    if (!id) return std::int64_t{123456};
    const auto value = rt.invoke(*id, a0, a1, a2, a3);
    return value ? *value : std::int64_t{123457};
  };
  AudioOut2ContextParam params;
  params.queue_depth = 50;
  CHECK(invoke("sceAudioOut2ContextResetParam", ptr(&params)) == 0);
  CHECK(params.queue_depth == 1 && params.num_grains == 256 && params.max_ports == 256);
  params.max_ports = 2; params.queue_depth = 2; params.num_grains = 480;
  std::uint64_t ctx = 0, memory = 0;
  CHECK(invoke("sceAudioOut2ContextQueryMemory", ptr(&params), ptr(&memory)) == 0 && memory == 65536);
  {  // grokie iter23: Wolverine's boot params (16 ports + 256 object ports, depth 4, 512 grains).
    AudioOut2ContextParam wolv; wolv.max_ports = 16; wolv.max_object_ports = 256;
    wolv.queue_depth = 4; wolv.num_grains = 512; wolv.flags = 1;
    std::uint64_t wmem = 0;
    CHECK(invoke("sceAudioOut2ContextQueryMemory", ptr(&wolv), ptr(&wmem)) == 0 && wmem != 0);
  }
  CHECK(invoke("sceAudioOut2ContextCreate", ptr(&params), 0, 0, ptr(&ctx)) == 0 && ctx != 0);
  CHECK(params.queue_depth == 2); // Create reads configuration; never resets the guest.
  AudioOut2PortParam port_param;
  std::uint64_t port = 0;
  CHECK(invoke("sceAudioOut2PortCreate", ctx, ptr(&port_param), ptr(&port)) == 0);
  std::array<float, 960> pcm;
  pcm.fill(0.25f);
  auto data = ptr(pcm.data());
  AudioOut2Attribute attr{0, 0, ptr(&data), sizeof(data)};
  CHECK(invoke("sceAudioOut2PortSetAttributes", port, ptr(&attr), 1) == 0);
  CHECK(invoke("sceAudioOut2ContextAdvance", ctx) == 0);
  pcm.fill(0.5f);
  std::array<std::byte, sizeof(pcm)> captured;
  CHECK(rt.audio_out2->copy_last_capture(ctx, captured) == sizeof(pcm));
  float saved = 0; std::memcpy(&saved, captured.data(), sizeof(saved)); CHECK(saved == 0.25f);
  std::uint32_t used=99, available=99;
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(&used), ptr(&available)) == 0);
  CHECK(used == 1 && available == 1); // Rendered Advance reserves one grain.
  CHECK(invoke("sceAudioOut2ContextPush", ctx, 0) == 0);
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(&used), ptr(&available)) == 0 && used == 1);
  CHECK(invoke("sceAudioOut2ContextAdvance", ctx) == 0);
  CHECK(invoke("sceAudioOut2ContextPush", ctx, 0) == 0);
  CHECK(invoke("sceAudioOut2ContextPush", ctx, 0) == kAudio2Again);
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(&used), ptr(&available)) == 0 && used == 2 && available == 0);
  now = 10000000;
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(&used), ptr(&available)) == 0 && used == 1);
  CHECK(invoke("sceAudioOut2ContextPush", ctx, 0) == 0);
  now = 1000000000;
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(&used), ptr(&available)) == 0 && used == 0);
  // Actual NID dispatch: 2,000 successful Advance calls with fake-time playback.
  const auto start = std::chrono::steady_clock::now();
  for (int i=0; i<2000; ++i) {
    CHECK(invoke("sceAudioOut2ContextAdvance", ctx) == 0);
    CHECK(invoke("sceAudioOut2ContextPush", ctx, 0) == 0);
    now += 10000000;
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(elapsed < std::chrono::milliseconds(100));
  std::printf("2000 Advance + Push NID dispatch pairs with PCM: %.3f ms\n",
      std::chrono::duration<double, std::milli>(elapsed).count());
  // Both executor memory paths; null/unmapped/cross-page output must not crash.
  rt.guest_buffer_hook = memory_hook;
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(&used), ptr(&available)) == 0);
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, 1, ptr(&available)) == kAudio2Fault);
  rt.guest_buffer_hook = nullptr;
  CHECK(invoke("sceAudioOut2ContextCreate", 1, 0, 0, ptr(&ctx)) == kAudio2Fault);
  const auto page = static_cast<std::size_t>(getpagesize());
  auto* mapping = static_cast<std::byte*>(mmap(nullptr, page*2, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANON, -1, 0));
  CHECK(mapping != MAP_FAILED);
  CHECK(mprotect(mapping+page, page, PROT_NONE) == 0);
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(mapping+page-2), 0) == kAudio2Fault);
  CHECK(munmap(mapping,page*2) == 0);
  data = 1;
  CHECK(invoke("sceAudioOut2PortSetAttributes", port, ptr(&attr), 1) == 0);
  CHECK(invoke("sceAudioOut2ContextAdvance", ctx) == kAudio2Fault);
  CHECK(invoke("sceAudioOut2PortDestroy", port) == 0);
  CHECK(invoke("sceAudioOut2PortSetAttributes", port, ptr(&attr), 1) == kAudio2BadHandle);
  CHECK(invoke("sceAudioOut2ContextDestroy", ctx) == 0);
  CHECK(invoke("sceAudioOut2ContextPush", ctx, 0) == kAudio2BadHandle);

  // Real blocking Push releases state lock: query/Advance/destroy can proceed.
  rt.audio_out2->clock_hook = nullptr;
  params.queue_depth = 1; params.num_grains = 4800;
  CHECK(invoke("sceAudioOut2ContextCreate", ptr(&params), 0, 0, ptr(&ctx)) == 0);
  CHECK(invoke("sceAudioOut2ContextAdvance", ctx) == 0);
  const auto real_start = std::chrono::steady_clock::now();
  auto waiting = std::async(std::launch::async, [&] { return invoke("sceAudioOut2ContextPush", ctx, 1); });
  CHECK(waiting.wait_for(std::chrono::milliseconds(5)) == std::future_status::timeout);
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(&used), ptr(&available)) == 0 && used == 1);
  CHECK(waiting.wait_for(std::chrono::seconds(1)) == std::future_status::ready && waiting.get() == 0);
  CHECK(std::chrono::steady_clock::now()-real_start >= std::chrono::milliseconds(90));
  CHECK(invoke("sceAudioOut2ContextGetQueueLevel", ctx, ptr(&used), ptr(&available)) == 0 && available == 1);
  auto dying = std::async(std::launch::async, [&] { return invoke("sceAudioOut2ContextPush", ctx, 1); });
  CHECK(dying.wait_for(std::chrono::milliseconds(5)) == std::future_status::timeout);
  CHECK(invoke("sceAudioOut2Terminate") == 0);
  CHECK(dying.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready && dying.get() == kAudio2BadHandle);
  std::uint64_t fresh = 0;
  CHECK(invoke("sceAudioOut2ContextCreate", ptr(&params), 0, 0, ptr(&fresh)) == 0 && fresh != ctx);
  CHECK(invoke("sceAudioOut2ContextPush", ctx, 0) == kAudio2BadHandle);
  return 0;
}
