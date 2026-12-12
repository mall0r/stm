#include "native_shortcut_paths.h"
#include "app_sync_settings.h"
#include "log.h"
#include "shortcut_save_key.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <filesystem>
#include <map>
#include <mutex>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace NativeShortcutPaths {
namespace {
namespace fs = std::filesystem;
using ShortcutSaveKey::AliasRoot;
using ShortcutSaveKey::DataDirectory;
using ShortcutSaveKey::LinkDirectory;
constexpr int kDirFlags = O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;

struct Fd {
    int value;
    explicit Fd(int fd) : value(fd) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int Release() noexcept { return std::exchange(value, -1); }
};

bool IsWithin(std::string_view path, std::string_view base) {
    while (base.size() > 1 && base.back() == '/') base.remove_suffix(1);
    return path == base || (path.starts_with(base) && (base == "/" || path[base.size()] == '/'));
}

bool Overlaps(const fs::path& target, const fs::path& root, bool descendants = true) {
    if (!root.is_absolute()) return false;
    const auto overlaps = [&](const fs::path& path) {
        return IsWithin(path.native(), target.native()) ||
               (descendants && IsWithin(target.native(), path.native()));
    };
    if (overlaps(root.lexically_normal())) return true;
    std::error_code ec;
    const auto resolved = fs::weakly_canonical(root, ec);
    return !ec && overlaps(resolved);
}

bool OverlapsSteam(const fs::path& target, const fs::path& root) {
    // Keep Steam's metadata out of the alias, but allow dedicated game folders,
    // including saves inside a Proton prefix under steamapps/compatdata.
    if (Overlaps(target, root, false)) return true;
    for (const char* dir : {"config", "userdata", "appcache", "logs", "steamapps/cloud"}) {
        if (Overlaps(target, root / dir)) return true;
    }
    for (const char* dir : {"steamapps", "steamapps/compatdata", "steamapps/common"}) {
        if (Overlaps(target, root / dir, false)) return true;
    }
    return false;
}

bool OutsideProviderPaths(const fs::path& target, const fs::path& configDir) {
    // Folder providers and credential overrides can live outside CloudRedirect.
    Fd config(open((configDir / "config.json").c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (config.value < 0) return errno == ENOENT;
    struct stat st{};
    if (fstat(config.value, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > 1024 * 1024) return false;
    if (st.st_size == 0) return true;
    std::string text(static_cast<size_t>(st.st_size), '\0');
    for (size_t offset = 0; offset < text.size();) {
        const auto n = read(config.value, text.data() + offset, text.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        offset += n;
    }
    const auto settings = Json::Parse(text);
    if (settings.type != Json::Type::Object) return false;
    const auto outside = [&](const Json::Value& entry) {
        const auto& path = entry.str();
        return path.empty() || (path.find('\0') == std::string::npos &&
                                !Overlaps(target, configDir / path));
    };
    if (!outside(settings["sync_folder_path"]) || !outside(settings["token_path"])) return false;
    for (const auto& entry : settings["token_paths"].objVal) {
        if (!outside(entry.second)) return false;
    }
    return true;
}

bool ValidTarget(const fs::path& target, const fs::path& home) {
    const auto& selected = target.native();
    if (!target.is_absolute() || target.parent_path() == target.root_path() ||
        std::any_of(selected.begin(), selected.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        return false;
    std::error_code ec;
    if (fs::canonical(target, ec).native() != selected || ec || !fs::is_directory(target, ec) || ec)
        return false;

    const fs::path flatpak = home / ".var/app/com.valvesoftware.Steam";
    const fs::path configDir = fs::path(XdgConfigHome()) / "CloudRedirect";
    if (IsWithin(home.native(), selected)) return false;
    for (const auto& root : {home / AliasRoot, configDir, home / ".config/CloudRedirect",
                            fs::path(XdgDataHome()) / "CloudRedirect", home / ".local/share/CloudRedirect",
                            fs::path(XdgStateHome()) / "CloudRedirect", home / ".local/state/CloudRedirect",
                            flatpak / ".config/CloudRedirect", flatpak / "config/CloudRedirect",
                            flatpak / ".local/state/CloudRedirect", flatpak / "data/CloudRedirect"}) {
        if (Overlaps(target, root)) return false;
    }
    // These entries may themselves redirect to locations outside the config tree.
    for (const char* entry : {"storage", "shortcut-state", "config.json", "r2_credentials.json",
                              "s3_credentials.json", "tokens_gdrive.json", "tokens_onedrive.json"}) {
        if (Overlaps(target, configDir / entry)) return false;
    }
    for (const auto& steamHome : {home, flatpak}) {
        for (const char* root : {".steam", ".steam/root", ".steam/steam", ".steam/debian-installation",
                                 ".local/share/Steam"}) {
            if (OverlapsSteam(target, steamHome / root)) return false;
        }
    }
    if (OverlapsSteam(target, flatpak / "data/Steam") ||
        OverlapsSteam(target, fs::path(XdgDataHome()) / "Steam")) return false;
    if (const char* root = getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH"); root && fs::path(root).is_absolute()) {
        if (OverlapsSteam(target, root)) return false;
    }
    return OutsideProviderPaths(target, configDir);
}

bool OwnedDir(int fd, bool privateDir = false) {
    struct stat st{};
    return fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == geteuid() &&
           (privateDir ? (st.st_mode & 0777) == 0700 : !(st.st_mode & (S_IWGRP | S_IWOTH)));
}

int OpenPrivateDir(int parent, const char* name, bool create, bool privateDir = true) {
    if (create && mkdirat(parent, name, 0700) != 0 && errno != EEXIST) return -1;
    const int fd = openat(parent, name, kDirFlags);
    if (OwnedDir(fd, privateDir)) return fd;
    if (fd >= 0) close(fd);
    return -1;
}

struct AliasInfo {
    std::string target;
    dev_t device = 0;
    ino_t inode = 0;
    timespec changed{};
    bool absent = false;
};

AliasInfo ReadAlias(int parent, const char* name) {
    Fd link(openat(parent, name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (link.value < 0) return {{}, 0, 0, {}, errno == ENOENT};
    struct stat st{};
    if (fstat(link.value, &st) != 0 || !S_ISLNK(st.st_mode) || st.st_uid != geteuid()) return {};
    char target[PATH_MAX];
    const auto len = readlinkat(link.value, "", target, sizeof(target));
    if (len <= 0 || len >= static_cast<ssize_t>(sizeof(target))) return {};
    return {std::string(target, len), st.st_dev, st.st_ino, st.st_ctim, false};
}

bool ValidLease(int parent, const std::string& name, int fd) {
    struct stat opened{}, current{};
    return fd >= 0 && fstat(fd, &opened) == 0 && S_ISREG(opened.st_mode) &&
           opened.st_uid == geteuid() && opened.st_nlink == 1 && (opened.st_mode & 0777) == 0600 &&
           fstatat(parent, name.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
           current.st_dev == opened.st_dev && current.st_ino == opened.st_ino;
}

constexpr uint64_t kLeaseVersion = 1;

bool ManagedAlias(int lease, const AliasInfo& alias) {
    uint64_t stamp[5];
    return !alias.target.empty() && pread(lease, stamp, sizeof(stamp), 0) == sizeof(stamp) &&
           stamp[0] == kLeaseVersion && stamp[1] == uint64_t(alias.device) && stamp[2] == uint64_t(alias.inode) &&
           stamp[3] == uint64_t(alias.changed.tv_sec) && stamp[4] == uint64_t(alias.changed.tv_nsec);
}

bool RecordAlias(int lease, const AliasInfo& alias) {
    const uint64_t stamp[] = {kLeaseVersion, uint64_t(alias.device), uint64_t(alias.inode),
                              uint64_t(alias.changed.tv_sec), uint64_t(alias.changed.tv_nsec)};
    return !alias.target.empty() && ftruncate(lease, 0) == 0 && pwrite(lease, stamp, sizeof(stamp), 0) == sizeof(stamp);
}

bool ReplaceAlias(int parent, const std::string& name, const std::string& selected, const AliasInfo& original) {
    if (original.absent) return symlinkat(selected.c_str(), parent, name.c_str()) == 0;
    const auto temp = '.' + name + ".new-" + std::to_string(getpid());
    if (symlinkat(selected.c_str(), parent, temp.c_str()) != 0) return false;
    const auto previous = ReadAlias(parent, name.c_str());
    if (!previous.target.empty() && previous.device == original.device && previous.inode == original.inode &&
        previous.changed.tv_sec == original.changed.tv_sec && previous.changed.tv_nsec == original.changed.tv_nsec &&
        renameat(parent, temp.c_str(), parent, name.c_str()) == 0) return true;
    unlinkat(parent, temp.c_str(), 0);
    return false;
}

// Only retire the symlink we can prove the old helper created. An old Steam
// holding the lease must finish before a new rule can use the save directory.
bool RetireLegacy(int home, const std::string& account, const std::string& app) {
    Fd root(OpenPrivateDir(home, AliasRoot, false));
    if (root.value < 0) return true;
    Fd dir(OpenPrivateDir(root.value, account.c_str(), false));
    if (dir.value < 0) return true;
    const auto leaseName = '.' + app + ".lock";
    Fd lease(openat(dir.value, leaseName.c_str(), O_RDWR | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    if (!ValidLease(dir.value, leaseName, lease.value)) return true;
    if (flock(lease.value, LOCK_EX | LOCK_NB) != 0) return false;
    if (!ValidLease(dir.value, leaseName, lease.value)) return false;
    if (!ManagedAlias(lease.value, ReadAlias(dir.value, app.c_str()))) return true;
    if (unlinkat(dir.value, app.c_str(), 0) != 0) return false;
    unlinkat(dir.value, leaseName.c_str(), 0);
    unlinkat(root.value, account.c_str(), AT_REMOVEDIR);
    unlinkat(home, AliasRoot, AT_REMOVEDIR);
    return true;
}

std::string DirectPath(const fs::path& target, const fs::path& root) {
    if (root.empty() || !IsWithin(target.native(), root.native()) || target == root) return {};
    auto path = target.lexically_relative(root).native();
    // Steam interprets macros and pattern delimiters in rules. Use the XDG
    // link, not the selected folder string, when those would be ambiguous.
    if (path.find_first_of("\\\\%{}*?#") != path.npos) return {};
    return path;
}

struct Pin {
    fs::path home, data;
    std::string target;
    Location location;
    int lease = -1;
    bool warned = false;
};

void WarnChanged(Pin& pin, uint32_t account, uint32_t app) {
    if (pin.warned) return;
    pin.warned = true;
    Log::Warn("[Native shortcut cloud] Save folder or alias changed for %u/%u; sync disabled. "
              "Fully exit all Steam clients using this save configuration, then restart.", account, app);
}

} // namespace

Location Resolve(uint32_t account, uint32_t app) {
    static std::mutex mutex;
    // Leases stay open until process exit, even on opt-out or hook teardown:
    // Steam may retain a previously borrowed save rule during either event.
    static auto& pins = *new std::map<std::pair<uint32_t, uint32_t>, Pin>;
    const std::lock_guard lock(mutex);

    const auto selected = AppSyncSettings::ShortcutSavePath(account, app, nullptr, AppSyncSettings::Purpose::Properties);
    if (selected.empty() || selected.size() >= PATH_MAX) return {};
    const fs::path configuredHome(XdgHome());
    if (!configuredHome.is_absolute()) return {};
    std::error_code ec;
    const auto home = fs::canonical(configuredHome, ec);
    if (ec || home == home.root_path() || !ValidTarget(selected, home)) return {};
    Fd homeDir(open(home.c_str(), kDirFlags));
    if (!OwnedDir(homeDir.value)) return {};

    // Use Steam's XDG root, including the environment supplied inside Flatpak.
    const auto* xdg = getenv("XDG_DATA_HOME");
    const auto configuredData = xdg && xdg[0] == '/' ? fs::path(xdg) : configuredHome / ".local/share";
    const auto data = fs::weakly_canonical(configuredData, ec);
    if (ec || data.empty() || data == data.root_path() || Overlaps(selected, data / DataDirectory)) return {};

    const auto key = std::make_pair(account, app);
    auto pin = pins.find(key);
    const bool pinned = pin != pins.end();
    if (pinned && (pin->second.home != home || pin->second.data != data || pin->second.target != selected)) {
        WarnChanged(pin->second, account, app);
        return {};
    }
    if (!pinned && pins.size() >= 4096) return {};

    const auto accountName = std::to_string(account);
    const auto appName = std::to_string(app);
    if (!pinned) {
        Location direct{ShortcutSaveKey::NativeRoot, DirectPath(selected, home)};
        if (!direct) direct = {ShortcutSaveKey::DataRoot, DirectPath(selected, data)};
        if (direct) {
            if (!RetireLegacy(homeDir.value, accountName, appName)) return {};
            pins.try_emplace(key, Pin{home, data, selected, direct});
            return direct;
        }
    } else if (pin->second.lease < 0) {
        return pin->second.location;
    }

    if (!pinned) {
        fs::create_directories(data, ec);
        if (ec) return {};
    }
    Fd dataDir(open(data.c_str(), kDirFlags));
    if (!OwnedDir(dataDir.value)) return {};
    Fd appDir(OpenPrivateDir(dataDir.value, DataDirectory, !pinned, false));
    if (appDir.value < 0) return {};
    Fd aliases(OpenPrivateDir(appDir.value, LinkDirectory, !pinned));
    if (aliases.value < 0) return {};
    Fd accountDir(OpenPrivateDir(aliases.value, accountName.c_str(), !pinned));
    if (accountDir.value < 0) return {};
    const auto leaseName = '.' + appName + ".lock";
    Location location{ShortcutSaveKey::DataRoot,
        std::string(DataDirectory) + '/' + LinkDirectory + '/' + accountName + '/' + appName};
    if (pinned) {
        if (ValidLease(accountDir.value, leaseName, pin->second.lease) &&
            ReadAlias(accountDir.value, appName.c_str()).target == selected &&
            fs::canonical(configuredData / location.path, ec).native() == selected && !ec) return location;
        WarnChanged(pin->second, account, app);
        return {};
    }

    Fd lease(openat(accountDir.value, leaseName.c_str(),
                    O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600));
    if (!ValidLease(accountDir.value, leaseName, lease.value) || flock(lease.value, LOCK_SH | LOCK_NB) != 0)
        return {};
    // Do not publish a new mapping while an older client is still using the
    // old HOME link. The XDG link is verified before being returned to Steam.
    if (!RetireLegacy(homeDir.value, accountName, appName)) return {};
    auto existing = ReadAlias(accountDir.value, appName.c_str());
    if (existing.target != selected) {
        // Only retarget at the first lookup in this process and only once no
        // process still holds a shared lease for the old alias.
        if (flock(lease.value, LOCK_EX | LOCK_NB) != 0 || !ValidLease(accountDir.value, leaseName, lease.value))
            return {};
        existing = ReadAlias(accountDir.value, appName.c_str());
        if (existing.target != selected) {
            if (!existing.absent && !ManagedAlias(lease.value, existing)) {
                if (!existing.target.empty()) {
                    auto& blocked = pins.try_emplace(key, Pin{home, data, existing.target, {}}).first->second;
                    WarnChanged(blocked, account, app);
                }
                return {};
            }
            if (!ReplaceAlias(accountDir.value, appName, selected, existing)) return {};
            existing = ReadAlias(accountDir.value, appName.c_str());
            if (existing.target != selected || !RecordAlias(lease.value, existing)) return {};
        }
        // flock conversion isn't atomic. Recheck the alias after reacquiring
        // the shared lease in case another process won between the two modes.
        if (flock(lease.value, LOCK_SH | LOCK_NB) != 0) return {};
    }
    if (!ValidLease(accountDir.value, leaseName, lease.value) ||
        ReadAlias(accountDir.value, appName.c_str()).target != selected ||
        fs::canonical(configuredData / location.path, ec).native() != selected || ec) return {};
    auto& stored = pins.try_emplace(key, Pin{home, data, selected, location}).first->second;
    stored.lease = lease.Release();
    return location;
}

} // namespace NativeShortcutPaths
