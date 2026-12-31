#include "hle_system.h"

#include <android/log.h>

#include <chrono>
#include <cstring>
#include <thread>

#define LOG_TAG "T3B_SYS"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace t3b {

namespace {

int64_t MonotonicMicros() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

inline uint32_t AlignUp(uint32_t val, uint32_t align) {
    if (align == 0) return val;
    return (val + align - 1u) & ~(align - 1u);
}

// Official PSP GE command opcodes (bits 31..24)
constexpr uint32_t kGeNop = 0x00u;
constexpr uint32_t kGeVaddr = 0x01u;
constexpr uint32_t kGeIaddr = 0x02u;
constexpr uint32_t kGeJump = 0x08u;
constexpr uint32_t kGeCall = 0x0Au;
constexpr uint32_t kGeRet = 0x0Bu;
constexpr uint32_t kGeEnd = 0x0Cu;
constexpr uint32_t kGeFinish = 0x0Fu;
constexpr uint32_t kGeBase = 0x10u;

}  // namespace

HleSystem::HleSystem(Gles3Renderer& renderer)
    : renderer_(renderer),
      scratchpad_(kScratchpadSize, 0),
      vram_(kVramSize, 0),
      ram_(kUserRamSize, 0),
      boot_time_us_(MonotonicMicros()) {}

void HleSystem::Reset(uint32_t heap_start_addr) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::fill(scratchpad_.begin(), scratchpad_.end(), 0);
    std::fill(vram_.begin(), vram_.end(), 0);
    std::fill(ram_.begin(), ram_.end(), 0);
    blocks_.clear();
    next_uid_ = 1;
    heap_cursor_ = AlignUp(heap_start_addr, 64u);
    if (heap_cursor_ < kUserRamBase || heap_cursor_ >= kUserRamBase + kUserRamSize) {
        heap_cursor_ = 0x08CC0000u;
    }
    boot_time_us_ = MonotonicMicros();
    vblank_count_.store(0u, std::memory_order_relaxed);
    last_ge_ops_.store(0u, std::memory_order_relaxed);
    ge_base_addr_ = 0;
    LOGI("PSP memory initialized: RAM=32MB VRAM=2MB Scratchpad=16KB heap_start=0x%08X", heap_cursor_);
}

void HleSystem::SetTargetFps(int fps) {
    target_fps_.store(fps == 30 ? 30 : 60, std::memory_order_relaxed);
}

uint8_t* HleSystem::TranslatePtr(uint32_t psp_addr, uint32_t min_bytes) {
    const uint32_t phys = psp_addr & 0x1FFFFFFFu;
    if (phys >= kUserRamBase && phys + min_bytes <= kUserRamBase + kUserRamSize && phys + min_bytes >= phys) {
        return ram_.data() + (phys - kUserRamBase);
    }
    if (phys >= kVramBase && phys + min_bytes <= kVramBase + kVramSize && phys + min_bytes >= phys) {
        return vram_.data() + (phys - kVramBase);
    }
    if (phys >= kScratchpadBase && phys + min_bytes <= kScratchpadBase + kScratchpadSize && phys + min_bytes >= phys) {
        return scratchpad_.data() + (phys - kScratchpadBase);
    }
    return nullptr;
}

const uint8_t* HleSystem::TranslatePtr(uint32_t psp_addr, uint32_t min_bytes) const {
    const uint32_t phys = psp_addr & 0x1FFFFFFFu;
    if (phys >= kUserRamBase && phys + min_bytes <= kUserRamBase + kUserRamSize && phys + min_bytes >= phys) {
        return ram_.data() + (phys - kUserRamBase);
    }
    if (phys >= kVramBase && phys + min_bytes <= kVramBase + kVramSize && phys + min_bytes >= phys) {
        return vram_.data() + (phys - kVramBase);
    }
    if (phys >= kScratchpadBase && phys + min_bytes <= kScratchpadBase + kScratchpadSize && phys + min_bytes >= phys) {
        return scratchpad_.data() + (phys - kScratchpadBase);
    }
    return nullptr;
}

int32_t HleSystem::SceDisplaySetMode(int32_t /*mode*/, int32_t width, int32_t height) {
    LOGI("sceDisplaySetMode(%dx%d)", width, height);
    return 0;
}

int32_t HleSystem::SceDisplaySetFrameBuf(uint32_t topaddr, int32_t bufferwidth, int32_t pixelformat, int32_t /*sync*/) {
    if (topaddr == 0 || bufferwidth <= 0) {
        return 0;
    }
    const uint32_t stride_px = static_cast<uint32_t>(bufferwidth);
    const PspPixelFormat fmt = static_cast<PspPixelFormat>(static_cast<uint32_t>(pixelformat) & 0x3u);
    const uint32_t bpp = (fmt == PspPixelFormat::ABGR8888) ? 4u : 2u;
    const uint32_t needed_bytes = stride_px * Gles3Renderer::kPspHeight * bpp;

    fb_addr_.store(topaddr, std::memory_order_relaxed);
    fb_stride_.store(stride_px, std::memory_order_relaxed);
    fb_fmt_.store(static_cast<uint32_t>(fmt), std::memory_order_relaxed);

    const uint8_t* ptr = TranslatePtr(topaddr, needed_bytes);
    if (ptr) {
        renderer_.SubmitFramebuffer(ptr, stride_px, fmt);
    }
    return 0;
}

int32_t HleSystem::SceDisplayWaitVblankStart() {
    const int fps = target_fps_.load(std::memory_order_relaxed);
    const auto period = (fps == 30) ? std::chrono::microseconds(33333) : std::chrono::microseconds(16667);
    std::this_thread::sleep_for(period);
    vblank_count_.fetch_add(1u, std::memory_order_relaxed);
    return 0;
}

uint32_t HleSystem::SceKernelGetSystemTimeLow() const {
    return static_cast<uint32_t>(SceKernelGetSystemTimeWide() & 0xFFFFFFFFLL);
}

int64_t HleSystem::SceKernelGetSystemTimeWide() const {
    return MonotonicMicros() - boot_time_us_;
}

int32_t HleSystem::SceKernelDelayThread(uint32_t usec) {
    if (usec > 0) {
        // Cap single sleep at 250 ms so pause/destroy remains responsive
        const uint32_t capped = usec > 250000u ? 250000u : usec;
        std::this_thread::sleep_for(std::chrono::microseconds(capped));
    }
    return 0;
}

int32_t HleSystem::SceKernelAllocPartitionMemory(uint32_t size, uint32_t align) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (size == 0) return -1;
    const uint32_t aligned_addr = AlignUp(heap_cursor_, align < 16u ? 16u : align);
    if (aligned_addr + size > kUserRamBase + kUserRamSize || aligned_addr + size < aligned_addr) {
        return -1;
    }
    const int32_t uid = next_uid_++;
    blocks_[uid] = MemBlock{aligned_addr, size};
    heap_cursor_ = aligned_addr + size;
    return uid;
}

uint32_t HleSystem::SceKernelGetBlockHeadAddr(int32_t uid) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = blocks_.find(uid);
    if (it == blocks_.end()) return 0u;
    return it->second.addr;
}

int32_t HleSystem::SceGeListEnQueue(uint32_t list_addr, uint32_t stall_addr) {
    ExecuteGeList(list_addr, stall_addr);
    return next_ge_qid_++;
}

int32_t HleSystem::SceGeListSync(int32_t /*qid*/) {
    return 0;
}

void HleSystem::ExecuteGeList(uint32_t list_addr, uint32_t stall_addr) {
    uint32_t pc = list_addr & 0x1FFFFFFFu;
    const uint32_t stall = stall_addr & 0x1FFFFFFFu;
    uint32_t call_stack[64]{};
    int sp = 0;
    uint32_t ops = 0;
    constexpr uint32_t kMaxOps = 262144u;  // Guard against malformed loops

    while (ops < kMaxOps) {
        if (stall != 0 && pc == stall) break;
        const uint8_t* ptr = TranslatePtr(pc, 4u);
        if (!ptr) break;

        uint32_t word = 0;
        std::memcpy(&word, ptr, 4u);
        pc += 4u;
        ++ops;

        const uint32_t cmd = (word >> 24) & 0xFFu;
        const uint32_t data = word & 0x00FFFFFFu;

        switch (cmd) {
            case kGeNop:
                break;
            case kGeBase:
                ge_base_addr_ = (data << 8) & 0x0F000000u;
                break;
            case kGeVaddr:
            case kGeIaddr:
                // Captured for upcoming GLES 3.0 3D vertex/index translator
                break;
            case kGeJump:
                pc = (ge_base_addr_ | data) & 0x1FFFFFFCu;
                break;
            case kGeCall:
                if (sp < 64) {
                    call_stack[sp++] = pc;
                    pc = (ge_base_addr_ | data) & 0x1FFFFFFCu;
                }
                break;
            case kGeRet:
                if (sp > 0) {
                    pc = call_stack[--sp];
                } else {
                    last_ge_ops_.store(ops, std::memory_order_relaxed);
                    return;
                }
                break;
            case kGeFinish:
            case kGeEnd:
                last_ge_ops_.store(ops, std::memory_order_relaxed);
                return;
            default:
                break;
        }
    }
    last_ge_ops_.store(ops, std::memory_order_relaxed);
}

}  // namespace t3b
