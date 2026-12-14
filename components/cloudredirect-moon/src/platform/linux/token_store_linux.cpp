// Token storage for Linux: atomic private (0600) file at the configured path.
//
// Lumen, 32-bit Steam, and 64-bit Steam inside pressure-vessel all read and
// write the 0600 token/credential file directly on disk (and sign_out removes
// that file). Using the exact configured file path as the single source of
// truth prevents stale host Secret Service entries from shadowing freshly
// authorized tokens or leaking credentials across isolated sandboxes/cloud roots.

#include "cloud_provider_base.h"
#include "log.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

static std::string ReadTokenFile(const std::string& path, std::string& outError) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        outError = std::string("stat failed: ") + strerror(errno);
        return {};
    }
    if (!S_ISREG(st.st_mode)) {
        outError = "path is not a regular file";
        return {};
    }
    if (access(path.c_str(), R_OK) != 0) {
        outError = "permission denied (cannot read)";
        return {};
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        outError = "failed to open file";
        return {};
    }
    std::string raw((std::istreambuf_iterator<char>(f)), {});
    f.close();
    if (raw.empty()) {
        outError = "file is empty";
        return {};
    }
    outError.clear();
    return raw;
}

static bool WriteTokenFile(const std::string& path, const std::string& json) {
    auto parent = std::filesystem::path(path).parent_path();
    std::error_code ec;
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }

    std::string tempPath = path + ".tmp";
    int fd = open(tempPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;

    size_t written = 0;
    while (written < json.size()) {
        ssize_t n = write(fd, json.data() + written, json.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            unlink(tempPath.c_str());
            return false;
        }
        written += static_cast<size_t>(n);
    }
    if (::close(fd) != 0) {
        unlink(tempPath.c_str());
        return false;
    }

    if (rename(tempPath.c_str(), path.c_str()) != 0) {
        unlink(tempPath.c_str());
        return false;
    }
    return true;
}

class LinuxTokenStore : public ITokenStore {
public:
    std::string Read(const std::string& path) override {
        std::string error;
        auto content = ReadTokenFile(path, error);
        if (content.empty() && !error.empty()) {
            LOG("[TokenStorage] Cannot read %s: %s", path.c_str(), error.c_str());
        }
        return content;
    }

    bool Write(const std::string& path, const std::string& json) override {
        return WriteTokenFile(path, json);
    }

    bool IsEncryptionAvailable() const override {
        return false;
    }
};

std::unique_ptr<ITokenStore> CreateTokenStore() {
    return std::make_unique<LinuxTokenStore>();
}
