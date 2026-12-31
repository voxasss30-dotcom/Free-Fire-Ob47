#include "hle_runtime_bind.h"

#include "aaudio_backend.h"
#include "gles3_renderer.h"
#include "hle_ctrl.h"
#include "hle_io.h"
#include "hle_nids_ulus10567.h"
#include "hle_system.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__ANDROID__)
#include <android/log.h>
#define T3B_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "T3B_HLE", __VA_ARGS__)
#define T3B_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "T3B_HLE", __VA_ARGS__)
#define T3B_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "T3B_HLE", __VA_ARGS__)
#else
#include <cstdio>
#define T3B_LOGI(...) do { std::fprintf(stderr, "[T3B_HLE I] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#define T3B_LOGW(...) do { std::fprintf(stderr, "[T3B_HLE W] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#define T3B_LOGE(...) do { std::fprintf(stderr, "[T3B_HLE E] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#endif

#if PSPRECOMP_HAS_GAME_CODE && HAVE_PSPRECOMP_HEADERS
#include "psprecomp/allegrex_context.hpp"
#include "psprecomp/elf32.hpp"
#include "psprecomp/guest_memory.hpp"
#include "psprecomp/runtime.hpp"
#include "t3b_generated_bridge.h"
#endif

namespace t3b {

namespace {

constexpr uint32_t kPspO_RdOnly = 0x0001u;
constexpr uint32_t kPspUmdPresent = 0x02u;
constexpr uint32_t kPspUmdReady = 0x10u;
constexpr uint32_t kPspUmdReadable = 0x20u;

// Synthetic low-user-RAM addresses (< kLoadBase 0x08804000) for bootstrap & exit trampolines
constexpr uint32_t kBootstrapTrampolineAddr = 0x08800100u;
constexpr uint32_t kExitTrampolineAddr = 0x08800108u;
constexpr uint32_t kInitialMainStackTop = 0x09F80000u;
constexpr uint32_t kInitialMainArgAddr = 0x09F80800u;

struct SharedDiagState {
    mutable std::mutex mutex;
    BootDiagnostics diag;
    std::deque<std::string> events;
    std::unordered_set<uint64_t> seen_unhandled;
    std::string short_status{"Idle"};

    void PushEvent(const std::string& msg) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(msg);
        while (events.size() > 24) {
            events.pop_front();
        }
        diag.recent_events.assign(events.begin(), events.end());
    }

    void SetShortStatus(const std::string& s) {
        std::lock_guard<std::mutex> lock(mutex);
        short_status = s;
    }

    void RecordUnhandled(const char* lib, uint32_t nid, uint32_t stub_addr, const char* name) {
        const uint64_t key = (static_cast<uint64_t>(stub_addr) << 32) | nid;
        bool first = false;
        std::string entry;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (seen_unhandled.insert(key).second) {
                first = true;
                std::ostringstream oss;
                oss << lib << "::" << (name && name[0] ? name : "?")
                    << " [nid=0x" << std::hex << std::uppercase << nid
                    << " @0x" << stub_addr << "]";
                entry = oss.str();
                if (diag.unhandled_nids.size() < 24) {
                    diag.unhandled_nids.push_back(entry);
                }
            }
        }
        if (first) {
            T3B_LOGW("Unhandled import: %s", entry.c_str());
        }
    }
};

SharedDiagState& DiagState() {
    static SharedDiagState s;
    return s;
}

#if PSPRECOMP_HAS_GAME_CODE && HAVE_PSPRECOMP_HEADERS

enum class ThreadStatus {
    Dormant,
    Ready,
    Running,
    Finished,
};

struct ThreadState {
    int32_t uid = 0;
    std::string name;
    uint32_t entry = 0;
    int32_t prio = 32;
    uint32_t stack_base = 0;
    uint32_t stack_size = 0;
    uint32_t stack_top = 0;
    ThreadStatus status = ThreadStatus::Dormant;
    psprecomp::AllegrexContext ctx{};
};

struct SemaState {
    int32_t count = 0;
    int32_t max_count = 1;
};

struct EventFlagState {
    uint32_t pattern = 0;
};

struct AudioChannel {
    bool reserved = false;
    int32_t sample_count = 0;
    int32_t format = 0;  // 0 = stereo, 0x10 = mono
};

struct ActiveRuntimeState {
    BootContext* boot = nullptr;
    psprecomp::Runtime* rt = nullptr;
    std::mutex state_mutex;

    // Guest memory heap bump allocator (starts cleanly after real seg1 BSS end 0x08CB39C0)
    uint32_t heap_cursor = kUlus10567HeapStart;
    std::unordered_map<int32_t, std::pair<uint32_t, uint32_t>> mem_blocks;
    int32_t next_uid = 1;

    // Cooperative PSP kernel thread scheduler (single host OS thread inside psprecomp::Runtime)
    int32_t current_thread_uid = 0;
    std::unordered_map<int32_t, ThreadState> threads;
    std::deque<int32_t> ready_queue;
    std::unordered_map<int32_t, SemaState> semas;
    std::unordered_map<int32_t, EventFlagState> eflags;
    std::unordered_map<int32_t, int64_t> async_results;
    std::array<AudioChannel, 8> audio_channels{};
    int32_t src_audio_len = 0;
    int32_t output2_len = 0;

    // Display state mirrored from guest sceDisplaySetFrameBuf
    uint32_t fb_addr = 0x04000000u;
    uint32_t fb_width = 512u;
    uint32_t fb_fmt = 3u;
    uint32_t ge_base_addr = 0u;
    int32_t next_ge_qid = 1;
    bool umd_active = false;
    std::vector<int16_t> audio_mix_buf;
    std::vector<uint8_t> io_scratch;
    std::vector<uint8_t> fb_scratch;
};

std::mutex g_active_mutex;
ActiveRuntimeState* g_active = nullptr;

// Safe guest memory helpers built solely on psprecomp::GuestMemory::aot_load*/aot_store*.
bool IsGuestAddrReadable(uint32_t addr) {
    const uint32_t canon = psprecomp::GuestMemory::canonical(addr);
    if (canon >= psprecomp::GuestMemory::kPhysicalBase &&
        canon < psprecomp::GuestMemory::kPhysicalBase + 32u * 1024u * 1024u) {
        return true;
    }
    if (canon >= psprecomp::GuestMemory::kVramPhysicalBase &&
        canon < psprecomp::GuestMemory::kVramPhysicalBase + psprecomp::GuestMemory::kVramSize) {
        return true;
    }
    return false;
}

std::string ReadGuestString(const psprecomp::GuestMemory& mem, uint32_t addr, size_t max_len = 512) {
    std::string out;
    if (!addr || !IsGuestAddrReadable(addr)) return out;
    out.reserve(64);
    for (size_t i = 0; i < max_len; ++i) {
        if (!IsGuestAddrReadable(addr + static_cast<uint32_t>(i))) break;
        const uint8_t ch = mem.aot_load8(addr + static_cast<uint32_t>(i));
        if (ch == 0) break;
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

void ReadGuestBytes(const psprecomp::GuestMemory& mem, uint32_t addr, uint8_t* dst, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        dst[i] = IsGuestAddrReadable(addr + static_cast<uint32_t>(i))
                     ? mem.aot_load8(addr + static_cast<uint32_t>(i))
                     : 0u;
    }
}

void WriteGuestBytes(psprecomp::GuestMemory& mem, uint32_t addr, const uint8_t* src, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (IsGuestAddrReadable(addr + static_cast<uint32_t>(i))) {
            mem.aot_store8(addr + static_cast<uint32_t>(i), src[i]);
        }
    }
}

void WriteGuestZeros(psprecomp::GuestMemory& mem, uint32_t addr, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (IsGuestAddrReadable(addr + static_cast<uint32_t>(i))) {
            mem.aot_store8(addr + static_cast<uint32_t>(i), 0u);
        }
    }
}

void CopyGuestBytes(psprecomp::GuestMemory& mem, uint32_t dst, uint32_t src, uint32_t len) {
    if (len == 0 || dst == src) return;
    if (dst > src && dst < src + len) {
        for (uint32_t i = len; i > 0; --i) {
            const uint32_t idx = i - 1u;
            if (IsGuestAddrReadable(src + idx) && IsGuestAddrReadable(dst + idx)) {
                mem.aot_store8(dst + idx, mem.aot_load8(src + idx));
            }
        }
    } else {
        for (uint32_t i = 0; i < len; ++i) {
            if (IsGuestAddrReadable(src + i) && IsGuestAddrReadable(dst + i)) {
                mem.aot_store8(dst + i, mem.aot_load8(src + i));
            }
        }
    }
}

uint32_t AllocGuestBlock(ActiveRuntimeState& st, uint32_t size, uint32_t align, int32_t& out_uid) {
    // Keep top 1 MB (0x09F00000..0x0A000000) reserved for main thread stack & boot args
    constexpr uint32_t kRamEnd = 0x09F00000u;
    const uint32_t a = std::max<uint32_t>(16u, align);
    const uint32_t aligned = (st.heap_cursor + (a - 1u)) & ~(a - 1u);
    const uint32_t padded = (size == 0u) ? 16u : ((size + 15u) & ~15u);
    if (aligned >= kRamEnd || padded > (kRamEnd - aligned)) {
        out_uid = -1;
        return 0u;
    }
    st.heap_cursor = aligned + padded;
    out_uid = st.next_uid++;
    st.mem_blocks[out_uid] = {aligned, padded};
    return aligned;
}

uint32_t WalkGeListInGuest(ActiveRuntimeState& st, psprecomp::GuestMemory& mem,
                           uint32_t list_addr, uint32_t stall_addr) {
    constexpr uint32_t kMaxOps = 65536u;
    uint32_t pc = psprecomp::GuestMemory::canonical(list_addr);
    const uint32_t stall = stall_addr ? psprecomp::GuestMemory::canonical(stall_addr) : 0u;
    std::vector<uint32_t> call_stack;
    call_stack.reserve(16);
    uint32_t ops = 0u;
    while (ops < kMaxOps && IsGuestAddrReadable(pc) && (pc & 3u) == 0u) {
        if (stall != 0u && pc == stall) break;
        const uint32_t cmd = mem.aot_load32(pc);
        pc += 4u;
        ++ops;
        const uint32_t op = (cmd >> 24u) & 0xFFu;
        const uint32_t arg = cmd & 0x00FFFFFFu;
        if (op == 0x10u) {  // BASE
            st.ge_base_addr = (arg << 8u) & 0xFF000000u;
        } else if (op == 0x08u) {  // JUMP
            pc = psprecomp::GuestMemory::canonical((st.ge_base_addr | arg) & ~3u);
        } else if (op == 0x0Au) {  // CALL
            if (call_stack.size() < 16u) call_stack.push_back(pc);
            pc = psprecomp::GuestMemory::canonical((st.ge_base_addr | arg) & ~3u);
        } else if (op == 0x0Bu) {  // RET
            if (call_stack.empty()) break;
            pc = call_stack.back();
            call_stack.pop_back();
        } else if (op == 0x0Cu || op == 0x0Fu) {  // END / FINISH
            if (op == 0x0Cu) break;
        }
    }
    return ops;
}

void PushPcmToAAudio(ActiveRuntimeState& st, psprecomp::GuestMemory& mem,
                     uint32_t buf_ptr, int32_t sample_count, bool mono) {
    if (!buf_ptr || sample_count <= 0 || !st.boot) return;
    const size_t frames = static_cast<size_t>(std::min<int32_t>(sample_count, 16384));
    st.audio_mix_buf.resize(frames * 2u);
    for (size_t i = 0; i < frames; ++i) {
        if (mono) {
            const uint32_t a = buf_ptr + static_cast<uint32_t>(i * 2u);
            const int16_t s = IsGuestAddrReadable(a) ? static_cast<int16_t>(mem.aot_load16(a)) : 0;
            st.audio_mix_buf[i * 2u + 0u] = s;
            st.audio_mix_buf[i * 2u + 1u] = s;
        } else {
            const uint32_t a = buf_ptr + static_cast<uint32_t>(i * 4u);
            const int16_t l = IsGuestAddrReadable(a) ? static_cast<int16_t>(mem.aot_load16(a)) : 0;
            const int16_t r = IsGuestAddrReadable(a + 2u) ? static_cast<int16_t>(mem.aot_load16(a + 2u)) : 0;
            st.audio_mix_buf[i * 2u + 0u] = l;
            st.audio_mix_buf[i * 2u + 1u] = r;
        }
    }
    st.boot->audio.PushFrames(st.audio_mix_buf.data(), frames);
    auto& ds = DiagState();
    std::lock_guard<std::mutex> lock(ds.mutex);
    ds.diag.audio_pushes++;
}

inline void SetRet32(psprecomp::AllegrexContext& ctx, uint32_t val) {
    ctx.gpr[2] = val;  // v0
}

inline void SetRet64(psprecomp::AllegrexContext& ctx, uint64_t val) {
    ctx.gpr[2] = static_cast<uint32_t>(val & 0xFFFFFFFFu);          // v0
    ctx.gpr[3] = static_cast<uint32_t>((val >> 32u) & 0xFFFFFFFFu); // v1
}

// Switch cooperatively to another READY PSP thread, or yield if current thread is Finished.
// Returns true if ctx was replaced by a different thread (ctx.pc is already set to new thread PC).
bool TrySwitchPspThread(ActiveRuntimeState& st, psprecomp::Runtime& rt,
                        psprecomp::AllegrexContext& ctx, bool current_exited) {
    if (auto cur_it = st.threads.find(st.current_thread_uid); cur_it != st.threads.end()) {
        if (current_exited) {
            cur_it->second.status = ThreadStatus::Finished;
        } else {
            cur_it->second.ctx = ctx;
            cur_it->second.status = ThreadStatus::Ready;
            st.ready_queue.push_back(st.current_thread_uid);
        }
    }

    while (!st.ready_queue.empty()) {
        const int32_t next_uid = st.ready_queue.front();
        st.ready_queue.pop_front();
        auto next_it = st.threads.find(next_uid);
        if (next_it == st.threads.end() || next_it->second.status != ThreadStatus::Ready) {
            continue;
        }
        if (next_uid == st.current_thread_uid && !current_exited) {
            next_it->second.status = ThreadStatus::Running;
            return false;
        }
        next_it->second.status = ThreadStatus::Running;
        st.current_thread_uid = next_uid;
        ctx = next_it->second.ctx;
        psprecomp::set_runtime_thread_identity(next_uid, next_it->second.name);
        DiagState().PushEvent("Thread -> " + next_it->second.name);
        T3B_LOGI("Cooperative switch -> uid=%d (%s) pc=0x%08X sp=0x%08X",
                 next_uid, next_it->second.name.c_str(), ctx.pc, ctx.gpr[29]);
        return true;
    }

    if (current_exited) {
        rt.stop("all PSP threads exited");
    }
    return false;
}

void BootstrapTrampoline(psprecomp::Runtime& rt, psprecomp::AllegrexContext& ctx) {
    ActiveRuntimeState* active = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_active_mutex);
        active = g_active;
    }
    const char boot_arg[] = "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN";
    WriteGuestBytes(rt.memory(), kInitialMainArgAddr,
                    reinterpret_cast<const uint8_t*>(boot_arg), sizeof(boot_arg));

    ctx = {};
    ctx.gpr[4] = static_cast<uint32_t>(sizeof(boot_arg));  // $a0 = arglen
    ctx.gpr[5] = kInitialMainArgAddr;                      // $a1 = argp
    ctx.gpr[28] = 0x00000000u;                             // $gp (ULUS10567 psp_real_imports.json)
    ctx.gpr[29] = kInitialMainStackTop;                    // $sp (32 MB RAM top - 4 KB)
    ctx.gpr[31] = kExitTrampolineAddr;                     // $ra -> clean ExitTrampoline
    ctx.pc = kUlus10567EntryRuntime;                       // 0x08AF9774

    if (active) {
        const int32_t main_uid = active->next_uid++;
        ThreadState main_t{};
        main_t.uid = main_uid;
        main_t.name = "crt0_main";
        main_t.entry = kUlus10567EntryRuntime;
        main_t.prio = 32;
        main_t.stack_base = 0x09F40000u;
        main_t.stack_size = 0x00040000u;
        main_t.stack_top = kInitialMainStackTop;
        main_t.status = ThreadStatus::Running;
        main_t.ctx = ctx;
        active->threads[main_uid] = main_t;
        active->current_thread_uid = main_uid;
        psprecomp::set_runtime_thread_identity(main_uid, main_t.name);
        T3B_LOGI("BootstrapTrampoline: uid=%d sp=0x%08X a0=%u a1=0x%08X -> entry=0x%08X",
                 main_uid, ctx.gpr[29], ctx.gpr[4], ctx.gpr[5], ctx.pc);
    }
}

void ExitTrampoline(psprecomp::Runtime& rt, psprecomp::AllegrexContext& ctx) {
    ActiveRuntimeState* active = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_active_mutex);
        active = g_active;
    }
    if (!active) {
        rt.stop("main_returned");
        return;
    }
    if (!TrySwitchPspThread(*active, rt, ctx, /*current_exited=*/true)) {
        if (!rt.stopped()) rt.stop("main_returned");
    }
}

// Returns true if thread switched (so ctx.pc must NOT be overwritten by ctx.gpr[31]).
bool DispatchPspStub(ActiveRuntimeState& st, const RealPspImportStub& stub,
                     psprecomp::Runtime& rt, psprecomp::AllegrexContext& ctx) {
    auto& mem = rt.memory();
    const uint32_t a0 = ctx.gpr[4];
    const uint32_t a1 = ctx.gpr[5];
    const uint32_t a2 = ctx.gpr[6];
    const uint32_t a3 = ctx.gpr[7];
    const uint32_t t0 = ctx.gpr[8];
    const std::string_view lib(stub.library);
    const std::string_view name(stub.name ? stub.name : "");

    {
        auto& ds = DiagState();
        std::lock_guard<std::mutex> lock(ds.mutex);
        ds.diag.total_hle_calls++;
        std::ostringstream oss;
        oss << lib << "::" << (name.empty() ? "unresolved" : name);
        if (name.empty()) {
            oss << "(0x" << std::hex << std::uppercase << stub.nid << ")";
        }
        ds.diag.last_hle_call = oss.str();
        if (ds.diag.total_hle_calls <= 32u) {
            std::ostringstream ev;
            ev << "#" << ds.diag.total_hle_calls << " " << ds.diag.last_hle_call
               << " a0=0x" << std::hex << std::uppercase << a0
               << " sp=0x" << ctx.gpr[29]
               << " ra=0x" << ctx.gpr[31];
            ds.events.push_back(ev.str());
            while (ds.events.size() > 24) {
                ds.events.pop_front();
            }
            ds.diag.recent_events.assign(ds.events.begin(), ds.events.end());
        }
        if (ds.diag.total_hle_calls == 1 || (ds.diag.total_hle_calls % 10000u) == 0u) {
            ds.short_status = "HLE #" + std::to_string(ds.diag.total_hle_calls) + " " + ds.diag.last_hle_call;
        }
    }

    // Respect user exit request cleanly
    if (st.boot && !st.boot->running.load(std::memory_order_relaxed)) {
        rt.stop("user stop");
        SetRet32(ctx, 0u);
        return false;
    }

    // --- sceDisplay ---
    if (lib == "sceDisplay") {
        if (name == "sceDisplaySetMode") {
            SetRet32(ctx, static_cast<uint32_t>(st.boot->system.SceDisplaySetMode(
                static_cast<int32_t>(a0), static_cast<int32_t>(a1), static_cast<int32_t>(a2))));
            return false;
        }
        if (name == "sceDisplaySetFrameBuf") {
            st.fb_addr = a0 ? psprecomp::GuestMemory::canonical(a0) : 0u;
            st.fb_width = a1 ? a1 : 512u;
            st.fb_fmt = a2 & 3u;
            if (st.fb_addr != 0u && IsGuestAddrReadable(st.fb_addr)) {
                const uint32_t bpp = (st.fb_fmt == 3u) ? 4u : 2u;
                const size_t total = static_cast<size_t>(st.fb_width) * Gles3Renderer::kPspHeight * bpp;
                st.fb_scratch.resize(total);
                ReadGuestBytes(mem, st.fb_addr, st.fb_scratch.data(), total);
                st.boot->renderer.SubmitFramebuffer(
                    st.fb_scratch.data(), st.fb_width, static_cast<PspPixelFormat>(st.fb_fmt));
                auto& ds = DiagState();
                std::lock_guard<std::mutex> lock(ds.mutex);
                ds.diag.display_frames++;
            }
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceDisplayGetFrameBuf") {
            if (a0 && IsGuestAddrReadable(a0)) mem.aot_store32(a0, st.fb_addr);
            if (a1 && IsGuestAddrReadable(a1)) mem.aot_store32(a1, st.fb_width);
            if (a2 && IsGuestAddrReadable(a2)) mem.aot_store32(a2, st.fb_fmt);
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceDisplayWaitVblank" || name == "sceDisplayWaitVblankCB" ||
            name == "sceDisplayWaitVblankStart" || name == "sceDisplayWaitVblankStartCB") {
            st.boot->system.SceDisplayWaitVblankStart();
            while (st.boot->paused.load(std::memory_order_relaxed) &&
                   st.boot->running.load(std::memory_order_relaxed)) {
                st.boot->system.SceKernelDelayThread(16000u);
            }
            SetRet32(ctx, 0u);
            ctx.pc = ctx.gpr[31];
            return TrySwitchPspThread(st, rt, ctx, /*current_exited=*/false);
        }
    }

    // --- sceCtrl ---
    if (lib == "sceCtrl") {
        if (name == "sceCtrlSetSamplingMode") {
            SetRet32(ctx, static_cast<uint32_t>(st.boot->ctrl.SceCtrlSetSamplingMode(static_cast<int32_t>(a0))));
            return false;
        }
        if (name == "sceCtrlReadBufferPositive" || name == "sceCtrlPeekBufferPositive") {
            const int32_t count = std::clamp<int32_t>(static_cast<int32_t>(a1), 0, 64);
            for (int32_t i = 0; i < count; ++i) {
                SceCtrlData pad{};
                pad.time_stamp = st.boot->system.SceKernelGetSystemTimeLow();
                pad.buttons = st.boot->ctrl.GetButtons();
                pad.lx = st.boot->ctrl.GetLx();
                pad.ly = st.boot->ctrl.GetLy();
                const uint32_t dst = a0 + static_cast<uint32_t>(i * 16);
                WriteGuestBytes(mem, dst, reinterpret_cast<const uint8_t*>(&pad), sizeof(pad));
            }
            SetRet32(ctx, static_cast<uint32_t>(count));
            return false;
        }
    }

    // --- IoFileMgrForUser ---
    if (lib == "IoFileMgrForUser") {
        if (name == "sceIoOpen" || name == "sceIoOpenAsync") {
            const std::string p = ReadGuestString(mem, a0);
            const int32_t fd = st.boot->io.SceIoOpen(p.c_str(), static_cast<int32_t>(a1), static_cast<int32_t>(a2));
            if (fd >= 0) {
                st.async_results[fd] = fd;
                auto& ds = DiagState();
                std::lock_guard<std::mutex> lock(ds.mutex);
                ds.diag.io_opens++;
            }
            DiagState().PushEvent("sceIoOpen(" + p + ")=" + std::to_string(fd));
            T3B_LOGI("sceIoOpen(%s, 0x%X) = %d", p.c_str(), a1, fd);
            SetRet32(ctx, static_cast<uint32_t>(fd));
            return false;
        }
        if (name == "sceIoClose" || name == "sceIoCloseAsync") {
            const int32_t res = st.boot->io.SceIoClose(static_cast<int32_t>(a0));
            st.async_results[static_cast<int32_t>(a0)] = res;
            SetRet32(ctx, static_cast<uint32_t>(res));
            return false;
        }
        if (name == "sceIoRead" || name == "sceIoReadAsync") {
            const int32_t fd = static_cast<int32_t>(a0);
            const int32_t req = static_cast<int32_t>(a2);
            if (req <= 0) {
                st.async_results[fd] = 0;
                SetRet32(ctx, 0u);
                return false;
            }
            st.io_scratch.resize(static_cast<size_t>(std::min<int32_t>(req, 4 * 1024 * 1024)));
            const int32_t got = st.boot->io.SceIoRead(fd, st.io_scratch.data(), static_cast<int32_t>(st.io_scratch.size()));
            if (got > 0) {
                WriteGuestBytes(mem, a1, st.io_scratch.data(), static_cast<size_t>(got));
            }
            st.async_results[fd] = got;
            SetRet32(ctx, static_cast<uint32_t>(got));
            return false;
        }
        if (name == "sceIoWrite") {
            const int32_t fd = static_cast<int32_t>(a0);
            const int32_t req = static_cast<int32_t>(a2);
            if (req <= 0) {
                SetRet32(ctx, 0u);
                return false;
            }
            if (fd == 1 || fd == 2) {
                const std::string text = ReadGuestString(mem, a1, static_cast<size_t>(std::min<int32_t>(req, 512)));
                T3B_LOGI("[GUEST %s] %s", fd == 1 ? "stdout" : "stderr", text.c_str());
                SetRet32(ctx, static_cast<uint32_t>(req));
                return false;
            }
            st.io_scratch.resize(static_cast<size_t>(std::min<int32_t>(req, 4 * 1024 * 1024)));
            ReadGuestBytes(mem, a1, st.io_scratch.data(), st.io_scratch.size());
            const int32_t wrote = st.boot->io.SceIoWrite(fd, st.io_scratch.data(), static_cast<int32_t>(st.io_scratch.size()));
            SetRet32(ctx, static_cast<uint32_t>(wrote));
            return false;
        }
        if (name == "sceIoLseek" || name == "sceIoLseekAsync") {
            const int64_t off = static_cast<int64_t>(
                (static_cast<uint64_t>(a3) << 32u) | static_cast<uint64_t>(a2));
            const int64_t pos = st.boot->io.SceIoLseek(static_cast<int32_t>(a0), off, static_cast<int32_t>(t0));
            st.async_results[static_cast<int32_t>(a0)] = pos;
            SetRet64(ctx, static_cast<uint64_t>(pos));
            return false;
        }
        if (name == "sceIoWaitAsync" || name == "sceIoWaitAsyncCB" || name == "sceIoPollAsync") {
            const int32_t fd = static_cast<int32_t>(a0);
            auto it = st.async_results.find(fd);
            const int64_t res = (it != st.async_results.end()) ? it->second : 0;
            if (a1 && IsGuestAddrReadable(a1)) {
                mem.aot_store32(a1, static_cast<uint32_t>(res & 0xFFFFFFFFu));
                mem.aot_store32(a1 + 4u, static_cast<uint32_t>((static_cast<uint64_t>(res) >> 32u) & 0xFFFFFFFFu));
            }
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceIoGetstat") {
            const std::string p = ReadGuestString(mem, a0);
            PspIoStat stat{};
            const int32_t res = st.boot->io.SceIoGetstat(p.c_str(), stat);
            if (res == 0 && a1 && IsGuestAddrReadable(a1)) {
                WriteGuestZeros(mem, a1, 0x68u);
                mem.aot_store32(a1 + 0u, stat.mode);
                mem.aot_store32(a1 + 4u, stat.attr);
                mem.aot_store32(a1 + 8u, static_cast<uint32_t>(stat.size & 0xFFFFFFFFu));
                mem.aot_store32(a1 + 12u, static_cast<uint32_t>((static_cast<uint64_t>(stat.size) >> 32u) & 0xFFFFFFFFu));
            }
            SetRet32(ctx, static_cast<uint32_t>(res));
            return false;
        }
        if (name == "sceIoDopen") {
            const std::string p = ReadGuestString(mem, a0);
            SetRet32(ctx, static_cast<uint32_t>(st.boot->io.SceIoDopen(p.c_str())));
            return false;
        }
        if (name == "sceIoDread") {
            PspIoDirent ent{};
            const int32_t res = st.boot->io.SceIoDread(static_cast<int32_t>(a0), ent);
            if (res > 0 && a1 && IsGuestAddrReadable(a1)) {
                WriteGuestZeros(mem, a1, 0x170u);
                mem.aot_store32(a1 + 0u, ent.stat.mode);
                mem.aot_store32(a1 + 4u, ent.stat.attr);
                mem.aot_store32(a1 + 8u, static_cast<uint32_t>(ent.stat.size & 0xFFFFFFFFu));
                const size_t nlen = std::min<size_t>(ent.name.size(), 255u);
                WriteGuestBytes(mem, a1 + 0x68u, reinterpret_cast<const uint8_t*>(ent.name.data()), nlen);
            }
            SetRet32(ctx, static_cast<uint32_t>(res));
            return false;
        }
        if (name == "sceIoDclose") {
            SetRet32(ctx, static_cast<uint32_t>(st.boot->io.SceIoDclose(static_cast<int32_t>(a0))));
            return false;
        }
        if (name == "sceIoDevctl" || name == "sceIoIoctl" || name == "sceIoMkdir" ||
            name == "sceIoRmdir" || name == "sceIoRemove" || name == "sceIoRename" ||
            name == "sceIoChdir" || name == "sceIoChstat") {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- SysMemUserForUser ---
    if (lib == "SysMemUserForUser") {
        if (name == "sceKernelAllocPartitionMemory") {
            const std::string bname = ReadGuestString(mem, a1, 64);
            const uint32_t size = a3;
            int32_t uid = -1;
            const uint32_t addr = AllocGuestBlock(st, size, 256u, uid);
            T3B_LOGI("AllocPartitionMemory(%s, %uB) -> uid=%d addr=0x%08X", bname.c_str(), size, uid, addr);
            SetRet32(ctx, static_cast<uint32_t>(uid));
            return false;
        }
        if (name == "sceKernelGetBlockHeadAddr") {
            auto it = st.mem_blocks.find(static_cast<int32_t>(a0));
            SetRet32(ctx, it != st.mem_blocks.end() ? it->second.first : 0u);
            return false;
        }
        if (name == "sceKernelFreePartitionMemory") {
            st.mem_blocks.erase(static_cast<int32_t>(a0));
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelPrintf") {
            const std::string msg = ReadGuestString(mem, a0, 256);
            T3B_LOGI("[GUEST printf] %s", msg.c_str());
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelSetCompilerVersion") {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- ThreadManForUser ---
    if (lib == "ThreadManForUser") {
        if (name == "sceKernelCreateThread") {
            const uint32_t req_stack = std::clamp<uint32_t>(a3, 64u * 1024u, 2u * 1024u * 1024u);
            int32_t stack_uid = -1;
            const uint32_t stack_base = AllocGuestBlock(st, req_stack, 64u, stack_uid);
            if (stack_base == 0u) {
                SetRet32(ctx, 0x80020190u);  // SCE_KERNEL_ERROR_NO_MEMORY
                return false;
            }
            const int32_t uid = st.next_uid++;
            ThreadState ts{};
            ts.uid = uid;
            ts.name = ReadGuestString(mem, a0, 64);
            ts.entry = a1;
            ts.prio = static_cast<int32_t>(a2);
            ts.stack_base = stack_base;
            ts.stack_size = req_stack;
            ts.stack_top = (stack_base + req_stack - 64u) & ~0xFu;
            ts.status = ThreadStatus::Dormant;
            st.threads[uid] = ts;
            DiagState().PushEvent("CreateThread(" + ts.name + ")");
            T3B_LOGI("CreateThread(%s, entry=0x%08X, prio=%d, stack=0x%08X..0x%08X) -> uid=%d",
                     ts.name.c_str(), ts.entry, ts.prio, ts.stack_base, ts.stack_top, uid);
            SetRet32(ctx, static_cast<uint32_t>(uid));
            return false;
        }
        if (name == "sceKernelStartThread") {
            auto it = st.threads.find(static_cast<int32_t>(a0));
            if (it != st.threads.end()) {
                ThreadState& ts = it->second;
                ts.ctx = {};
                uint32_t sp = ts.stack_top;
                uint32_t argp_dst = 0u;
                const uint32_t arglen = a1;
                const uint32_t argp_src = a2;
                if (arglen > 0u && argp_src != 0u && arglen <= 4096u) {
                    const uint32_t alloc = (arglen + 15u) & ~15u;
                    sp -= alloc;
                    argp_dst = sp;
                    CopyGuestBytes(mem, argp_dst, argp_src, arglen);
                    sp -= 16u;
                }
                sp &= ~0xFu;
                ts.ctx.gpr[4] = arglen;
                ts.ctx.gpr[5] = argp_dst;
                ts.ctx.gpr[28] = ctx.gpr[28];
                ts.ctx.gpr[29] = sp;
                ts.ctx.gpr[31] = kExitTrampolineAddr;
                ts.ctx.pc = ts.entry;
                ts.status = ThreadStatus::Ready;
                st.ready_queue.push_back(ts.uid);
                T3B_LOGI("StartThread(%s, uid=%d) ready at entry=0x%08X sp=0x%08X",
                         ts.name.c_str(), ts.uid, ts.ctx.pc, ts.ctx.gpr[29]);
            }
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelExitThread" || name == "sceKernelExitDeleteThread") {
            SetRet32(ctx, 0u);
            return TrySwitchPspThread(st, rt, ctx, /*current_exited=*/true);
        }
        if (name == "sceKernelDeleteThread" || name == "sceKernelWakeupThread" ||
            name == "sceKernelChangeThreadPriority" || name == "sceKernelCheckCallback") {
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelWaitThreadEnd" || name == "sceKernelWaitThreadEndCB" ||
            name == "sceKernelDelayThread" || name == "sceKernelDelayThreadCB" ||
            name == "sceKernelSleepThread" || name == "sceKernelSleepThreadCB") {
            if (name == "sceKernelDelayThread" || name == "sceKernelDelayThreadCB") {
                st.boot->system.SceKernelDelayThread(std::min<uint32_t>(a0, 16000u));
            }
            SetRet32(ctx, 0u);
            ctx.pc = ctx.gpr[31];
            return TrySwitchPspThread(st, rt, ctx, /*current_exited=*/false);
        }
        if (name == "sceKernelReferThreadStatus") {
            auto it = st.threads.find(a0 ? static_cast<int32_t>(a0) : st.current_thread_uid);
            if (a1 && IsGuestAddrReadable(a1)) {
                WriteGuestZeros(mem, a1, 0x6Cu);
                mem.aot_store32(a1 + 0x00u, 0x6Cu);  // size
                if (it != st.threads.end()) {
                    const size_t nlen = std::min<size_t>(it->second.name.size(), 31u);
                    WriteGuestBytes(mem, a1 + 0x04u,
                                    reinterpret_cast<const uint8_t*>(it->second.name.data()), nlen);
                    mem.aot_store32(a1 + 0x2Cu, it->second.entry);
                    mem.aot_store32(a1 + 0x30u, it->second.stack_base);
                    mem.aot_store32(a1 + 0x34u, it->second.stack_size);
                    mem.aot_store32(a1 + 0x3Cu, static_cast<uint32_t>(it->second.prio));
                }
            }
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelCreateSema") {
            const int32_t uid = st.next_uid++;
            st.semas[uid] = SemaState{static_cast<int32_t>(a2), static_cast<int32_t>(a3)};
            SetRet32(ctx, static_cast<uint32_t>(uid));
            return false;
        }
        if (name == "sceKernelDeleteSema" || name == "sceKernelCancelSema") {
            if (name == "sceKernelDeleteSema") st.semas.erase(static_cast<int32_t>(a0));
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelSignalSema") {
            auto it = st.semas.find(static_cast<int32_t>(a0));
            if (it != st.semas.end()) {
                it->second.count = std::min(it->second.max_count, it->second.count + static_cast<int32_t>(a1));
            }
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelWaitSema" || name == "sceKernelWaitSemaCB") {
            auto it = st.semas.find(static_cast<int32_t>(a0));
            if (it != st.semas.end()) {
                it->second.count = std::max(0, it->second.count - static_cast<int32_t>(a1));
            }
            SetRet32(ctx, 0u);
            ctx.pc = ctx.gpr[31];
            return TrySwitchPspThread(st, rt, ctx, /*current_exited=*/false);
        }
        if (name == "sceKernelCreateEventFlag") {
            const int32_t uid = st.next_uid++;
            st.eflags[uid] = EventFlagState{a2};
            SetRet32(ctx, static_cast<uint32_t>(uid));
            return false;
        }
        if (name == "sceKernelDeleteEventFlag") {
            st.eflags.erase(static_cast<int32_t>(a0));
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelSetEventFlag") {
            auto it = st.eflags.find(static_cast<int32_t>(a0));
            if (it != st.eflags.end()) it->second.pattern |= a1;
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelClearEventFlag") {
            auto it = st.eflags.find(static_cast<int32_t>(a0));
            if (it != st.eflags.end()) it->second.pattern &= a1;
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelWaitEventFlag" || name == "sceKernelWaitEventFlagCB") {
            auto it = st.eflags.find(static_cast<int32_t>(a0));
            if (it != st.eflags.end() && t0 && IsGuestAddrReadable(t0)) {
                mem.aot_store32(t0, it->second.pattern);
            }
            SetRet32(ctx, 0u);
            ctx.pc = ctx.gpr[31];
            return TrySwitchPspThread(st, rt, ctx, /*current_exited=*/false);
        }
        if (name == "sceKernelCreateFpl" || name == "sceKernelCreateCallback" ||
            name == "sceKernelSetAlarm") {
            SetRet32(ctx, static_cast<uint32_t>(st.next_uid++));
            return false;
        }
        if (name == "sceKernelAllocateFpl") {
            int32_t uid = -1;
            const uint32_t addr = AllocGuestBlock(st, 4096u, 64u, uid);
            if (a1 && IsGuestAddrReadable(a1)) mem.aot_store32(a1, addr);
            SetRet32(ctx, addr ? 0u : 0x800201A8u);
            return false;
        }
        if (name == "sceKernelCreateLwMutex" || name == "sceKernelDeleteLwMutex" ||
            name == "sceKernelDeleteFpl" || name == "sceKernelDeleteCallback" ||
            name == "sceKernelCancelAlarm") {
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelGetSystemTimeLow") {
            SetRet32(ctx, st.boot->system.SceKernelGetSystemTimeLow());
            return false;
        }
        if (name == "sceKernelGetSystemTimeWide") {
            SetRet64(ctx, static_cast<uint64_t>(st.boot->system.SceKernelGetSystemTimeWide()));
            return false;
        }
    }

    // --- sceUmdUser ---
    if (lib == "sceUmdUser") {
        if (name == "sceUmdCheckMedium") { SetRet32(ctx, 1u); return false; }
        if (name == "sceUmdActivate") { st.umd_active = true; SetRet32(ctx, 0u); return false; }
        if (name == "sceUmdDeactivate") { st.umd_active = false; SetRet32(ctx, 0u); return false; }
        if (name == "sceUmdGetDriveStat") {
            SetRet32(ctx, kPspUmdPresent | kPspUmdReady | kPspUmdReadable);
            return false;
        }
        if (name == "sceUmdWaitDriveStat" || name == "sceUmdWaitDriveStatWithTimer" ||
            name == "sceUmdWaitDriveStatCB" || name == "sceUmdRegisterUMDCallBack") {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- sceAudio (wired straight to AAudioBackend) ---
    if (lib == "sceAudio") {
        if (name == "sceAudioChReserve") {
            const int32_t req_ch = static_cast<int32_t>(a0);
            int32_t ch = (req_ch >= 0 && req_ch < 8) ? req_ch : -1;
            if (ch < 0) {
                for (int32_t i = 0; i < 8; ++i) {
                    if (!st.audio_channels[static_cast<size_t>(i)].reserved) { ch = i; break; }
                }
            }
            if (ch >= 0) {
                st.audio_channels[static_cast<size_t>(ch)] = {true, static_cast<int32_t>(a1), static_cast<int32_t>(a2)};
            }
            SetRet32(ctx, static_cast<uint32_t>(ch));
            return false;
        }
        if (name == "sceAudioChRelease") {
            const int32_t ch = static_cast<int32_t>(a0);
            if (ch >= 0 && ch < 8) st.audio_channels[static_cast<size_t>(ch)].reserved = false;
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceAudioSetChannelDataLen") {
            const int32_t ch = static_cast<int32_t>(a0);
            if (ch >= 0 && ch < 8) st.audio_channels[static_cast<size_t>(ch)].sample_count = static_cast<int32_t>(a1);
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceAudioChangeChannelConfig") {
            const int32_t ch = static_cast<int32_t>(a0);
            if (ch >= 0 && ch < 8) st.audio_channels[static_cast<size_t>(ch)].format = static_cast<int32_t>(a1);
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceAudioChangeChannelVolume" || name == "sceAudioOutput2Release" ||
            name == "sceAudioSRCChRelease") {
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceAudioOutput" || name == "sceAudioOutputBlocking") {
            const int32_t ch = static_cast<int32_t>(a0);
            const auto& info = (ch >= 0 && ch < 8) ? st.audio_channels[static_cast<size_t>(ch)] : st.audio_channels[0];
            PushPcmToAAudio(st, mem, a2, info.sample_count > 0 ? info.sample_count : 512, info.format == 0x10);
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceAudioOutputPanned" || name == "sceAudioOutputPannedBlocking") {
            const int32_t ch = static_cast<int32_t>(a0);
            const auto& info = (ch >= 0 && ch < 8) ? st.audio_channels[static_cast<size_t>(ch)] : st.audio_channels[0];
            PushPcmToAAudio(st, mem, a3, info.sample_count > 0 ? info.sample_count : 512, info.format == 0x10);
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceAudioOutput2Reserve") { st.output2_len = static_cast<int32_t>(a0); SetRet32(ctx, 0u); return false; }
        if (name == "sceAudioOutput2ChangeLength") { st.output2_len = static_cast<int32_t>(a0); SetRet32(ctx, 0u); return false; }
        if (name == "sceAudioOutput2OutputBlocking") {
            PushPcmToAAudio(st, mem, a1, st.output2_len > 0 ? st.output2_len : 512, false);
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceAudioSRCChReserve") { st.src_audio_len = static_cast<int32_t>(a0); SetRet32(ctx, 0u); return false; }
        if (name == "sceAudioSRCOutputBlocking") {
            PushPcmToAAudio(st, mem, a1, st.src_audio_len > 0 ? st.src_audio_len : 512, false);
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceAudioGetChannelRestLen" || name == "sceAudioGetChannelRestLength" ||
            name == "sceAudioOutput2GetRestSample") {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- sceGe_user ---
    if (lib == "sceGe_user") {
        if (name == "sceGeEdramGetAddr") { SetRet32(ctx, psprecomp::GuestMemory::kVramPhysicalBase); return false; }
        if (name == "sceGeEdramGetSize") { SetRet32(ctx, psprecomp::GuestMemory::kVramSize); return false; }
        if (name == "sceGeListEnQueue" || name == "sceGeListEnQueueHead") {
            const uint32_t ops = WalkGeListInGuest(st, mem, a0, a1);
            const int32_t qid = st.next_ge_qid++;
            {
                auto& ds = DiagState();
                std::lock_guard<std::mutex> lock(ds.mutex);
                ds.diag.ge_lists++;
            }
            (void)ops;
            SetRet32(ctx, static_cast<uint32_t>(qid));
            return false;
        }
        if (name == "sceGeListSync" || name == "sceGeDrawSync" || name == "sceGeListUpdateStallAddr" ||
            name == "sceGeBreak" || name == "sceGeContinue" || name == "sceGeSetCallback" ||
            name == "sceGeUnsetCallback" || name == "sceGeSaveContext" || name == "sceGeRestoreContext") {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- sceDmac ---
    if (lib == "sceDmac" && name == "sceDmacMemcpy") {
        CopyGuestBytes(mem, a0, a1, a2);
        SetRet32(ctx, 0u);
        return false;
    }

    // --- UtilsForUser ---
    if (lib == "UtilsForUser") {
        if (name == "sceKernelDcacheWritebackAll" || name == "sceKernelDcacheWritebackInvalidateAll" ||
            name == "sceKernelDcacheWritebackRange" || name == "sceKernelDcacheWritebackInvalidateRange" ||
            name == "sceKernelDcacheInvalidateRange" || name == "sceKernelIcacheInvalidateAll") {
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelLibcTime") {
            const uint32_t now = static_cast<uint32_t>(std::time(nullptr));
            if (a0 && IsGuestAddrReadable(a0)) mem.aot_store32(a0, now);
            SetRet32(ctx, now);
            return false;
        }
        if (name == "sceKernelLibcClock") {
            SetRet32(ctx, st.boot->system.SceKernelGetSystemTimeLow());
            return false;
        }
    }

    // --- Kernel_Library / InterruptManager / sceSuspendForUser ---
    if (lib == "Kernel_Library" || lib == "InterruptManager" || lib == "sceSuspendForUser") {
        if (name == "sceKernelCpuSuspendIntr" || name == "sceKernelIsCpuIntrEnable") {
            SetRet32(ctx, 1u);
            return false;
        }
        if (!name.empty()) {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- LoadExecForUser ---
    if (lib == "LoadExecForUser") {
        if (name == "sceKernelExitGame") {
            rt.stop("sceKernelExitGame");
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceKernelRegisterExitCallback") {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- StdioForUser ---
    if (lib == "StdioForUser") {
        if (name == "sceKernelStdin") { SetRet32(ctx, 0u); return false; }
        if (name == "sceKernelStdout") { SetRet32(ctx, 1u); return false; }
        if (name == "sceKernelStderr") { SetRet32(ctx, 2u); return false; }
    }

    // --- ModuleMgrForUser ---
    if (lib == "ModuleMgrForUser") {
        if (name == "sceKernelLoadModule" || name == "sceKernelLoadModuleMs") {
            SetRet32(ctx, static_cast<uint32_t>(st.next_uid++));
            return false;
        }
        if (!name.empty()) {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- sceRtc / scePower / sceImpose / sceUtility ---
    if (lib == "sceRtc") {
        if (name == "sceRtcGetCurrentTick" && a0 && IsGuestAddrReadable(a0)) {
            const uint64_t ticks = static_cast<uint64_t>(st.boot->system.SceKernelGetSystemTimeWide());
            mem.aot_store32(a0, static_cast<uint32_t>(ticks & 0xFFFFFFFFu));
            mem.aot_store32(a0 + 4u, static_cast<uint32_t>((ticks >> 32u) & 0xFFFFFFFFu));
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceRtcSetTick") {
            if (a0 && IsGuestAddrReadable(a0)) {
                uint64_t ticks = 0;
                if (a1 && IsGuestAddrReadable(a1)) {
                    ticks = static_cast<uint64_t>(mem.aot_load32(a1)) |
                            (static_cast<uint64_t>(mem.aot_load32(a1 + 4u)) << 32u);
                }
                const std::time_t unix_sec = static_cast<std::time_t>(ticks / 1000000ull);
                std::tm tm_val{};
#if defined(_WIN32)
                gmtime_s(&tm_val, &unix_sec);
#else
                gmtime_r(&unix_sec, &tm_val);
#endif
                mem.aot_store16(a0 + 0u, static_cast<uint16_t>(tm_val.tm_year + 1900));
                mem.aot_store16(a0 + 2u, static_cast<uint16_t>(tm_val.tm_mon + 1));
                mem.aot_store16(a0 + 4u, static_cast<uint16_t>(tm_val.tm_mday));
                mem.aot_store16(a0 + 6u, static_cast<uint16_t>(tm_val.tm_hour));
                mem.aot_store16(a0 + 8u, static_cast<uint16_t>(tm_val.tm_min));
                mem.aot_store16(a0 + 10u, static_cast<uint16_t>(tm_val.tm_sec));
                mem.aot_store32(a0 + 12u, static_cast<uint32_t>(ticks % 1000000ull));
            }
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceRtcGetAccumulativeTime") {
            SetRet64(ctx, static_cast<uint64_t>(st.boot->system.SceKernelGetSystemTimeWide()));
            return false;
        }
    }
    if (lib == "scePower") {
        if (name == "scePowerGetPllClockFrequencyInt") { SetRet32(ctx, 333u); return false; }
        if (name == "scePowerRegisterCallback" || name == "scePowerUnregitserCallback" ||
            name == "scePowerTick") {
            SetRet32(ctx, 0u);
            return false;
        }
    }
    if (lib == "sceImpose" && !name.empty()) { SetRet32(ctx, 0u); return false; }
    if (lib == "sceUtility") {
        if (name == "sceUtilityGetSystemParamInt" && a1 && IsGuestAddrReadable(a1)) {
            uint32_t val = 0u;
            if (a0 == 1u) val = 1u;      // LANGUAGE = English
            else if (a0 == 2u) val = 1u; // TIME_FORMAT = 12H
            else if (a0 == 3u) val = 1u; // DATE_FORMAT = MMDDYYYY
            else if (a0 == 9u) val = 1u; // BUTTON_PREFERENCE = Cross confirm
            mem.aot_store32(a1, val);
            SetRet32(ctx, 0u);
            return false;
        }
        if (name == "sceUtilityGetSystemParamString" && a1 && IsGuestAddrReadable(a1)) {
            const char* nick = "Aya";
            WriteGuestZeros(mem, a1, std::min<uint32_t>(a2, 128u));
            WriteGuestBytes(mem, a1, reinterpret_cast<const uint8_t*>(nick), 3u);
            SetRet32(ctx, 0u);
            return false;
        }
        if (!name.empty()) {
            SetRet32(ctx, 0u);
            return false;
        }
    }

    // --- Offline networking ---
    if (lib == "sceWlanDrv") { SetRet32(ctx, 0u); return false; }
    if (lib == "sceNet" || lib == "sceNetApctl" || lib == "sceNetAdhocctl" ||
        lib == "sceNetInet" || lib == "sceNetResolver" || lib == "sceHttp" ||
        lib == "sceParseHttp" || lib == "sceOpenPSID") {
        SetRet32(ctx, 0u);
        return false;
    }

    // Log unhandled / unresolved stubs once (e.g. sceSasCore/sceAtrac3plus/sceMpeg pending Tahap 4)
    DiagState().RecordUnhandled(stub.library, stub.nid, stub.stub_address, stub.name);
    SetRet32(ctx, 0u);
    return false;
}

template <std::size_t Index>
void StubTrampoline(psprecomp::Runtime& rt, psprecomp::AllegrexContext& ctx) {
    ActiveRuntimeState* active = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_active_mutex);
        active = g_active;
    }
    if (!active) {
        SetRet32(ctx, 0u);
        ctx.pc = ctx.gpr[31];
        return;
    }
    const bool switched = DispatchPspStub(*active, kUlus10567ImportStubs[Index], rt, ctx);
    if (!switched) {
        ctx.pc = ctx.gpr[31];  // return to MIPS $ra so chained callers & outer loop resume cleanly
    }
}

template <std::size_t... Is>
constexpr std::array<psprecomp::Runtime::RecompiledFunction, sizeof...(Is)>
MakeStubTrampolineTable(std::index_sequence<Is...>) noexcept {
    return {{&StubTrampoline<Is>...}};
}

void RegisterAllStubs(psprecomp::Runtime& rt) {
    static constexpr auto kTrampolines =
        MakeStubTrampolineTable(std::make_index_sequence<kUlus10567ImportStubs.size()>{});
    for (std::size_t i = 0; i < kUlus10567ImportStubs.size(); ++i) {
        const auto& stub = kUlus10567ImportStubs[i];
        std::string label = (stub.name && stub.name[0])
                                ? std::string(stub.library) + "::" + stub.name
                                : std::string(stub.library) + "::stub";
        rt.register_function(stub.stub_address, kTrampolines[i], std::move(label));
    }
}

#endif  // PSPRECOMP_HAS_GAME_CODE && HAVE_PSPRECOMP_HEADERS

}  // namespace

bool RuntimeHost::HasCompiledGameRuntime() noexcept {
#if PSPRECOMP_HAS_GAME_CODE && HAVE_PSPRECOMP_HEADERS
    return true;
#else
    return false;
#endif
}

void RuntimeHost::RunGame(BootContext& ctx) {
#if PSPRECOMP_HAS_GAME_CODE && HAVE_PSPRECOMP_HEADERS
    if (ctx.elf_bytes.empty()) {
        const std::string msg = "ELF terdekripsi belum tersedia (GAME_DECRYPTED.ELF)";
        DiagState().SetShortStatus(msg);
        DiagState().PushEvent(msg);
        T3B_LOGE("%s", msg.c_str());
        return;
    }

    try {
        psprecomp::Runtime rt(32u * 1024u * 1024u);
        auto elf = psprecomp::Elf32Image::from_bytes(ctx.elf_bytes, ctx.elf_source);
        const auto reloc = elf.load_and_relocate(rt.memory(), kUlus10567LoadBase);
        const uint32_t entry = elf.runtime_entry(kUlus10567LoadBase);
        std::vector<uint8_t>().swap(ctx.elf_bytes);  // Free ~4.5 MB ELF buffer once relocated into guest RAM

        RegisterGeneratedCode(rt);
        RegisterAllStubs(rt);
        rt.register_function(kBootstrapTrampolineAddr, &BootstrapTrampoline, "t3b::bootstrap");
        rt.register_function(kExitTrampolineAddr, &ExitTrampoline, "t3b::exit_trampoline");

        ActiveRuntimeState active;
        active.boot = &ctx;
        active.rt = &rt;
        {
            std::lock_guard<std::mutex> lock(g_active_mutex);
            g_active = &active;
        }
        {
            auto& ds = DiagState();
            std::lock_guard<std::mutex> lock(ds.mutex);
            ds.diag.runtime_active = true;
            ds.diag.elf_loaded = true;
            ds.diag.entry_addr = entry;
            ds.diag.reloc_total = reloc.total;
            ds.diag.stubs_registered = static_cast<uint32_t>(kUlus10567ImportStubs.size());
            ds.diag.registry_symbol = GeneratedRegistrySymbol();
            ds.diag.elf_source = ctx.elf_source;
            ds.short_status = "Booting ULUS10567 @ 0x08AF9774...";
        }
        DiagState().PushEvent("ELF relocated: " + std::to_string(reloc.total) + " relocs");
        DiagState().PushEvent(std::string("Registry: ") + GeneratedRegistrySymbol());
        T3B_LOGI("Starting psprecomp::Runtime via bootstrap=0x%08X -> entry=0x%08X relocs=%u funcs=%zu stubs=%zu",
                 kBootstrapTrampolineAddr, entry, reloc.total, rt.function_count(), kUlus10567ImportStubs.size());

        rt.run(kBootstrapTrampolineAddr, 100000000000ULL);

        const std::string reason = rt.stopped() ? rt.stop_reason() : "dispatch limit reached";
        {
            auto& ds = DiagState();
            std::lock_guard<std::mutex> lock(ds.mutex);
            ds.diag.runtime_active = false;
            ds.diag.stop_reason = reason;
            ds.short_status = "Runtime berhenti: " + reason;
        }
        DiagState().PushEvent("Stopped: " + reason);
        T3B_LOGI("psprecomp::Runtime stopped: %s", reason.c_str());

        {
            std::lock_guard<std::mutex> lock(g_active_mutex);
            g_active = nullptr;
        }
    } catch (const std::exception& ex) {
        {
            std::lock_guard<std::mutex> lock(g_active_mutex);
            g_active = nullptr;
        }
        std::string full_msg;
        {
            auto& ds = DiagState();
            std::lock_guard<std::mutex> lock(ds.mutex);
            ds.diag.runtime_active = false;
            ds.diag.stop_reason = ex.what();
            std::ostringstream oss;
            oss << "Exception: " << ex.what() << "\n"
                << "HLE Calls: " << ds.diag.total_hle_calls
                << " | Last: " << (ds.diag.last_hle_call.empty() ? "none" : ds.diag.last_hle_call);
            if (!ds.diag.unhandled_nids.empty()) {
                oss << "\nUnhandled: " << ds.diag.unhandled_nids.front();
            }
            if (!ds.diag.recent_events.empty()) {
                oss << "\nTrace:";
                const size_t start = ds.diag.recent_events.size() > 6 ? ds.diag.recent_events.size() - 6 : 0;
                for (size_t i = start; i < ds.diag.recent_events.size(); ++i) {
                    oss << "\n  " << ds.diag.recent_events[i];
                }
            }
            full_msg = oss.str();
            ds.short_status = full_msg;
        }
        DiagState().PushEvent(std::string("Exception: ") + ex.what());
        T3B_LOGE("RuntimeHost exception: %s", full_msg.c_str());
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(g_active_mutex);
            g_active = nullptr;
        }
        auto& ds = DiagState();
        std::lock_guard<std::mutex> lock(ds.mutex);
        ds.diag.runtime_active = false;
        ds.diag.stop_reason = "unknown native exception";
        ds.short_status = "Exception: unknown C++ error (HLE Calls=" +
                          std::to_string(ds.diag.total_hle_calls) + ")";
        T3B_LOGE("RuntimeHost unknown exception");
    }
#else
    (void)ctx;
    DiagState().SetShortStatus("Host build tanpa PSPRecomp codegen");
#endif
}

void RuntimeHost::RequestStop(const char* reason) {
#if PSPRECOMP_HAS_GAME_CODE && HAVE_PSPRECOMP_HEADERS
    std::lock_guard<std::mutex> lock(g_active_mutex);
    if (g_active && g_active->rt) {
        g_active->rt->stop(reason ? reason : "stop requested");
    }
#else
    (void)reason;
#endif
}

std::string RuntimeHost::GetShortStatus() const {
    auto& ds = DiagState();
    std::lock_guard<std::mutex> lock(ds.mutex);
    return ds.short_status;
}

std::string RuntimeHost::FormatDiagnostics() const {
    auto& ds = DiagState();
    std::lock_guard<std::mutex> lock(ds.mutex);
    std::ostringstream oss;
    oss << "Status: " << ds.short_status << "\n";
    oss << "ELF: " << (ds.diag.elf_loaded ? "LOADED" : "NONE")
        << (ds.diag.elf_source.empty() ? "" : (" (" + ds.diag.elf_source + ")")) << "\n";
    if (ds.diag.elf_loaded) {
        oss << "Entry: 0x" << std::hex << std::uppercase << ds.diag.entry_addr
            << std::dec << " | Relocs: " << ds.diag.reloc_total
            << " | Stubs: " << ds.diag.stubs_registered << "\n";
        oss << "Registry: " << ds.diag.registry_symbol << "\n";
    }
    oss << "HLE Calls: " << ds.diag.total_hle_calls
        << " | Display: " << ds.diag.display_frames
        << " | GE: " << ds.diag.ge_lists
        << " | IO: " << ds.diag.io_opens
        << " | Audio: " << ds.diag.audio_pushes << "\n";
    if (!ds.diag.last_hle_call.empty()) {
        oss << "Last Call: " << ds.diag.last_hle_call << "\n";
    }
    if (!ds.diag.stop_reason.empty()) {
        oss << "Stop Reason: " << ds.diag.stop_reason << "\n";
    }
    if (!ds.diag.unhandled_nids.empty()) {
        oss << "Unhandled NIDs (" << ds.diag.unhandled_nids.size() << "):\n";
        for (size_t i = 0; i < std::min<size_t>(ds.diag.unhandled_nids.size(), 8); ++i) {
            oss << "  - " << ds.diag.unhandled_nids[i] << "\n";
        }
    }
    if (!ds.diag.recent_events.empty()) {
        oss << "Recent Events:\n";
        for (const auto& ev : ds.diag.recent_events) {
            oss << "  " << ev << "\n";
        }
    }
    return oss.str();
}

}  // namespace t3b
