#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace t3b {

struct IsoFileEntry {
    std::string name;
    uint32_t lba = 0;
    uint32_t size = 0;
    bool is_directory = false;
};

/**
 * Thread-safe ISO9660 reader operating directly on an Android SAF detached file descriptor
 * using pread64 so multi-GB PSP ISOs are streamed without loading into RAM.
 */
class Iso9660Reader {
public:
    static constexpr uint32_t kSectorSize = 2048;

    Iso9660Reader() = default;
    ~Iso9660Reader();

    Iso9660Reader(const Iso9660Reader&) = delete;
    Iso9660Reader& operator=(const Iso9660Reader&) = delete;

    // Takes ownership of fd and closes any previously mounted fd.
    bool MountFd(int fd, const std::string& display_name);
    void Unmount();

    bool IsMounted() const;
    std::string GetSummary() const;
    std::string GetVolumeId() const;
    std::string GetDiscId() const;
    std::string GetGameTitle() const;

    bool Stat(const std::string& psp_path, IsoFileEntry& out_entry) const;
    bool ListDirectory(const std::string& psp_path, std::vector<IsoFileEntry>& out_entries) const;
    int64_t ReadAt(uint32_t lba, uint64_t file_offset, uint32_t file_size, void* dst, uint64_t len) const;

private:
    bool ParsePrimaryVolumeDescriptorLocked();
    void ReadParamSfoMetadataLocked();
    bool ReadSectorsLocked(uint32_t lba, void* dst, size_t byte_count) const;
    bool ParseDirectoryLocked(uint32_t dir_lba, uint32_t dir_size, std::vector<IsoFileEntry>& out) const;
    bool ResolvePathLocked(const std::string& raw_path, IsoFileEntry& out_entry) const;
    static std::string NormalizePath(const std::string& raw_path);
    static std::string ToUpper(std::string s);

    static constexpr size_t kReadAheadBytes = 256u * 1024u;

    mutable std::mutex mutex_;
    int fd_ = -1;
    uint64_t image_size_ = 0;
    std::string display_name_;
    std::string volume_id_;
    std::string disc_id_;
    std::string game_title_;
    uint32_t root_lba_ = 0;
    uint32_t root_size_ = 0;
    bool has_boot_bin_ = false;
    bool has_eboot_bin_ = false;

    // 256 KB sequential read-ahead cache to reduce Android SAF pread64 syscall overhead
    mutable std::vector<uint8_t> ra_buffer_;
    mutable uint64_t ra_disk_offset_ = 0;
    mutable size_t ra_valid_bytes_ = 0;
};

}  // namespace t3b
