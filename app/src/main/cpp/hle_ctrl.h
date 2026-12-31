#pragma once

#include <atomic>
#include <cstdint>

namespace t3b {

// Binary-compatible PSP SceCtrlData structure
struct SceCtrlData {
    uint32_t time_stamp = 0;
    uint32_t buttons = 0;
    uint8_t lx = 128;
    uint8_t ly = 128;
    uint8_t rsrv[6] = {0, 0, 0, 0, 0, 0};
};

class HleCtrl {
public:
    HleCtrl() = default;

    void SetTouchState(uint32_t buttons_mask, uint8_t lx, uint8_t ly);

    int32_t SceCtrlSetSamplingCycle(int32_t cycle);
    int32_t SceCtrlSetSamplingMode(int32_t mode);
    int32_t SceCtrlPeekBufferPositive(SceCtrlData* pad_data, int32_t count);
    int32_t SceCtrlReadBufferPositive(SceCtrlData* pad_data, int32_t count);

    uint32_t GetButtons() const { return buttons_.load(std::memory_order_relaxed); }
    uint8_t GetLx() const { return lx_.load(std::memory_order_relaxed); }
    uint8_t GetLy() const { return ly_.load(std::memory_order_relaxed); }

private:
    std::atomic<uint32_t> buttons_{0};
    std::atomic<uint8_t> lx_{128};
    std::atomic<uint8_t> ly_{128};
    std::atomic<int32_t> cycle_{0};
    std::atomic<int32_t> mode_{1};  // 1 = PSP_CTRL_MODE_ANALOG
};

}  // namespace t3b
