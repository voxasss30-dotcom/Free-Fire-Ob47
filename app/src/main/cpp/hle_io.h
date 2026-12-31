#pragma once

#include "iso9660_reader.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace t3b {

// PSP standard seek whence values
constexpr int kPspSeekSet = 0;
constexpr int kPspSeekCur = 1;
constexpr int kPspSeekEnd = 2;

// Minimal PSP SceIoStat layout subset for HLE calls
struct PspIoStat {
    uint32_t mode = 0;
    uint32_t attr = 0;
    int64_t size = 0;
};

struct PspIoDirent {
    PspIoStat stat;
    std::string name;
};

/**
 * HLE implementation of PSP sceIo* routed to:
 * - disc0:/ / umd0:/ -> direct ISO9660 reader backed by Android SAF fd
 * - ms0:/            -> app-private storage directory for saves/config
 */
class HleIo {
public:
    explicit HleIo(Iso9660Reader& iso);

    void SetMemStickRoot(const std::string& host_dir);

    int32_t SceIoOpen(const char* path, int32_t flags, int32_t mode);
    int32_t SceIoClose(int32_t fd);
    int32_t SceIoRead(int32_t fd, void* dst, int32_t size);
    int32_t SceIoWrite(int32_t fd, const void* src, int32_t size);
    int64_t SceIoLseek(int32_t fd, int64_t offset, int32_t whence);
    int32_t SceIoLseek32(int32_t fd, int32_t offset, int32_t whence);
    int32_t SceIoDopen(const char* path);
    int32_t SceIoDread(int32_t dfd, PspIoDirent& out_ent);
    int32_t SceIoDclose(int32_t dfd);
    int32_t SceIoGetstat(const char* path, PspIoStat& out_stat);

private:
    struct OpenFileHandle {
        bool is_iso = false;
        // ISO fields
        uint32_t lba = 0;
        uint32_t size = 0;
        uint64_t cursor = 0;
        // Host ms0 fields
        int host_fd = -1;
    };

    struct OpenDirHandle {
        std::vector<IsoFileEntry> entries;
        size_t index = 0;
    };

    static bool IsDiscPath(const std::string& path);
    std::string ResolveMemStickPath(const std::string& psp_path) const;

    Iso9660Reader& iso_;
    std::mutex mutex_;
    std::string ms0_root_;
    int32_t next_fd_ = 16;
    std::unordered_map<int32_t, OpenFileHandle> open_files_;
    std::unordered_map<int32_t, OpenDirHandle> open_dirs_;
};

}  // namespace t3b
