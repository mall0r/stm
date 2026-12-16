#pragma once

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>

namespace ShortcutSaveKey {

// Stable internal key prefix, not a path passed to Steam or created in HOME.
inline constexpr char AliasRoot[] = ".stm-shortcut-cloud";
inline constexpr char NativeRoot[] = "LinuxHome";
inline constexpr char NativeToken[] = "%LinuxHome%";
inline constexpr char DataRoot[] = "LinuxXdgDataHome";
inline constexpr char DataToken[] = "%LinuxXdgDataHome%";
inline constexpr char DataDirectory[] = "CloudRedirect";
inline constexpr char LinkDirectory[] = "shortcut-saves";

inline constexpr bool IsShortcut(uint32_t app) noexcept {
    return (app & 0x80000000u) != 0;
}

// Provider keys are relative to the provider root: account/app/filename.
inline bool IsShortcutPath(std::string_view path) noexcept {
    const auto first = path.find('/');
    if (first == path.npos) return false;
    path.remove_prefix(first + 1);
    const auto slash = path.find('/');
    if (slash == path.npos) return false;
    uint32_t app = 0;
    const auto end = path.data() + slash;
    const auto [ptr, ec] = std::from_chars(path.data(), end, app);
    return ec == std::errc{} && ptr == end && IsShortcut(app);
}

inline std::string Alias(uint32_t account, uint32_t app) {
    return std::string(AliasRoot) + '/' + std::to_string(account) + '/' + std::to_string(app);
}

inline bool TakeSlot(uint32_t account, uint32_t app, std::string_view& name) noexcept {
    const auto takeId = [&name](uint32_t expected) {
        const auto slash = name.find('/');
        if (slash == name.npos || slash == 0 || name.front() == '0') return false;
        uint32_t value = 0;
        const auto end = name.data() + slash;
        const auto [ptr, ec] = std::from_chars(name.data(), end, value);
        if (ptr != end || ec != std::errc{} || value != expected) return false;
        name.remove_prefix(slash + 1);
        return true;
    };
    return account && IsShortcut(app) && app != UINT32_MAX && takeId(account) && takeId(app);
}

inline std::string_view ValidRelative(std::string_view name) noexcept {
    const auto relative = name;
    // This top-level name is reserved for older copies in the blob tree.
    if (name.substr(0, name.find('/')) == AliasRoot) return {};
    while (!name.empty()) {
        const auto slash = name.find('/');
        const auto component = name.substr(0, slash);
        if (component.empty() || component == "." || component.find("..") != component.npos) return {};
        for (const unsigned char c : component) {
            // Reject separators, HTTP delimiters, and names subject to double decoding.
            if (c < 32 || c == 127 || c == '\\' || c == '?' || c == '#' || c == '%') return {};
        }
        if (slash == name.npos) return relative;
        name.remove_prefix(slash + 1);
    }
    return {};
}

// This is the decoded root-relative name, not a URL or a name with a root token.
inline std::string_view Relative(uint32_t account, uint32_t app, std::string_view name) noexcept {
    if (!name.starts_with(AliasRoot) || name.size() <= sizeof(AliasRoot) ||
        name[sizeof(AliasRoot) - 1] != '/') return {};
    name.remove_prefix(sizeof(AliasRoot));
    return TakeSlot(account, app, name) ? ValidRelative(name) : std::string_view{};
}

inline bool IsBlobPath(uint32_t account, uint32_t app, std::string_view path) noexcept {
    if (!TakeSlot(account, app, path) || !path.starts_with("blobs/")) return false;
    path.remove_prefix(6);
    const auto slash = path.rfind('/');
    if (slash == path.npos || path.size() - slash != 41 ||
        path.find_first_not_of("0123456789abcdef", slash + 1) != path.npos) return false;
    const auto name = path.substr(0, slash);
    return !ValidRelative(name).empty() || !Relative(account, app, name).empty();
}

inline bool Contains(uint32_t account, uint32_t app, std::string_view name) noexcept {
    return !Relative(account, app, name).empty();
}

// The root token and directory of the one rule published in this Steam process.
struct SteamPath {
    std::string_view token;
    std::string_view directory;
    explicit operator bool() const noexcept {
        return (token == NativeToken || token == DataToken) && !directory.empty();
    }
};

inline std::string FromSteam(uint32_t account, uint32_t app, SteamPath path, std::string_view name) {
    if (!path || !account || !IsShortcut(app)) return {};
    if (name.starts_with('%')) {
        if (!name.starts_with(path.token)) return {};
        name.remove_prefix(path.token.size());
    }
    if (!name.starts_with(path.directory) || name.size() <= path.directory.size() ||
        name[path.directory.size()] != '/') return {};
    auto key = Alias(account, app);
    key.append(name.substr(path.directory.size()));
    return Contains(account, app, key) ? key : std::string{};
}

} // namespace ShortcutSaveKey
