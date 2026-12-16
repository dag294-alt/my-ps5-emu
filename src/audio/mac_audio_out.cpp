#include "mac_audio_out.h"

#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace ps5audio {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr float kMinus3dB = 0.70710678f;

OSStatus RenderProc(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 frames,
                    AudioBufferList* io) {
    if (io == nullptr || io->mNumberBuffers < 1 || io->mBuffers[0].mData == nullptr) return noErr;
    static_cast<MacAudioOut*>(ref)->Render(static_cast<float*>(io->mBuffers[0].mData), frames);
    return noErr;
}

uint64_t RoundUpPow2(uint64_t v) {
    uint64_t p = 1;
    while (p < v) p <<= 1;
    return p;
}

float Clamp1(float v) { return std::min(1.0f, std::max(-1.0f, v)); }

}  // namespace

const char* ToString(AudioStatus status) {
    switch (status) {
        case AudioStatus::Ok: return "ok";
        case AudioStatus::NoDevice: return "no-device";
        case AudioStatus::DeviceError: return "device-error";
        case AudioStatus::NotStarted: return "not-started";
        case AudioStatus::BadArgument: return "bad-argument";
        case AudioStatus::AlreadyRunning: return "already-running";
    }
    return "unknown";
}

MacAudioOut& MacAudioOut::Instance(uint32_t index) {
    static MacAudioOut instances[kMaxInstances];
    return instances[index < kMaxInstances ? index : 0];
}

MacAudioOut& MacAudioOut::Shared() { return Instance(0); }

AudioStatus MacAudioOut::Start(uint32_t sample_rate, uint32_t channels, uint32_t capacity_frames) {
    if (running_.load(std::memory_order_acquire)) return AudioStatus::AlreadyRunning;
    if (sample_rate == 0 || channels == 0 || channels > 8) return AudioStatus::BadArgument;

    capacity_ = RoundUpPow2(std::max<uint64_t>(capacity_frames, 1024));
    mask_ = capacity_ - 1;
    ring_.assign(capacity_ * channels, 0.0f);
    write_.store(0, std::memory_order_relaxed);
    read_.store(0, std::memory_order_relaxed);
    underrun_.store(0, std::memory_order_relaxed);
    sample_rate_ = sample_rate;
    channels_ = channels;
    // General adaptive jitter-buffer pre-roll: start low-latency (512 frames = 10.67 ms) so clean
    // game-mixer ports stay lag-free; step up on genuine underrun (512 -> 1536 -> max, default 3072).
    uint64_t max_preroll = 3072;
    if (const char* env = std::getenv("PS5_AUDIO_PREROLL_FRAMES"); env != nullptr && env[0] != '\0') {
        char* end = nullptr;
        const unsigned long long v = std::strtoull(env, &end, 10);
        if (end != env) max_preroll = static_cast<uint64_t>(v);
    }
    max_preroll_frames_ = std::min<uint64_t>(max_preroll, capacity_ / 2);
    preroll_frames_ = std::min<uint64_t>(512, max_preroll_frames_);
    priming_ = (preroll_frames_ > 0);
    fade_in_pending_ = false;

    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent component = AudioComponentFindNext(nullptr, &desc);
    if (component == nullptr) return AudioStatus::NoDevice;

    AudioUnit unit = nullptr;
    if (AudioComponentInstanceNew(component, &unit) != noErr || unit == nullptr) return AudioStatus::DeviceError;

    AudioStreamBasicDescription format{};
    format.mSampleRate = static_cast<Float64>(sample_rate);
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    format.mChannelsPerFrame = channels;
    format.mBitsPerChannel = 32;
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = channels * static_cast<UInt32>(sizeof(float));
    format.mBytesPerPacket = format.mBytesPerFrame;

    AURenderCallbackStruct callback{RenderProc, this};
    if (AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format,
                             sizeof(format)) != noErr ||
        AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback,
                             sizeof(callback)) != noErr ||
        AudioUnitInitialize(unit) != noErr) {
        AudioComponentInstanceDispose(unit);
        return AudioStatus::DeviceError;
    }

    unit_ = unit;
    running_.store(true, std::memory_order_release);
    if (AudioOutputUnitStart(unit) != noErr) {
        running_.store(false, std::memory_order_release);
        AudioUnitUninitialize(unit);
        AudioComponentInstanceDispose(unit);
        unit_ = nullptr;
        return AudioStatus::DeviceError;
    }
    return AudioStatus::Ok;
}

void MacAudioOut::Stop() {
    if (unit_ == nullptr) return;
    auto unit = static_cast<AudioUnit>(unit_);
    AudioOutputUnitStop(unit);
    AudioUnitUninitialize(unit);
    AudioComponentInstanceDispose(unit);
    unit_ = nullptr;
    running_.store(false, std::memory_order_release);
}

bool MacAudioOut::Running() const { return running_.load(std::memory_order_acquire); }

size_t MacAudioOut::PushFloat(const float* interleaved, size_t frames) {
    if (!running_.load(std::memory_order_acquire) || interleaved == nullptr || frames == 0) return 0;
    const uint64_t w = write_.load(std::memory_order_relaxed);
    const uint64_t r = read_.load(std::memory_order_acquire);
    const uint64_t n = std::min<uint64_t>(frames, capacity_ - (w - r));
    if (n == 0) return 0;
    const uint64_t start = w & mask_;
    const uint64_t first = std::min<uint64_t>(n, capacity_ - start);
    std::memcpy(&ring_[start * channels_], interleaved, first * channels_ * sizeof(float));
    if (n > first) std::memcpy(&ring_[0], interleaved + first * channels_, (n - first) * channels_ * sizeof(float));
    write_.store(w + n, std::memory_order_release);
    return static_cast<size_t>(n);
}

size_t MacAudioOut::PushS16(const int16_t* interleaved, size_t frames) {
    if (!running_.load(std::memory_order_acquire) || interleaved == nullptr) return 0;
    constexpr size_t kChunkFrames = 512;
    float scratch[kChunkFrames * 8];
    size_t taken = 0;
    while (taken < frames) {
        const size_t n = std::min(kChunkFrames, frames - taken);
        S16ToFloat(interleaved + taken * channels_, scratch, n * channels_);
        const size_t accepted = PushFloat(scratch, n);
        taken += accepted;
        if (accepted < n) break;
    }
    return taken;
}

size_t MacAudioOut::QueuedFrames() const {
    const uint64_t w = write_.load(std::memory_order_acquire);
    const uint64_t r = read_.load(std::memory_order_acquire);
    return static_cast<size_t>(w - r);
}

size_t MacAudioOut::FreeFrames() const { return static_cast<size_t>(capacity_) - QueuedFrames(); }

uint64_t MacAudioOut::PlayedFrames() const { return read_.load(std::memory_order_acquire); }

uint64_t MacAudioOut::UnderrunFrames() const { return underrun_.load(std::memory_order_relaxed); }

void MacAudioOut::Render(float* out, uint32_t frames) {
    const uint64_t r = read_.load(std::memory_order_relaxed);
    const uint64_t w = write_.load(std::memory_order_acquire);
    const uint64_t avail = w - r;
    if (priming_) {
        if (avail < preroll_frames_ || avail < frames) {
            std::memset(out, 0, static_cast<size_t>(frames) * channels_ * sizeof(float));
            underrun_.fetch_add(frames, std::memory_order_relaxed);
            return;
        }
        priming_ = false;
        fade_in_pending_ = true;
    }
    const uint64_t n = std::min<uint64_t>(frames, avail);
    if (n > 0) {
        const uint64_t start = r & mask_;
        const uint64_t first = std::min<uint64_t>(n, capacity_ - start);
        std::memcpy(out, &ring_[start * channels_], first * channels_ * sizeof(float));
        if (n > first) std::memcpy(out + first * channels_, &ring_[0], (n - first) * channels_ * sizeof(float));
        if (fade_in_pending_) {
            const uint64_t fade = std::min<uint64_t>(64, n);
            const float denom = static_cast<float>(fade + 1);
            for (uint64_t i = 0; i < fade; ++i) {
                const float g = static_cast<float>(i + 1) / denom;
                for (uint32_t c = 0; c < channels_; ++c) out[i * channels_ + c] *= g;
            }
            fade_in_pending_ = false;
        }
    }
    if (n < frames) {
        if (n > 0) {
            const uint64_t fade = std::min<uint64_t>(64, n);
            const float denom = static_cast<float>(fade + 1);
            const uint64_t base = n - fade;
            for (uint64_t i = 0; i < fade; ++i) {
                const float g = static_cast<float>(fade - i) / denom;
                for (uint32_t c = 0; c < channels_; ++c) out[(base + i) * channels_ + c] *= g;
            }
        }
        std::memset(out + n * channels_, 0, (frames - n) * channels_ * sizeof(float));
        underrun_.fetch_add(frames - n, std::memory_order_relaxed);
        if (max_preroll_frames_ > 0) {
            // Step up pre-roll on genuine underrun: 512 -> 1536 -> max (default 3072).
            if (preroll_frames_ < 1536) preroll_frames_ = std::min<uint64_t>(1536, max_preroll_frames_);
            else preroll_frames_ = max_preroll_frames_;
            priming_ = true;
        }
    }
    read_.store(r + n, std::memory_order_release);
}

AudioStatus MacAudioOut::PlayTestTone(double hz, double seconds, float amplitude) {
    if (!running_.load(std::memory_order_acquire)) return AudioStatus::NotStarted;
    if (hz <= 0.0 || seconds <= 0.0) return AudioStatus::BadArgument;
    constexpr size_t kChunkFrames = 1024;
    float buffer[kChunkFrames * 8];
    const size_t total = static_cast<size_t>(seconds * sample_rate_);
    const double step = 2.0 * kPi * hz / sample_rate_;
    double phase = 0.0;
    size_t done = 0;
    while (done < total) {
        const size_t n = std::min(kChunkFrames, total - done);
        for (size_t i = 0; i < n; ++i) {
            const float v = amplitude * static_cast<float>(std::sin(phase));
            phase += step;
            if (phase > 2.0 * kPi) phase -= 2.0 * kPi;
            for (uint32_t c = 0; c < channels_; ++c) buffer[i * channels_ + c] = v;
        }
        size_t pushed = 0;
        while (pushed < n) {
            pushed += PushFloat(buffer + pushed * channels_, n - pushed);
            if (pushed < n) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        done += n;
    }
    return AudioStatus::Ok;
}

void S16ToFloat(const int16_t* in, float* out, size_t samples) {
    constexpr float kScale = 1.0f / 32768.0f;
    for (size_t i = 0; i < samples; ++i) out[i] = static_cast<float>(in[i]) * kScale;
}

void DownmixToStereo(const float* in, uint32_t in_channels, float* out, size_t frames) {
    for (size_t i = 0; i < frames; ++i) {
        const float* s = in + i * in_channels;
        float l = 0.0f;
        float r = 0.0f;
        switch (in_channels) {
            case 1: l = r = s[0]; break;
            case 2: l = s[0]; r = s[1]; break;
            case 6:
                l = s[0] + kMinus3dB * (s[2] + s[4]);
                r = s[1] + kMinus3dB * (s[2] + s[5]);
                break;
            case 8:
                l = s[0] + kMinus3dB * (s[2] + s[4] + s[6]);
                r = s[1] + kMinus3dB * (s[2] + s[5] + s[7]);
                break;
            default:
                l = s[0];
                r = in_channels > 1 ? s[1] : s[0];
                break;
        }
        out[i * 2] = Clamp1(l);
        out[i * 2 + 1] = Clamp1(r);
    }
}

}  // namespace ps5audio
