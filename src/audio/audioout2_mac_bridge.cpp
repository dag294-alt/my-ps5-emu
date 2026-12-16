#include "audioout2_mac_bridge.h"

#include "mac_audio_out.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps5audio {
namespace {

constexpr uint32_t kMaxPorts = 7;
constexpr uint32_t kChunkFrames = 512;
constexpr uint32_t kMaxChannels = 8;

struct PortState {
    std::atomic<bool> known{false};
    std::atomic<bool> routed{false};
    uint32_t type = 0;
    uint32_t channels = 0;
    uint32_t rate = 48000;
    SampleType sample = SampleType::Float32;
    uint64_t frames_dropped = 0;
    uint64_t level_frames = 0;
    double sum_sq[kMaxChannels] = {};
    float peak = 0.0f;
    float in[kChunkFrames * kMaxChannels] = {};
    float stereo[kChunkFrames * 2] = {};
};

PortState g_ports[kMaxPorts + 1];

bool EnvOn(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}

bool RoutingEnabled() {
    static const bool enabled = EnvOn("PS5_AUDIO_OUT");
    return enabled;
}

bool LevelsEnabled() {
    static const bool enabled = EnvOn("PS5_AUDIO_LEVELS");
    return enabled;
}

bool PortListed(uint32_t handle) {
    const char* v = std::getenv("PS5_AUDIO_PORTS");
    if (v == nullptr || v[0] == '\0') return handle == 1 || handle == 2;
    const char* p = v;
    while (*p != '\0') {
        char* end = nullptr;
        const long n = std::strtol(p, &end, 10);
        if (end == p) break;
        if (n == static_cast<long>(handle)) return true;
        p = end;
        while (*p == ',' || *p == ' ') ++p;
    }
    return false;
}

const char* SampleName(SampleType s) { return s == SampleType::Int16 ? "int16" : "float32"; }

void LogLevels(uint32_t handle, PortState& s) {
    char rms[kMaxChannels * 8 + 1] = {};
    size_t pos = 0;
    for (uint32_t c = 0; c < s.channels && pos + 8 < sizeof(rms); ++c) {
        const double r = std::sqrt(s.sum_sq[c] / static_cast<double>(s.level_frames));
        pos += static_cast<size_t>(std::snprintf(rms + pos, sizeof(rms) - pos, c == 0 ? "%.3f" : " %.3f", r));
    }
    const bool routed = s.routed.load(std::memory_order_acquire);
    if (routed) {
        auto& out = MacAudioOut::Instance(handle);
        std::fprintf(stderr, "[audio-level] port=%u peak=%.3f rms=[%s] dropped=%llu queued=%zu underrun=%llu\n", handle,
                     s.peak, rms, static_cast<unsigned long long>(s.frames_dropped), out.QueuedFrames(),
                     static_cast<unsigned long long>(out.UnderrunFrames()));
    } else {
        std::fprintf(stderr, "[audio-level] port=%u peak=%.3f rms=[%s] (not routed)\n", handle, s.peak, rms);
    }
    std::fill(std::begin(s.sum_sq), std::end(s.sum_sq), 0.0);
    s.peak = 0.0f;
    s.level_frames = 0;
}

}  // namespace

void OnPortCreated(uint32_t handle, uint32_t port_type, uint32_t channels, SampleType sample, uint32_t sample_rate) {
    if (handle == 0 || handle > kMaxPorts || channels == 0 || channels > kMaxChannels) {
        std::fprintf(stderr, "[audio-bridge] port=%u ignored (type=%u ch=%u)\n", handle, port_type, channels);
        return;
    }
    PortState& s = g_ports[handle];
    s.type = port_type;
    s.channels = channels;
    s.sample = sample;
    s.rate = sample_rate != 0 ? sample_rate : 48000;
    s.frames_dropped = 0;
    s.level_frames = 0;
    std::fill(std::begin(s.sum_sq), std::end(s.sum_sq), 0.0);
    s.peak = 0.0f;

    bool route = RoutingEnabled() && PortListed(handle);
    AudioStatus status = AudioStatus::Ok;
    if (route) {
        status = MacAudioOut::Instance(handle).Start(s.rate, 2);
        if (status == AudioStatus::AlreadyRunning) status = AudioStatus::Ok;
        route = status == AudioStatus::Ok;
    }
    s.routed.store(route, std::memory_order_release);
    s.known.store(true, std::memory_order_release);
    std::fprintf(stderr, "[audio-bridge] port=%u type=%u ch=%u %s rate=%u route=%s%s%s\n", handle, port_type, channels,
                 SampleName(sample), s.rate, route ? "yes" : "no", status == AudioStatus::Ok ? "" : " start=",
                 status == AudioStatus::Ok ? "" : ToString(status));
}

void OnPortGrain(uint32_t handle, const void* data, uint32_t frames) {
    if (handle == 0 || handle > kMaxPorts || data == nullptr || frames == 0) return;
    PortState& s = g_ports[handle];
    if (!s.known.load(std::memory_order_acquire)) return;
    const bool route = s.routed.load(std::memory_order_acquire);
    const bool levels = LevelsEnabled();
    if (!route && !levels) return;

    const uint32_t ch = s.channels;
    uint32_t done = 0;
    while (done < frames) {
        const uint32_t n = std::min(kChunkFrames, frames - done);
        const size_t samples = static_cast<size_t>(n) * ch;
        if (s.sample == SampleType::Int16) {
            S16ToFloat(static_cast<const int16_t*>(data) + static_cast<size_t>(done) * ch, s.in, samples);
        } else {
            std::memcpy(s.in, static_cast<const float*>(data) + static_cast<size_t>(done) * ch, samples * sizeof(float));
        }
        if (levels) {
            for (uint32_t i = 0; i < n; ++i) {
                for (uint32_t c = 0; c < ch; ++c) {
                    const float v = s.in[i * ch + c];
                    s.sum_sq[c] += static_cast<double>(v) * v;
                    s.peak = std::max(s.peak, std::fabs(v));
                }
            }
        }
        if (route) {
            DownmixToStereo(s.in, ch, s.stereo, n);
            const size_t pushed = MacAudioOut::Instance(handle).PushFloat(s.stereo, n);
            s.frames_dropped += n - pushed;
        }
        done += n;
    }
    if (levels) {
        s.level_frames += frames;
        if (s.level_frames >= s.rate) LogLevels(handle, s);
    }
}

}  // namespace ps5audio
