#pragma once

#include "json.h"
#include "shortcut_identity.h"
#include "xdg.h"

#include <cmath>
#include <cstdint>
#include <fstream>
#include <string>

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

enum class SteamOverride { Default, Enabled, Disabled };

inline SteamOverride SteamSetting(uint32_t appId) {
    const auto settings = Read();
    const auto& entry = settings["steam"][std::to_string(appId)];
    if (entry.type != Json::Type::Bool) return SteamOverride::Default;
    return entry.boolean() ? SteamOverride::Enabled : SteamOverride::Disabled;
}

inline bool SteamEnabled(uint32_t appId, bool defaultEnabled = true) {
    const auto setting = SteamSetting(appId);
    if (setting == SteamOverride::Enabled) return true;
    if (setting == SteamOverride::Disabled) return false;
    return defaultEnabled;
}

// Owned Steam games (not in SLSsteam's managed namespace, or carrying a real
// native Steam license even if a stplug-in script exists) stay on Steam Cloud
// by default unless explicitly opted in via app-sync.json["steam"][appId]=true.
// Non-owned SLSsteam games default to CloudRedirect unless explicitly disabled.
inline bool ShouldRedirectSteamCloud(uint32_t appId, bool isNamespaceApp, bool hasNativeLicense) {
    if (!appId || (appId & 0x80000000u)) return false;
    return SteamEnabled(appId, isNamespaceApp && !hasNativeLicense);
}

enum class Purpose { Sync, Properties };

struct ShortcutConfig {
    std::string path;
    uint64_t revision = 0;
    uint32_t cloudAppId = 0;
    std::string cloudKey;
    std::string cloudName;
    explicit operator bool() const noexcept { return !path.empty() && cloudAppId != 0; }
};

// The identity of a linked shortcut is independent of save permissions.
inline ShortcutConfig ShortcutIdentityConfig(const Json::Value& entry, uint32_t appId) {
    ShortcutConfig cfg;
    cfg.cloudAppId = appId;

    bool hasExplicitCloudId = false;
    if (entry.has("cloud_id") && !entry["cloud_id"].isNull()) {
        const auto& cid = entry["cloud_id"];
        if (cid.type != Json::Type::Number ||
            !(cid.number() >= static_cast<double>(ShortcutIdentity::kMinCloudId) &&
              cid.number() <= static_cast<double>(ShortcutIdentity::kMaxCloudId)) ||
            std::trunc(cid.number()) != cid.number()) {
            return {};
        }
        cfg.cloudAppId = static_cast<uint32_t>(cid.number());
        hasExplicitCloudId = true;
    }

    if (entry.has("cloud_key") && !entry["cloud_key"].isNull()) {
        const auto& ckey = entry["cloud_key"];
        if (ckey.type != Json::Type::String) return {};
        if (!ckey.str().empty()) {
            if (!hasExplicitCloudId || !ShortcutIdentity::IsValidKey(ckey.str()) ||
                ShortcutIdentity::DeriveCloudId(ckey.str()) != cfg.cloudAppId) {
                return {};
            }
            cfg.cloudKey = ckey.str();
        }
    }

    if (entry.has("cloud_name") && !entry["cloud_name"].isNull()) {
        const auto& cname = entry["cloud_name"];
        if (cname.type != Json::Type::String || !ShortcutIdentity::IsValidDisplayName(cname.str())) {
            return {};
        }
        cfg.cloudName = cname.str();
    }

    return cfg;
}

inline ShortcutConfig ReadShortcutConfig(uint32_t accountId, uint32_t appId,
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
    auto cfg = ShortcutIdentityConfig(entry, appId);
    if (!cfg.cloudAppId) return {};
    cfg.path = path;
    cfg.revision = static_cast<uint64_t>(version.integer());
    return cfg;
}

inline std::string ShortcutSavePath(uint32_t accountId, uint32_t appId, uint64_t* revision = nullptr,
                                    Purpose purpose = Purpose::Sync) {
    const auto cfg = ReadShortcutConfig(accountId, appId, purpose);
    if (!cfg) return {};
    if (revision) *revision = cfg.revision;
    return cfg.path;
}

} // namespace AppSyncSettings
