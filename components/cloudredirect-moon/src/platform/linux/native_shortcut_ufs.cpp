#include "native_shortcut_ufs.h"
#include "native_shortcut_paths.h"
#include "shortcut_save_key.h"

namespace NativeShortcutUfs {

Api::operator bool() const noexcept {
    return allocate && releaseRaw && nameNode && destroy && find && setString && setInt && setU64;
}

void* BuildRule(const Api& api, uint32_t account, uint32_t app,
                const NativeShortcutPaths::Location& location) noexcept {
    if (!api || !account || !ShortcutSaveKey::IsShortcut(app) || !location ||
        (location.root != ShortcutSaveKey::NativeRoot && location.root != ShortcutSaveKey::DataRoot)) return nullptr;
    constexpr size_t kNodeSize = 0x20;
    void* root = nullptr;
    bool named = false;
    try {
        root = api.allocate(kNodeSize);
        if (!root) return nullptr;
        api.nameNode(root, "ufs");
        named = true;
        const auto make = [&](void* parent, const char* key) -> void* {
            return parent ? api.find(parent, key, 1, nullptr) : nullptr;
        };
        // Construct the tree privately. A quota without a matching save rule
        // can make the client start syncing before it knows the intended path.
        auto* quota = make(root, "quota");
        auto* maxFiles = make(root, "maxnumfiles");
        auto* entry = make(make(root, "savefiles"), "0");
        auto* entryRoot = make(entry, "root");
        auto* entryPath = make(entry, "path");
        auto* pattern = make(entry, "pattern");
        auto* recursive = make(entry, "recursive");
        auto* platform = make(make(entry, "platforms"), "1");
        // This Steam build does not apply root overrides from a shortcut's
        // detached tree. Supply the actual location in the save rule itself.
        if (quota && maxFiles && entryRoot && entryPath && pattern && recursive && platform) {
            api.setU64(quota, kQuota);
            api.setInt(maxFiles, kMaxFiles);
            api.setString(entryRoot, location.root.c_str());
            api.setString(entryPath, location.path.c_str());
            api.setString(pattern, "*");
            api.setInt(recursive, 1);
            api.setString(platform, "Linux");

            return root;
        }
    } catch (...) {
        // Fall through to release an unpublished native allocation.
    }
    if (named) api.destroy(root);
    else if (root) api.releaseRaw(root, kNodeSize);
    return nullptr;
}

std::optional<uint64_t> QuotaFor(uint32_t section, std::string_view key) noexcept {
    if (section == kUfsSection) {
        if (key == "quota") return kQuota;
        if (key == "maxnumfiles") return kMaxFiles;
    }
    return std::nullopt;
}

} // namespace NativeShortcutUfs
