// Plays a 1-second 440 Hz test tone shortly after startup when PS5_AUDIO_TEST_TONE=1 is set.
// Lives in its own file so main.mm doesn't need editing: it runs automatically once this file
// is part of the app target. Does nothing when the variable is unset or "0".
#include "mac_audio_out.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

struct AudioTestToneHook {
    AudioTestToneHook() {
        const char* flag = std::getenv("PS5_AUDIO_TEST_TONE");
        if (flag == nullptr || flag[0] == '\0' || flag[0] == '0') return;
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            auto& out = ps5audio::MacAudioOut::Shared();
            const auto status = out.Start(48000, 2);
            std::fprintf(stderr, "[audio-test] start=%s\n", ps5audio::ToString(status));
            if (status != ps5audio::AudioStatus::Ok) return;
            out.PlayTestTone();
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            std::fprintf(stderr, "[audio-test] played=%llu underrun=%llu\n",
                         static_cast<unsigned long long>(out.PlayedFrames()),
                         static_cast<unsigned long long>(out.UnderrunFrames()));
        }).detach();
    }
};

AudioTestToneHook g_audio_test_tone_hook;

}  // namespace
