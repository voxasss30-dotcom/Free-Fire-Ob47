#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace t3b {

class AAudioBackend;
class Gles3Renderer;
class HleCtrl;
class HleIo;
class HleSystem;

struct BootDiagnostics {
    bool runtime_active = false;
    bool elf_loaded = false;
    uint32_t entry_addr = 0;
    uint32_t reloc_total = 0;
    uint32_t stubs_registered = 0;
    uint64_t total_hle_calls = 0;
    uint64_t display_frames = 0;
    uint64_t ge_lists = 0;
    uint64_t ge_prims = 0;
    uint64_t io_opens = 0;
    uint64_t audio_pushes = 0;
    std::string registry_symbol;
    std::string elf_source;
    std::string last_hle_call;
    std::string stop_reason;
    std::vector<std::string> unhandled_nids;
    std::vector<std::string> recent_events;
};

struct BootContext {
    HleIo& io;
    HleCtrl& ctrl;
    HleSystem& system;
    Gles3Renderer& renderer;
    AAudioBackend& audio;
    std::atomic<bool>& running;
    std::atomic<bool>& paused;
    std::vector<uint8_t> elf_bytes;
    std::string elf_source;
};

class RuntimeHost {
public:
    static bool HasCompiledGameRuntime() noexcept;

    // Blocking boot entry intended to run on game_thread.
    // Loads & relocates ULUS10567 ELF into psprecomp::Runtime::memory(),
    // registers generated code + all 273 real import stubs, and runs entry 0x08AF9774.
    void RunGame(BootContext& ctx);

    // Thread-safe request to stop an active psprecomp::Runtime loop.
    void RequestStop(const char* reason);

    // Snapshot for in-app HUD / diagnostics view (no adb needed).
    std::string FormatDiagnostics() const;
    std::string GetShortStatus() const;
};

}  // namespace t3b
