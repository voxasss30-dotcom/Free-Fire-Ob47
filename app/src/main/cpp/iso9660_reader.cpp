#include "iso9660_reader.h"

#include <android/log.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <sstream>

#define LOG_TAG "T3B_ISO9660"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace t3b {

namespace {

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) |
           (static_cast<uint16_t>(p[1]) << 8);
}

std::string TrimRightSpaces(const char* data, size_t len) {
    std::string s(data, len);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0' || s.back() == '\r' || s.back() == '\n')) {
        s.pop_back();
    }
    return s;
}

}  // namespace

Iso9660Reader::~Iso9660Reader() {
    Unmount();
}

bool Iso9660Reader::MountFd(int fd, const std::string& display_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }

    image_size_ = 0;
    volume_id_.clear();
    disc_id_.clear();
    game_title_.clear();
    root_lba_ = 0;
    root_size_ = 0;
    has_boot_bin_ = false;
    has_eboot_bin_ = false;
    ra_valid_bytes_ = 0;
    ra_disk_offset_ = 0;
    display_name_ = display_name;

    if (fd < 0) {
        LOGE("MountFd received invalid fd");
        return false;
    }

    struct stat st {};
    if (::fstat(fd, &st) == 0 && st.st_size > 0) {
        image_size_ = static_cast<uint64_t>(st.st_size);
    } else {
        off64_t end = ::lseek64(fd, 0, SEEK_END);
        if (end > 0) {
            image_size_ = static_cast<uint64_t>(end);
        }
    }

    fd_ = fd;
    if (!ParsePrimaryVolumeDescriptorLocked()) {
        LOGE("Failed to parse ISO9660 Primary Volume Descriptor for %s", display_name.c_str());
        ::close(fd_);
        fd_ = -1;
        return false;
    }

    IsoFileEntry entry;
    has_boot_bin_ = ResolvePathLocked("PSP_GAME/SYSDIR/BOOT.BIN", entry) && !entry.is_directory;
    has_eboot_bin_ = ResolvePathLocked("PSP_GAME/SYSDIR/EBOOT.BIN", entry) && !entry.is_directory;
    ReadParamSfoMetadataLocked();

    LOGI("Mounted ISO '%s' (vol='%s', disc='%s', title='%s', size=%llu, BOOT=%d, EBOOT=%d)",
         display_name_.c_str(),
         volume_id_.c_str(),
         disc_id_.c_str(),
         game_title_.c_str(),
         static_cast<unsigned long long>(image_size_),
         has_boot_bin_ ? 1 : 0,
         has_eboot_bin_ ? 1 : 0);
    return true;
}

void Iso9660Reader::Unmount() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    ra_valid_bytes_ = 0;
    ra_disk_offset_ = 0;
    ra_buffer_.clear();
}

bool Iso9660Reader::IsMounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return fd_ >= 0 && root_lba_ > 0;
}

std::string Iso9660Reader::GetVolumeId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return volume_id_;
}

std::string Iso9660Reader::GetDiscId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return disc_id_;
}

std::string Iso9660Reader::GetGameTitle() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return game_title_;
}

std::string Iso9660Reader::GetSummary() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) {
        return "Belum ada ISO valid yang ter-mount.";
    }
    const double mb = static_cast<double>(image_size_) / (1024.0 * 1024.0);
    std::ostringstream oss;
    oss << "File   : " << display_name_ << "\n";
    if (!game_title_.empty()) oss << "Judul  : " << game_title_ << "\n";
    if (!disc_id_.empty()) oss << "DiscID : " << disc_id_ << "\n";
    oss << "Volume : " << (volume_id_.empty() ? "(kosong)" : volume_id_) << "\n";
    oss.setf(std::ios::fixed);
    oss.precision(1);
    oss << "Ukuran : " << mb << " MB\n";
    oss << "BOOT.BIN  : " << (has_boot_bin_ ? "Ada" : "Tidak ada") << "\n";
    oss << "EBOOT.BIN : " << (has_eboot_bin_ ? "Ada" : "Tidak ada");
    return oss.str();
}

bool Iso9660Reader::ReadSectorsLocked(uint32_t lba, void* dst, size_t byte_count) const {
    if (fd_ < 0) return false;
    uint8_t* out = static_cast<uint8_t*>(dst);
    size_t remaining = byte_count;
    off64_t offset = static_cast<off64_t>(lba) * static_cast<off64_t>(kSectorSize);
    while (remaining > 0) {
        ssize_t n = ::pread64(fd_, out, remaining, offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            LOGE("pread64 error at offset %lld: %s", static_cast<long long>(offset), std::strerror(errno));
            return false;
        }
        if (n == 0) {
            break;
        }
        out += n;
        offset += n;
        remaining -= static_cast<size_t>(n);
    }
    return remaining == 0;
}

bool Iso9660Reader::ParsePrimaryVolumeDescriptorLocked() {
    uint8_t sector[kSectorSize];
    for (uint32_t lba = 16; lba < 32; ++lba) {
        if (!ReadSectorsLocked(lba, sector, kSectorSize)) {
            return false;
        }
        if (std::memcmp(sector + 1, "CD001", 5) != 0) {
            return false;
        }
        const uint8_t type = sector[0];
        if (type == 1) {
            // Primary Volume Descriptor
            volume_id_ = TrimRightSpaces(reinterpret_cast<const char*>(sector + 40), 32);
            const uint8_t* root_rec = sector + 156;
            root_lba_ = ReadLe32(root_rec + 2);
            root_size_ = ReadLe32(root_rec + 10);
            return root_lba_ > 0 && root_size_ > 0;
        }
        if (type == 255) {
            break;
        }
    }
    return false;
}

void Iso9660Reader::ReadParamSfoMetadataLocked() {
    IsoFileEntry sfo_entry;
    if (!ResolvePathLocked("PSP_GAME/PARAM.SFO", sfo_entry) || sfo_entry.is_directory) {
        return;
    }
    if (sfo_entry.size < 20 || sfo_entry.size > 1024 * 1024) {
        return;
    }
    std::vector<uint8_t> buf(sfo_entry.size);
    const size_t aligned_size = ((sfo_entry.size + kSectorSize - 1) / kSectorSize) * kSectorSize;
    std::vector<uint8_t> raw(aligned_size);
    if (!ReadSectorsLocked(sfo_entry.lba, raw.data(), aligned_size)) {
        return;
    }
    std::memcpy(buf.data(), raw.data(), sfo_entry.size);
    if (buf[0] != 0x00 || buf[1] != 'P' || buf[2] != 'S' || buf[3] != 'F') {
        return;
    }
    const uint32_t key_table = ReadLe32(buf.data() + 8);
    const uint32_t data_table = ReadLe32(buf.data() + 12);
    const uint32_t count = ReadLe32(buf.data() + 16);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t off = 20 + static_cast<size_t>(i) * 16;
        if (off + 16 > buf.size()) break;
        const uint16_t key_off = ReadLe16(buf.data() + off);
        const uint32_t data_len = ReadLe32(buf.data() + off + 4);
        const uint32_t val_off = ReadLe32(buf.data() + off + 12);
        const size_t abs_key = static_cast<size_t>(key_table) + key_off;
        const size_t abs_val = static_cast<size_t>(data_table) + val_off;
        if (abs_key >= buf.size() || abs_val + data_len > buf.size()) continue;
        std::string key(reinterpret_cast<const char*>(buf.data() + abs_key));
        std::string val = TrimRightSpaces(reinterpret_cast<const char*>(buf.data() + abs_val), data_len);
        if (key == "DISC_ID") disc_id_ = val;
        if (key == "TITLE") game_title_ = val;
    }
}

bool Iso9660Reader::ParseDirectoryLocked(uint32_t dir_lba, uint32_t dir_size, std::vector<IsoFileEntry>& out) const {
    out.clear();
    if (dir_size == 0 || dir_size > 16u * 1024u * 1024u) {
        return false;
    }
    const size_t read_size = ((dir_size + kSectorSize - 1) / kSectorSize) * kSectorSize;
    std::vector<uint8_t> data(read_size);
    if (!ReadSectorsLocked(dir_lba, data.data(), read_size)) {
        return false;
    }
    size_t pos = 0;
    while (pos < dir_size) {
        const uint8_t rec_len = data[pos];
        if (rec_len == 0) {
            const size_t next_sector = ((pos / kSectorSize) + 1) * kSectorSize;
            if (next_sector >= dir_size) break;
            pos = next_sector;
            continue;
        }
        if (pos + rec_len > data.size() || rec_len < 34) break;
        const uint8_t name_len = data[pos + 32];
        if (pos + 33 + name_len <= data.size()) {
            if (!(name_len == 1 && (data[pos + 33] == 0x00 || data[pos + 33] == 0x01))) {
                std::string name(reinterpret_cast<const char*>(data.data() + pos + 33), name_len);
                const size_t semi = name.find(';');
                if (semi != std::string::npos) {
                    name.resize(semi);
                }
                IsoFileEntry entry;
                entry.name = std::move(name);
                entry.lba = ReadLe32(data.data() + pos + 2);
                entry.size = ReadLe32(data.data() + pos + 10);
                entry.is_directory = (data[pos + 25] & 0x02) != 0;
                out.push_back(std::move(entry));
            }
        }
        pos += rec_len;
    }
    return true;
}

std::string Iso9660Reader::NormalizePath(const std::string& raw_path) {
    std::string p = raw_path;
    // Strip PSP device prefixes like disc0:/ or umd0:/
    const size_t colon = p.find(':');
    if (colon != std::string::npos) {
        p = p.substr(colon + 1);
    }
    std::replace(p.begin(), p.end(), '\\', '/');
    while (!p.empty() && p.front() == '/') {
        p.erase(p.begin());
    }
    while (!p.empty() && p.back() == '/') {
        p.pop_back();
    }
    return p;
}

std::string Iso9660Reader::ToUpper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return s;
}

bool Iso9660Reader::ResolvePathLocked(const std::string& raw_path, IsoFileEntry& out_entry) const {
    if (fd_ < 0 || root_lba_ == 0) return false;
    const std::string norm = NormalizePath(raw_path);
    if (norm.empty()) {
        out_entry = IsoFileEntry{"", root_lba_, root_size_, true};
        return true;
    }

    IsoFileEntry current{"", root_lba_, root_size_, true};
    size_t start = 0;
    while (start < norm.size()) {
        size_t slash = norm.find('/', start);
        const std::string part = (slash == std::string::npos)
                                     ? norm.substr(start)
                                     : norm.substr(start, slash - start);
        if (!part.empty() && part != ".") {
            if (!current.is_directory) return false;
            std::vector<IsoFileEntry> children;
            if (!ParseDirectoryLocked(current.lba, current.size, children)) return false;
            const std::string want = ToUpper(part);
            auto it = std::find_if(children.begin(), children.end(), [&](const IsoFileEntry& e) {
                return ToUpper(e.name) == want;
            });
            if (it == children.end()) return false;
            current = *it;
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    out_entry = current;
    return true;
}

bool Iso9660Reader::Stat(const std::string& psp_path, IsoFileEntry& out_entry) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ResolvePathLocked(psp_path, out_entry);
}

bool Iso9660Reader::ListDirectory(const std::string& psp_path, std::vector<IsoFileEntry>& out_entries) const {
    std::lock_guard<std::mutex> lock(mutex_);
    IsoFileEntry dir;
    if (!ResolvePathLocked(psp_path, dir) || !dir.is_directory) {
        return false;
    }
    return ParseDirectoryLocked(dir.lba, dir.size, out_entries);
}

int64_t Iso9660Reader::ReadAt(uint32_t lba, uint64_t file_offset, uint32_t file_size, void* dst, uint64_t len) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0 || !dst) return -1;
    if (file_offset >= file_size) return 0;
    const uint64_t to_read = std::min<uint64_t>(len, static_cast<uint64_t>(file_size) - file_offset);
    if (to_read == 0) return 0;

    uint8_t* out = static_cast<uint8_t*>(dst);
    uint64_t remaining = to_read;
    uint64_t disk_offset = static_cast<uint64_t>(lba) * static_cast<uint64_t>(kSectorSize) + file_offset;

    // Bypass cache for very large bulk reads to avoid extra memcpy
    if (to_read >= kReadAheadBytes) {
        while (remaining > 0) {
            const ssize_t n = ::pread64(fd_, out, static_cast<size_t>(remaining), static_cast<off64_t>(disk_offset));
            if (n < 0) {
                if (errno == EINTR) continue;
                LOGE("ReadAt pread64 failed: %s", std::strerror(errno));
                return -1;
            }
            if (n == 0) break;
            out += n;
            disk_offset += static_cast<uint64_t>(n);
            remaining -= static_cast<uint64_t>(n);
        }
        return static_cast<int64_t>(to_read - remaining);
    }

    // Sequential 256 KB read-ahead cache for small/medium asset reads
    if (ra_buffer_.size() < kReadAheadBytes) {
        ra_buffer_.resize(kReadAheadBytes);
    }

    while (remaining > 0) {
        const bool hit = (ra_valid_bytes_ > 0) &&
                         (disk_offset >= ra_disk_offset_) &&
                         (disk_offset < ra_disk_offset_ + ra_valid_bytes_);
        if (!hit) {
            ra_disk_offset_ = disk_offset & ~(static_cast<uint64_t>(kSectorSize) - 1u);
            ra_valid_bytes_ = 0;
            size_t filled = 0;
            while (filled < kReadAheadBytes) {
                const ssize_t n = ::pread64(
                    fd_,
                    ra_buffer_.data() + filled,
                    kReadAheadBytes - filled,
                    static_cast<off64_t>(ra_disk_offset_ + filled)
                );
                if (n < 0) {
                    if (errno == EINTR) continue;
                    LOGE("ReadAhead pread64 failed: %s", std::strerror(errno));
                    return (to_read - remaining) > 0 ? static_cast<int64_t>(to_read - remaining) : -1;
                }
                if (n == 0) break;
                filled += static_cast<size_t>(n);
            }
            ra_valid_bytes_ = filled;
            if (ra_valid_bytes_ == 0 || disk_offset >= ra_disk_offset_ + ra_valid_bytes_) {
                break;
            }
        }

        const size_t cache_off = static_cast<size_t>(disk_offset - ra_disk_offset_);
        const size_t avail = ra_valid_bytes_ - cache_off;
        const size_t chunk = std::min<size_t>(avail, static_cast<size_t>(remaining));
        std::memcpy(out, ra_buffer_.data() + cache_off, chunk);
        out += chunk;
        disk_offset += chunk;
        remaining -= chunk;
    }

    return static_cast<int64_t>(to_read - remaining);
}

}  // namespace t3b
