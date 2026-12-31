#pragma once

#include <aaudio/AAudio.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace t3b {

/**
 * Low-latency stereo 16-bit PCM audio backend using official Android NDK AAudio (minSdk 26).
 * Uses a lock-free SPSC ring buffer so the PSP game/audio thread never blocks on audio output.
 */
class AAudioBackend {
public:
    static constexpr int32_t kSampleRate = 44100;
    static constexpr int32_t kChannels = 2;
    static constexpr size_t kRingFrames = 16384;  // ~371 ms stereo buffer (power of 2)

    AAudioBackend();
    ~AAudioBackend();

    bool Start();
    void Stop();
    void SetPaused(bool paused);
    void SetEnabled(bool enabled);
    bool IsEnabled() const { return enabled_.load(std::memory_order_relaxed); }

    // Push interleaved stereo S16LE frames from sceAudioOutput* HLE.
    // Returns number of frames actually queued.
    size_t PushFrames(const int16_t* interleaved_stereo, size_t frame_count);

    // Clear queued audio (e.g. on pause/reset).
    void Flush();

private:
    static aaudio_data_callback_result_t DataCallback(
        AAudioStream* stream, void* user_data, void* audio_data, int32_t num_frames);
    static void ErrorCallback(
        AAudioStream* stream, void* user_data, aaudio_result_t error);

    AAudioStream* stream_ = nullptr;
    std::vector<int16_t> ring_;  // size = kRingFrames * kChannels
    std::atomic<size_t> write_pos_{0};
    std::atomic<size_t> read_pos_{0};
    std::atomic<bool> enabled_{true};
    std::atomic<bool> paused_{false};
    std::atomic<bool> running_{false};
};

}  // namespace t3b
