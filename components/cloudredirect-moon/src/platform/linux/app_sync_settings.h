#pragma once

#include "json.h"
#include "xdg.h"

#include <cstdint>
#include <fstream>

namespace AppSyncSettings {

// Lumen atomically replaces this sidecar. Read it at sync entry points so
// changing an individual game doesn't require restarting Steam.
inline Json::Value Read() {
    std::ifstream in(XdgConfigHome() + "/CloudRedirect/app-sync.json", std::ios::binary);
    if (!in) return {};
    constexpr size_t limit = 1024 * 1024;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(limit)) return {};
    std::string text(static_cast<size_t>(size), '\0');
    in.seekg(0);
    if (!in.read(text.data(), text.size())) return {};
    Json::Value settings;
    return Json::ParseStrict(text, settings) ? std::move(settings) : Json::Value{};
}

inline bool SteamEnabled(uint32_t appId) {
    const auto settings = Read();
    const auto& entry = settings["steam"][std::to_string(appId)];
    return entry.type != Json::Type::Bool || entry.boolean();
}

enum class Purpose { Sync, Properties };

inline std::string ShortcutSavePath(uint32_t accountId, uint32_t appId, uint64_t* revision = nullptr,
                                    Purpose purpose = Purpose::Sync) {
    if (!accountId || !(appId & 0x80000000u) ||
        access((XdgConfigHome() + "/CloudRedirect/disable").c_str(), F_OK) == 0) return {};
    const auto settings = Read();
    const auto& entry = settings["shortcuts"][std::to_string(accountId)][std::to_string(appId)];
    // Steam can forget the shortcut's own opt-out on AC Exit. Keep its
    // Properties page available, but never issue a transfer grant in that case.
    if (purpose == Purpose::Sync && entry["steam_disabled"].boolean()) return {};
    const auto& path = entry["path"].str();
    if (!entry["enabled"].boolean() || path.empty() || path.front() != '/' ||
        path.find('\0') != std::string::npos) return {};
    const auto& version = entry["revision"];
    if (!version.isNull() && (version.type != Json::Type::Number || !(version.number() >= 0 &&
        version.number() <= UINT32_MAX) || version.integer() != version.number())) return {};
    if (revision) *revision = static_cast<uint64_t>(version.integer());
    return path;
}

} // namespace AppSyncSettings
