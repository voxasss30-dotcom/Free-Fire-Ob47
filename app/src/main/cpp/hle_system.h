#pragma once

#include "gles3_renderer.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace t3b {

/**
 * Official PSP hardware memory map + core HLE primitives (sceDisplay*, sceKernel*, sceGe*
 * display-list interpreter foundation) ready to bind straight to verified NIDs from
 * `psp_real_imports.json`.
 *
 * Contains zero fabricated game offsets or NIDs.
 */
class HleSystem {
public:
    static constexpr uint32_t kScratchpadBase = 0x00010000u;
    static constexpr uint32_t kScratchpadSize = 0x00004000u;  // 16 KB
    static constexpr uint32_t kVramBase = 0x04000000u;
    static constexpr uint32_t kVramSize = 0x00200000u;        // 2 MB
    static constexpr uint32_t kUserRamBase = 0x08000000u;
    static constexpr uint32_t kUserRamSize = 0x02000000u;     // 32 MB

    explicit HleSystem(Gles3Renderer& renderer);

    void Reset(uint32_t heap_start_addr);
    void SetTargetFps(int fps);

    // Safe PSP virtual address translation (strips uncached/kernel mirror bits 0x40000000 / 0x80000000)
    uint8_t* TranslatePtr(uint32_t psp_addr, uint32_t min_bytes = 1);
    const uint8_t* TranslatePtr(uint32_t psp_addr, uint32_t min_bytes = 1) const;

    // sceDisplay*
    int32_t SceDisplaySetMode(int32_t mode, int32_t width, int32_t height);
    int32_t SceDisplaySetFrameBuf(uint32_t topaddr, int32_t bufferwidth, int32_t pixelformat, int32_t sync);
    int32_t SceDisplayWaitVblankStart();

    // sceKernel*
    uint32_t SceKernelGetSystemTimeLow() const;
    int64_t SceKernelGetSystemTimeWide() const;
    int32_t SceKernelDelayThread(uint32_t usec);
    int32_t SceKernelAllocPartitionMemory(uint32_t size, uint32_t align = 16);
    uint32_t SceKernelGetBlockHeadAddr(int32_t uid) const;

    // sceGe* command-list queue & structural opcode walker (ready for GLES 3.0 3D backend)
    int32_t SceGeListEnQueue(uint32_t list_addr, uint32_t stall_addr);
    int32_t SceGeListSync(int32_t qid);
    uint32_t GetLastGeOpcodeCount() const { return last_ge_ops_.load(std::memory_order_relaxed); }

    uint32_t GetFrameBufAddr() const { return fb_addr_.load(std::memory_order_relaxed); }
    uint32_t GetVblankCount() const { return vblank_count_.load(std::memory_order_relaxed); }

private:
    struct MemBlock {
        uint32_t addr = 0;
        uint32_t size = 0;
    };

    void ExecuteGeList(uint32_t list_addr, uint32_t stall_addr);

    Gles3Renderer& renderer_;
    std::vector<uint8_t> scratchpad_;
    std::vector<uint8_t> vram_;
    std::vector<uint8_t> ram_;

    mutable std::mutex mutex_;
    uint32_t heap_cursor_ = 0x08CC0000u;
    int32_t next_uid_ = 1;
    std::unordered_map<int32_t, MemBlock> blocks_;

    std::atomic<uint32_t> fb_addr_{0x04000000u};
    std::atomic<uint32_t> fb_stride_{512u};
    std::atomic<uint32_t> fb_fmt_{static_cast<uint32_t>(PspPixelFormat::ABGR8888)};
    std::atomic<uint32_t> vblank_count_{0u};
    std::atomic<uint32_t> last_ge_ops_{0u};
    std::atomic<int> target_fps_{60};
    int64_t boot_time_us_ = 0;
    int32_t next_ge_qid_ = 1;
    uint32_t ge_base_addr_ = 0;
};

}  // namespace t3b
