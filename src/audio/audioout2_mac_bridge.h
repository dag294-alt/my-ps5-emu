#pragma once

#include <cstdint>

// Bridge from the AudioOut2 HLE to macOS output (ps5audio::MacAudioOut).
// The HLE calls two functions; everything else (format conversion, downmix, routing,
// level logging) happens here. Nothing in this file blocks or throws.
//
// Environment switches (read once):
//   PS5_AUDIO_OUT=1        route ports to the speakers (default: off)
//   PS5_AUDIO_PORTS=1,2    which port handles to route (default: 1,2)
//   PS5_AUDIO_LEVELS=1     log per-port, per-channel levels once per second (works without routing)
namespace ps5audio {

enum class SampleType : uint32_t { Float32 = 0, Int16 = 1 };

// Call once per successful PortCreate, after the port handle is assigned.
void OnPortCreated(uint32_t port_handle, uint32_t port_type, uint32_t channels, SampleType sample,
                   uint32_t sample_rate);

// Call once per port per grain, where capture() reads that port's data pointer
// (the one set by PortSetAttributes attribute 0). `data` points at `frames` interleaved
// frames in the port's own format.
void OnPortGrain(uint32_t port_handle, const void* data, uint32_t frames);

}  // namespace ps5audio
