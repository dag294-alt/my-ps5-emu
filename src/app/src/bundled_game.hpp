#pragma once
#import <Cocoa/Cocoa.h>

#include <atomic>
#include <cstdint>
#include <mutex>

namespace ps5::gpu_metal {
class TriangleRenderer;
}

struct BundledRunProgress {
  std::atomic<const char*> phase{"Initializing"};
  std::atomic<std::uint64_t> threads{0};
  std::atomic<std::uint64_t> blocks_decoded{0};
  std::atomic<std::uint64_t> blocks_translated{0};
  std::atomic<std::uint64_t> insns{0};
  std::atomic<std::uint64_t> dcbs{0};
  std::atomic<std::uint64_t> flips{0};
  std::atomic<std::uint64_t> metal_submits{0};
  std::atomic<std::uint64_t> metal_errors{0};
  std::atomic<bool> stop_requested{false};
};

struct BundledRunOptions {
  ps5::gpu_metal::TriangleRenderer* external_renderer = nullptr;
  std::mutex* external_renderer_mutex = nullptr;
  BundledRunProgress* progress = nullptr;
};

NSURL* bundled_game_directory();
int launch_bundled_game();
int run_game_flat_ex(const char* game_dir, bool use_bbcpu, std::uint64_t dispatch_budget,
                     const BundledRunOptions* options) noexcept;
