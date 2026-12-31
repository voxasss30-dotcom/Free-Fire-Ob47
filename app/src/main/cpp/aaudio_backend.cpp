#include "aaudio_backend.h"

#include <android/log.h>

#include <algorithm>
#include <cstring>

#define LOG_TAG "T3B_AAUDIO"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace t3b {

AAudioBackend::AAudioBackend() : ring_(kRingFrames * kChannels, 0) {}

AAudioBackend::~AAudioBackend() {
    Stop();
}

bool AAudioBackend::Start() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t result = AAudio_createStreamBuilder(&builder);
    if (result != AAUDIO_OK || !builder) {
        LOGE("AAudio_createStreamBuilder failed: %d", result);
        return false;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSampleRate(builder, kSampleRate);
    AAudioStreamBuilder_setChannelCount(builder, kChannels);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setDataCallback(builder, &AAudioBackend::DataCallback, this);
    AAudioStreamBuilder_setErrorCallback(builder, &AAudioBackend::ErrorCallback, this);

    result = AAudioStreamBuilder_openStream(builder, &stream_);
    AAudioStreamBuilder_delete(builder);
    if (result != AAUDIO_OK || !stream_) {
        LOGE("AAudioStreamBuilder_openStream failed: %d", result);
        stream_ = nullptr;
        return false;
    }

    Flush();
    result = AAudioStream_requestStart(stream_);
    if (result != AAUDIO_OK) {
        LOGE("AAudioStream_requestStart failed: %d", result);
        AAudioStream_close(stream_);
        stream_ = nullptr;
        return false;
    }

    running_.store(true, std::memory_order_release);
    LOGI("AAudio started: %d Hz, %d ch, burst=%d frames",
         AAudioStream_getSampleRate(stream_),
         AAudioStream_getChannelCount(stream_),
         AAudioStream_getFramesPerBurst(stream_));
    return true;
}

void AAudioBackend::Stop() {
    running_.store(false, std::memory_order_release);
    if (stream_) {
        AAudioStream_requestStop(stream_);
        AAudioStream_close(stream_);
        stream_ = nullptr;
    }
    Flush();
}

void AAudioBackend::SetPaused(bool paused) {
    paused_.store(paused, std::memory_order_relaxed);
    if (paused) {
        Flush();
    }
}

void AAudioBackend::SetEnabled(bool enabled) {
    enabled_.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        Flush();
    }
}

void AAudioBackend::Flush() {
    read_pos_.store(0, std::memory_order_relaxed);
    write_pos_.store(0, std::memory_order_release);
}

size_t AAudioBackend::PushFrames(const int16_t* interleaved_stereo, size_t frame_count) {
    if (!interleaved_stereo || frame_count == 0) return 0;
    if (!running_.load(std::memory_order_relaxed) ||
        !enabled_.load(std::memory_order_relaxed) ||
        paused_.load(std::memory_order_relaxed)) {
        return frame_count;  // Silently consume when muted/paused
    }

    const size_t w = write_pos_.load(std::memory_order_relaxed);
    const size_t r = read_pos_.load(std::memory_order_acquire);
    const size_t used = w - r;
    const size_t free_frames = (used < kRingFrames) ? (kRingFrames - used - 1) : 0;
    const size_t to_write = std::min(frame_count, free_frames);

    constexpr size_t kMask = kRingFrames - 1;
    for (size_t i = 0; i < to_write; ++i) {
        const size_t dst = ((w + i) & kMask) * kChannels;
        ring_[dst] = interleaved_stereo[i * kChannels];
        ring_[dst + 1] = interleaved_stereo[i * kChannels + 1];
    }

    write_pos_.store(w + to_write, std::memory_order_release);
    return to_write;
}

aaudio_data_callback_result_t AAudioBackend::DataCallback(
    AAudioStream* /*stream*/, void* user_data, void* audio_data, int32_t num_frames) {
    auto* self = static_cast<AAudioBackend*>(user_data);
    auto* out = static_cast<int16_t*>(audio_data);
    const size_t wanted = num_frames > 0 ? static_cast<size_t>(num_frames) : 0;

    if (!self || wanted == 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    if (!self->enabled_.load(std::memory_order_relaxed) ||
        self->paused_.load(std::memory_order_relaxed)) {
        std::memset(out, 0, wanted * kChannels * sizeof(int16_t));
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    const size_t r = self->read_pos_.load(std::memory_order_relaxed);
    const size_t w = self->write_pos_.load(std::memory_order_acquire);
    const size_t avail = w - r;
    const size_t to_read = std::min(wanted, avail);

    constexpr size_t kMask = kRingFrames - 1;
    for (size_t i = 0; i < to_read; ++i) {
        const size_t src = ((r + i) & kMask) * kChannels;
        out[i * kChannels] = self->ring_[src];
        out[i * kChannels + 1] = self->ring_[src + 1];
    }
    if (to_read < wanted) {
        std::memset(out + to_read * kChannels, 0, (wanted - to_read) * kChannels * sizeof(int16_t));
    }

    self->read_pos_.store(r + to_read, std::memory_order_release);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AAudioBackend::ErrorCallback(
    AAudioStream* /*stream*/, void* /*user_data*/, aaudio_result_t error) {
    LOGE("AAudio stream error callback: %d (device disconnect or routing change)", error);
}

}  // namespace t3b
