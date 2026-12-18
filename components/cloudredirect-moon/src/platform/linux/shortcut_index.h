#pragma once

#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// A high-bit ID isn't sufficient to prove membership. Both saves and playtime
// must see a complete binary shortcuts.vdf, with fields directly inside entries.
namespace ShortcutIndex {

struct Entry {
    uint32_t app = 0;
    std::string_view name;
    uint32_t lastPlayed = 0;
};

template<class Visitor>
class Reader {
    std::string_view bytes_;
    Visitor& visit_;

    bool Take(size_t length) {
        if (length > bytes_.size()) return false;
        bytes_.remove_prefix(length);
        return true;
    }
    bool String(std::string_view& result) {
        const auto end = bytes_.find('\0');
        if (end == bytes_.npos) return false;
        result = bytes_.substr(0, end);
        return Take(end + 1);
    }
    enum Level { Top, Shortcuts, Item, Other };
    bool Object(Level level, unsigned depth) {
        if (depth > 16) return false;
        Entry entry;
        while (!bytes_.empty()) {
            const unsigned char type = bytes_.front();
            Take(1);
            if (type == 8) {
                if (level == Item && (entry.app & 0x80000000u)) visit_(entry);
                return true;
            }
            std::string_view key;
            if (!String(key)) return false;
            switch (type) {
            case 0: {
                const auto child = level == Top && key == "shortcuts" ? Shortcuts :
                                   level == Shortcuts ? Item : Other;
                if (!Object(child, depth + 1)) return false;
                break;
            }
            case 1: {
                std::string_view value;
                if (!String(value)) return false;
                if (level == Item && (key == "AppName" || key == "appname")) entry.name = value;
                break;
            }
            case 2:
                if (bytes_.size() < 4) return false;
                if (level == Item && (key == "appid" || key == "LastPlayTime" || key == "lastplaytime")) {
                    uint32_t value = 0;
                    for (unsigned i = 0; i < 4; ++i)
                        value |= uint32_t(static_cast<unsigned char>(bytes_[i])) << (8 * i);
                    if (key == "appid") entry.app = value;
                    else entry.lastPlayed = value;
                }
                Take(4);
                break;
            case 3: case 4: case 6:
                if (!Take(4)) return false;
                break;
            case 7: case 10:
                if (!Take(8)) return false;
                break;
            default:
                return false;
            }
        }
        return false;
    }
public:
    Reader(std::string_view bytes, Visitor& visit) : bytes_(bytes), visit_(visit) {}
    bool Parse() { return Object(Top, 0) && bytes_.empty(); }
};

// Discard all results on failure, even entries seen before a truncated tail.
template<class Visitor>
bool Read(const std::string& root, uint32_t account, Visitor visit) {
    if (root.empty() || !account) return false;
    const auto path = std::filesystem::path(root) / "userdata" / std::to_string(account) / "config/shortcuts.vdf";
    struct File {
        int fd;
        ~File() { if (fd >= 0) close(fd); }
    } file{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    struct stat st{};
    if (file.fd < 0 || fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_size <= 0 || st.st_size > 8 * 1024 * 1024) return false;
    std::vector<char> data(st.st_size);
    for (size_t offset = 0; offset < data.size();) {
        const auto n = read(file.fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        offset += n;
    }
    char extra;
    return read(file.fd, &extra, 1) == 0 && Reader<Visitor>({data.data(), data.size()}, visit).Parse();
}

} // namespace ShortcutIndex
