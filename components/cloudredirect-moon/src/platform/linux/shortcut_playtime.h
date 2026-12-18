#pragma once

#include "app_sync_settings.h"
#include "shortcut_index.h"
#include "vdf.h"

#include <algorithm>
#include <charconv>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace ShortcutPlaytime {

struct Source {
    std::string key;
    uint32_t cloudId = 0;
    uint32_t minutes = 0;
    uint32_t recent = 0;
    uint32_t lastPlayed = 0;
};
using Sources = std::unordered_map<uint32_t, Source>;

// Unlike the public AppID, the native localconfig counter is normally keyed
// by a *signed* int32. Also accept clients writing the unsigned spelling.
inline uint32_t LocalId(std::string_view name) {
    int64_t value = 0;
    const auto end = name.data() + name.size();
    const auto [ptr, error] = std::from_chars(name.data(), end, value);
    if (error != std::errc{} || ptr != end || value < INT32_MIN || value > UINT32_MAX) return 0;
    return static_cast<uint32_t>(value);
}

// Hostnames are not unique (two Steam Decks can both be 'steamdeck') and
// can be renamed. Never publish the machine ID or reuse its digest across
// accounts/shortcuts. Only the counter, not the game's identity, is local.
inline std::string CounterKey(const std::string& machine, uint32_t account, uint32_t app) {
    const auto digest = crypto::HmacSha256(machine, "stm-shortcut-playtime-v1:" +
        std::to_string(account) + ":" + std::to_string(app));
    return crypto::ToHex(digest.data(), digest.size());
}

inline std::string MachineId(const std::string& fallback) {
    std::ifstream file("/etc/machine-id");
    std::string id;
    if (std::getline(file, id) && id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos)
        return id;
    return fallback;
}

// nullopt means the snapshot cannot be validated (e.g. Steam is rewriting
// the index). Only a successfully parsed empty index confirms removal.
inline std::optional<Sources> Read(const std::string& root, uint32_t account) {
    Sources sources;
    const auto config = XdgConfigHome() + "/CloudRedirect/";
    if (access((config + "disable").c_str(), F_OK) == 0) return Sources{};
    const auto settings = AppSyncSettings::Read();
    if (settings.isNull() && access((config + "app-sync.json").c_str(), F_OK) == 0) return std::nullopt;
    const auto& overrides = settings["shortcuts"][std::to_string(account)];
    std::unordered_set<uint32_t> seen, ambiguous;
    if (!ShortcutIndex::Read(root, account, [&](const ShortcutIndex::Entry& entry) {
        const auto cfg = AppSyncSettings::ShortcutIdentityConfig(overrides[std::to_string(entry.app)], entry.app);
        if (!cfg.cloudAppId || entry.app == UINT32_MAX) return;
        // A linked portable save key survives a local rename. Legacy saves
        // retain their numeric slot, but new activity is always name-based.
        const std::string_view name = cfg.cloudName.empty() ? entry.name : std::string_view(cfg.cloudName);
        if (cfg.cloudKey.empty() && !ShortcutIdentity::IsValidDisplayName(name)) return;
        auto key = cfg.cloudKey.empty() ? ShortcutIdentity::NormalizeKey(name) : cfg.cloudKey;
        const uint32_t cloud = ShortcutIdentity::DeriveCloudId(key);
        if (!cloud) return;
        if (!seen.insert(cloud).second) ambiguous.insert(cloud);
        const auto [it, inserted] = sources.emplace(entry.app, Source{std::move(key), cloud, 0, 0, entry.lastPlayed});
        if (!inserted) ambiguous.insert(it->second.cloudId);
    })) return std::nullopt;
    // Like the save editor, never choose a winner between duplicate slots.
    std::erase_if(sources, [&](const auto& item) { return ambiguous.count(item.second.cloudId); });
    if (sources.empty()) return sources;

    const auto path = std::filesystem::path(root) / "userdata" / std::to_string(account) / "config/localconfig.vdf";
    std::ifstream input(path);
    if (!input) return sources;
    const std::string vdf((std::istreambuf_iterator<char>(input)), {});
    Source* current = nullptr;
    for (const auto section : {"apps", "Apps"}) {
        const char* base[] = {"UserLocalConfigStore", "Software", "Valve", "Steam", section};
        if (VdfUtil::ForEachChildInSection(vdf, base, 5, [&](std::string_view name) {
            const auto it = sources.find(LocalId(name));
            current = it == sources.end() ? nullptr : &it->second;
            return true;
        }, [&](const VdfUtil::FieldInfo& field) {
            if (!current) return true;
            uint32_t value = 0;
            const auto end = field.value.data() + field.value.size();
            const auto [ptr, error] = std::from_chars(field.value.data(), end, value);
            if (error != std::errc{} || ptr != end) return true;
            if (field.key == "Playtime") current->minutes = std::max(current->minutes, value);
            if (field.key == "Playtime2wks") current->recent = std::max(current->recent, value);
            if (field.key == "LastPlayed") current->lastPlayed = std::max(current->lastPlayed, value);
            return true;
        })) break;
    }
    return sources;
}

} // namespace ShortcutPlaytime
