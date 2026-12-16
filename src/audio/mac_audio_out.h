#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ps5audio {

enum class AudioStatus { Ok, NoDevice, DeviceError, NotStarted, BadArgument, AlreadyRunning };

const char* ToString(AudioStatus status);

// macOS audio output for the emulator.
// One producer thread (the AudioOut2 HLE) pushes interleaved float frames into a lock-free ring;
// CoreAudio's render thread pulls them at the device rate. Push never blocks: it accepts what
// fits and returns the number of frames taken. Queue state for the game's pacing comes from
// QueuedFrames / FreeFrames / PlayedFrames, which advance with what CoreAudio actually plays.
class MacAudioOut {
public:
    static constexpr uint32_t kMaxInstances = 8;

    // Shared() is instance 0 (used by the test tone). The AudioOut2 bridge uses one
    // instance per guest port handle, so each ring keeps exactly one producer thread.
    static MacAudioOut& Shared();
    static MacAudioOut& Instance(uint32_t index);

    AudioStatus Start(uint32_t sample_rate, uint32_t channels, uint32_t capacity_frames = 1u << 16);
    void Stop();
    bool Running() const;

    size_t PushFloat(const float* interleaved, size_t frames);
    size_t PushS16(const int16_t* interleaved, size_t frames);

    size_t QueuedFrames() const;
    size_t FreeFrames() const;
    uint64_t PlayedFrames() const;
    uint64_t UnderrunFrames() const;
    uint32_t SampleRate() const { return sample_rate_; }
    uint32_t Channels() const { return channels_; }

    // Test path only (PS5_AUDIO_TEST_TONE=1). Waits for ring space if needed; never call from the HLE.
    AudioStatus PlayTestTone(double hz = 440.0, double seconds = 1.0, float amplitude = 0.2f);

    // Called from the CoreAudio render thread. Realtime-safe: no locks, no allocation.
    void Render(float* out, uint32_t frames);

private:
    MacAudioOut() = default;

    void* unit_ = nullptr;
    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint64_t capacity_ = 0;
    uint64_t mask_ = 0;
    std::vector<float> ring_;
    std::atomic<uint64_t> write_{0};
    std::atomic<uint64_t> read_{0};
    std::atomic<uint64_t> underrun_{0};
    std::atomic<bool> running_{false};
    uint64_t preroll_frames_ = 0;
    uint64_t max_preroll_frames_ = 0;
    bool priming_ = false;
    bool fade_in_pending_ = false;
};

// Format helpers for the HLE side.
void S16ToFloat(const int16_t* in, float* out, size_t samples);

// Downmix interleaved frames to stereo. Handles 1, 2, 6 and 8 channels; LFE is dropped,
// centre and surrounds go in at -3 dB, result clamped to [-1, 1].
// Assumed channel order for 6/8 channels: L, R, C, LFE, Ls, Rs, (Lb, Rb). Confirm against the trace.
void DownmixToStereo(const float* in, uint32_t in_channels, float* out, size_t frames);

}  // namespace ps5audio
