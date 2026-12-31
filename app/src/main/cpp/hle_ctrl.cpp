#include "hle_ctrl.h"

#include <chrono>

namespace t3b {

namespace {

uint32_t NowMicros32() {
    using namespace std::chrono;
    return static_cast<uint32_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() & 0xFFFFFFFFu
    );
}

}  // namespace

void HleCtrl::SetTouchState(uint32_t buttons_mask, uint8_t lx, uint8_t ly) {
    buttons_.store(buttons_mask, std::memory_order_relaxed);
    lx_.store(lx, std::memory_order_relaxed);
    ly_.store(ly, std::memory_order_relaxed);
}

int32_t HleCtrl::SceCtrlSetSamplingCycle(int32_t cycle) {
    return cycle_.exchange(cycle, std::memory_order_relaxed);
}

int32_t HleCtrl::SceCtrlSetSamplingMode(int32_t mode) {
    return mode_.exchange(mode, std::memory_order_relaxed);
}

int32_t HleCtrl::SceCtrlPeekBufferPositive(SceCtrlData* pad_data, int32_t count) {
    if (!pad_data || count <= 0) return 0;
    const uint32_t ts = NowMicros32();
    const uint32_t btn = buttons_.load(std::memory_order_relaxed);
    const bool analog = mode_.load(std::memory_order_relaxed) != 0;
    const uint8_t lx = analog ? lx_.load(std::memory_order_relaxed) : 128;
    const uint8_t ly = analog ? ly_.load(std::memory_order_relaxed) : 128;
    for (int32_t i = 0; i < count; ++i) {
        pad_data[i].time_stamp = ts;
        pad_data[i].buttons = btn;
        pad_data[i].lx = lx;
        pad_data[i].ly = ly;
        for (int j = 0; j < 6; ++j) pad_data[i].rsrv[j] = 0;
    }
    return count;
}

int32_t HleCtrl::SceCtrlReadBufferPositive(SceCtrlData* pad_data, int32_t count) {
    return SceCtrlPeekBufferPositive(pad_data, count);
}

}  // namespace t3b
