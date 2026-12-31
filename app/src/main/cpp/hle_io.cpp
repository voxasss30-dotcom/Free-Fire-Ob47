#include "hle_io.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <filesystem>

namespace t3b {

namespace {

constexpr int32_t kPspErrNoEntry = static_cast<int32_t>(0x80010002);
constexpr int32_t kPspErrBadFd = static_cast<int32_t>(0x80010009);
constexpr int32_t kPspErrReadOnly = static_cast<int32_t>(0x8001001E);
constexpr int32_t kPspO_WRONLY = 0x0002;
constexpr int32_t kPspO_RDWR = 0x0003;
constexpr int32_t kPspO_CREAT = 0x0200;
constexpr int32_t kPspO_TRUNC = 0x0400;

}  // namespace

HleIo::HleIo(Iso9660Reader& iso) : iso_(iso) {}

void HleIo::SetMemStickRoot(const std::string& host_dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    ms0_root_ = host_dir;
    std::error_code ec;
    std::filesystem::create_directories(ms0_root_ + "/PSP/SAVEDATA", ec);
}

bool HleIo::IsDiscPath(const std::string& path) {
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return lower.rfind("disc0:", 0) == 0 ||
           lower.rfind("umd0:", 0) == 0 ||
           lower.rfind("umd1:", 0) == 0 ||
           lower.find(':') == std::string::npos;
}

std::string HleIo::ResolveMemStickPath(const std::string& psp_path) const {
    std::string rel = psp_path;
    const size_t colon = rel.find(':');
    if (colon != std::string::npos) {
        rel = rel.substr(colon + 1);
    }
    std::replace(rel.begin(), rel.end(), '\\', '/');
    while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
    // Prevent directory traversal outside app storage
    std::filesystem::path cleaned = std::filesystem::path(rel).lexically_normal();
    return (std::filesystem::path(ms0_root_) / cleaned).string();
}

int32_t HleIo::SceIoOpen(const char* path, int32_t flags, int32_t /*mode*/) {
    if (!path || !*path) return kPspErrNoEntry;
    std::string spath(path);

    if (IsDiscPath(spath)) {
        IsoFileEntry entry;
        if (!iso_.Stat(spath, entry) || entry.is_directory) {
            return kPspErrNoEntry;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const int32_t fd = next_fd_++;
        open_files_[fd] = OpenFileHandle{true, entry.lba, entry.size, 0, -1};
        return fd;
    }

    // ms0:/ file access inside app-private directory
    std::string host_path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ms0_root_.empty()) return kPspErrNoEntry;
        host_path = ResolveMemStickPath(spath);
    }

    int host_flags = O_RDONLY;
    const int acc = flags & 0x0003;
    if (acc == kPspO_WRONLY) host_flags = O_WRONLY;
    else if (acc == kPspO_RDWR) host_flags = O_RDWR;
    if (flags & kPspO_CREAT) {
        host_flags |= O_CREAT;
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(host_path).parent_path(), ec);
    }
    if (flags & kPspO_TRUNC) host_flags |= O_TRUNC;

    const int hfd = ::open(host_path.c_str(), host_flags, 0644);
    if (hfd < 0) return kPspErrNoEntry;

    std::lock_guard<std::mutex> lock(mutex_);
    const int32_t fd = next_fd_++;
    open_files_[fd] = OpenFileHandle{false, 0, 0, 0, hfd};
    return fd;
}

int32_t HleIo::SceIoClose(int32_t fd) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = open_files_.find(fd);
    if (it == open_files_.end()) return kPspErrBadFd;
    if (!it->second.is_iso && it->second.host_fd >= 0) {
        ::close(it->second.host_fd);
    }
    open_files_.erase(it);
    return 0;
}

int32_t HleIo::SceIoRead(int32_t fd, void* dst, int32_t size) {
    if (!dst || size < 0) return kPspErrBadFd;
    OpenFileHandle handle{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = open_files_.find(fd);
        if (it == open_files_.end()) return kPspErrBadFd;
        handle = it->second;
    }

    if (handle.is_iso) {
        const int64_t n = iso_.ReadAt(handle.lba, handle.cursor, handle.size, dst, static_cast<uint64_t>(size));
        if (n < 0) return kPspErrBadFd;
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = open_files_.find(fd);
        if (it != open_files_.end()) {
            it->second.cursor += static_cast<uint64_t>(n);
        }
        return static_cast<int32_t>(n);
    }

    const ssize_t n = ::read(handle.host_fd, dst, static_cast<size_t>(size));
    return n < 0 ? kPspErrBadFd : static_cast<int32_t>(n);
}

int32_t HleIo::SceIoWrite(int32_t fd, const void* src, int32_t size) {
    if (!src || size < 0) return kPspErrBadFd;
    OpenFileHandle handle{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = open_files_.find(fd);
        if (it == open_files_.end()) return kPspErrBadFd;
        handle = it->second;
    }
    if (handle.is_iso) return kPspErrReadOnly;
    const ssize_t n = ::write(handle.host_fd, src, static_cast<size_t>(size));
    return n < 0 ? kPspErrBadFd : static_cast<int32_t>(n);
}

int64_t HleIo::SceIoLseek(int32_t fd, int64_t offset, int32_t whence) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = open_files_.find(fd);
    if (it == open_files_.end()) return kPspErrBadFd;

    if (it->second.is_iso) {
        int64_t base = 0;
        if (whence == kPspSeekSet) base = 0;
        else if (whence == kPspSeekCur) base = static_cast<int64_t>(it->second.cursor);
        else if (whence == kPspSeekEnd) base = static_cast<int64_t>(it->second.size);
        else return kPspErrBadFd;
        int64_t next = base + offset;
        if (next < 0) next = 0;
        it->second.cursor = static_cast<uint64_t>(next);
        return next;
    }

    int host_whence = SEEK_SET;
    if (whence == kPspSeekCur) host_whence = SEEK_CUR;
    else if (whence == kPspSeekEnd) host_whence = SEEK_END;
    return static_cast<int64_t>(::lseek64(it->second.host_fd, static_cast<off64_t>(offset), host_whence));
}

int32_t HleIo::SceIoLseek32(int32_t fd, int32_t offset, int32_t whence) {
    return static_cast<int32_t>(SceIoLseek(fd, offset, whence));
}

int32_t HleIo::SceIoDopen(const char* path) {
    if (!path || !*path) return kPspErrNoEntry;
    std::vector<IsoFileEntry> entries;
    if (!iso_.ListDirectory(path, entries)) {
        return kPspErrNoEntry;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const int32_t dfd = next_fd_++;
    open_dirs_[dfd] = OpenDirHandle{std::move(entries), 0};
    return dfd;
}

int32_t HleIo::SceIoDread(int32_t dfd, PspIoDirent& out_ent) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = open_dirs_.find(dfd);
    if (it == open_dirs_.end()) return kPspErrBadFd;
    if (it->second.index >= it->second.entries.size()) return 0;

    const IsoFileEntry& e = it->second.entries[it->second.index++];
    out_ent.name = e.name;
    out_ent.stat.size = e.size;
    out_ent.stat.mode = e.is_directory ? 0x116D : 0x216D;  // PSP dir/file mode bits
    out_ent.stat.attr = e.is_directory ? 0x10 : 0x20;
    return 1;
}

int32_t HleIo::SceIoDclose(int32_t dfd) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = open_dirs_.find(dfd);
    if (it == open_dirs_.end()) return kPspErrBadFd;
    open_dirs_.erase(it);
    return 0;
}

int32_t HleIo::SceIoGetstat(const char* path, PspIoStat& out_stat) {
    if (!path || !*path) return kPspErrNoEntry;
    std::string spath(path);
    if (IsDiscPath(spath)) {
        IsoFileEntry entry;
        if (!iso_.Stat(spath, entry)) return kPspErrNoEntry;
        out_stat.size = entry.size;
        out_stat.mode = entry.is_directory ? 0x116D : 0x216D;
        out_stat.attr = entry.is_directory ? 0x10 : 0x20;
        return 0;
    }

    std::string host_path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ms0_root_.empty()) return kPspErrNoEntry;
        host_path = ResolveMemStickPath(spath);
    }
    struct stat st {};
    if (::stat(host_path.c_str(), &st) != 0) return kPspErrNoEntry;
    out_stat.size = st.st_size;
    out_stat.mode = S_ISDIR(st.st_mode) ? 0x11FF : 0x21FF;
    out_stat.attr = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
    return 0;
}

}  // namespace t3b
