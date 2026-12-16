#include "ps5/hle_os/audioout2_queue.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <limits>
#include <thread>

using namespace ps5::hle_os;
using R = AudioOut2QueueResult;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

int main() {
  AudioOut2Queues queues;
  AudioOut2Queues::Handle a = 0, b = 0;
  AudioOut2QueueLevel level{};
  const std::array<std::byte, 4> original{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
  auto pcm = original;
  std::array<std::byte, 4> captured{};
  CHECK(queues.create({4, 480, 48000, 4}, a) == R::Ok);
  CHECK(queues.create({2, 960, 48000, 0}, b) == R::Ok);
  CHECK(a != b);
  CHECK(queues.level(a, 0, level) == R::Ok && level.queued == 0 && level.available == 4);
  CHECK(queues.push(a, 0, {}) == R::InvalidPcm);
  for (int i = 0; i < 4; ++i) CHECK(queues.push(a, 0, pcm) == R::Ok);
  pcm.fill(std::byte{9});  // Guest can reuse its source as soon as Push returns.
  CHECK(queues.copy_front(a, 0, captured) == R::Ok && captured == original);
  CHECK(queues.push(a, 0, pcm) == R::Full);
  CHECK(queues.level(a, 9999999, level) == R::Ok && level.queued == 4 && level.available == 0);
  CHECK(queues.level(a, 10000000, level) == R::Ok && level.queued == 3 && level.available == 1);
  CHECK(queues.push(a, 10000000, pcm) == R::Ok);  // Ring wraps, old grains stay intact.
  CHECK(queues.copy_front(a, 10000000, captured) == R::Ok && captured == original);
  CHECK(queues.level(a, 35000000, level) == R::Ok && level.queued == 2);
  CHECK(queues.level(a, 40000000, level) == R::Ok && level.queued == 1);
  CHECK(queues.copy_front(a, 40000000, captured) == R::Ok && captured == pcm);
  CHECK(queues.level(b, 40000000, level) == R::Ok && level.queued == 0 && level.available == 2);
  CHECK(queues.push(b, 40000000, {}) == R::Ok);
  CHECK(queues.level(b, 50000000, level) == R::Ok && level.queued == 1);
  CHECK(queues.level(b, 60000000, level) == R::Ok && level.queued == 0);

  // A late poll drains all completed grains, but a fresh push receives no idle credit.
  CHECK(queues.level(a, 1000000000, level) == R::Ok && level.queued == 0);
  CHECK(queues.copy_front(a, 1000000000, captured) == R::Empty);
  CHECK(queues.push(a, 1000000000, pcm) == R::Ok);
  CHECK(queues.level(a, 1009999999, level) == R::Ok && level.queued == 1);
  CHECK(queues.level(a, 100, level) == R::Ok && level.queued == 1); // Regressed clock.
  CHECK(queues.level(a, 1010000000, level) == R::Ok && level.queued == 0);

  // 256 / 48000 has fractional nanoseconds. Retaining the fractional clock
  // prevents one buffer per poll from gradually drifting ahead of playback.
  AudioOut2Queues::Handle fractional = 0;
  CHECK(queues.create({4, 256, 48000, 0}, fractional) == R::Ok);
  for (int i = 0; i < 4; ++i) CHECK(queues.push(fractional, 0, {}) == R::Ok);
  for (std::uint64_t i = 1; i <= 10000; ++i) {
    const auto finish = (i * 256000000000ULL + 47999) / 48000;
    CHECK(queues.level(fractional, finish - 1, level) == R::Ok && level.queued == 4);
    CHECK(queues.level(fractional, finish, level) == R::Ok && level.queued == 3);
    CHECK(queues.push(fractional, finish, {}) == R::Ok);
  }
  CHECK(queues.level(fractional, std::numeric_limits<std::uint64_t>::max(), level) == R::Ok && level.queued == 0);

  // A depth-one blocking producer refills shortly after each deadline. Carry
  // fractional nanoseconds across empty observations, including intervening polls.
  AudioOut2Queues::Handle paced = 0;
  CHECK(queues.create({1, 512, 48000, 0}, paced) == R::Ok);
  CHECK(queues.push(paced, 0, {}) == R::Ok);
  std::uint64_t refill = 0, deadline = 0;
  for (std::uint64_t grain = 1; grain <= 1000; ++grain) {
    CHECK(queues.next_completion(paced, refill, deadline) == R::Ok);
    CHECK(deadline == (grain * 512000000000ULL + 47999) / 48000);
    refill = deadline + 620000;
    CHECK(queues.level(paced, refill, level) == R::Ok && level.queued == 0);
    CHECK(queues.push(paced, refill, {}) == R::Ok);
  }

  // A poll at completion followed by a long idle gap must start a new epoch.
  CHECK(queues.next_completion(paced, refill, deadline) == R::Ok);
  CHECK(queues.level(paced, deadline, level) == R::Ok && level.queued == 0);
  refill = deadline + 1000000000ULL;
  CHECK(queues.push(paced, refill, {}) == R::Ok);
  CHECK(queues.next_completion(paced, refill, deadline) == R::Ok);
  CHECK(deadline == refill + 10666667);

  // Exactly one whole grain of idle time also starts a new epoch.
  AudioOut2Queues::Handle integral = 0;
  CHECK(queues.create({1, 480, 48000, 0}, integral) == R::Ok);
  CHECK(queues.push(integral, 0, {}) == R::Ok);
  CHECK(queues.push(integral, 20000000, {}) == R::Ok);
  CHECK(queues.next_completion(integral, 20000000, deadline) == R::Ok && deadline == 30000000);

  // Advance cannot submit additional audio or sleep/yield under the guest lock.
  CHECK(queues.push(b, 1000000000, {}) == R::Ok);
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 2000; ++i) CHECK(queues.advance(b, 1000000000) == R::Ok);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK(elapsed < std::chrono::milliseconds(100));
  CHECK(queues.level(b, 1000000000, level) == R::Ok && level.queued == 1);
  std::printf("2000 queue Advance calls: %.3f ms\n", std::chrono::duration<double, std::milli>(elapsed).count());

  CHECK(queues.destroy(a) == R::Ok);
  CHECK(queues.destroy(a) == R::InvalidHandle);
  CHECK(queues.advance(a, 0) == R::InvalidHandle);
  CHECK(queues.push(a, 0, pcm) == R::InvalidHandle);
  CHECK(queues.level(a, 0, level) == R::InvalidHandle);
  AudioOut2Queues::Handle replacement = 0;
  CHECK(queues.create({1, 256, 48000, 0}, replacement) == R::Ok && replacement != a);
  CHECK(queues.level(replacement, 0, level) == R::Ok && level.queued == 0);
  AudioOut2Queues::Handle invalid = 123;
  CHECK(queues.create({0, 256, 48000, 0}, invalid) == R::InvalidConfig && invalid == 123);
  CHECK(queues.create({65, 256, 48000, 0}, invalid) == R::InvalidConfig);
  CHECK(queues.create({1, 0, 48000, 0}, invalid) == R::InvalidConfig);
  CHECK(queues.create({1, 256, 0, 0}, invalid) == R::InvalidConfig);
  CHECK(queues.create({64, 256, 48000, std::numeric_limits<std::size_t>::max()}, invalid) == R::InvalidConfig);

  // Concurrent feeders cannot exceed depth. Contended operations return Busy;
  // no host wait loop is hidden inside the queue.
  AudioOut2Queues concurrent;
  AudioOut2Queues::Handle concurrent_handle = 0;
  CHECK(concurrent.create({64, 256, 48000, 0}, concurrent_handle) == R::Ok);
  std::atomic<int> accepted{0}, failures{0};
  auto producer = [&] {
    for (int i = 0; i < 2000; ++i) {
      const auto result = concurrent.push(concurrent_handle, 0, {});
      if (result == R::Ok) ++accepted;
      else if (result != R::Full && result != R::Busy) ++failures;
    }
  };
  std::thread first(producer), second(producer);
  first.join(); second.join();
  CHECK(failures == 0 && accepted == 64);
  CHECK(concurrent.level(concurrent_handle, 0, level) == R::Ok && level.queued == 64);
  AudioOut2Queues capacity;
  for (std::size_t i = 0; i < AudioOut2Queues::kMaxContexts; ++i)
    CHECK(capacity.create({1, 256, 48000, 0}, invalid) == R::Ok);
  CHECK(capacity.create({1, 256, 48000, 0}, invalid) == R::NoCapacity);
  return 0;
}
