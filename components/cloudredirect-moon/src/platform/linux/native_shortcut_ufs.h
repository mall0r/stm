#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace NativeShortcutPaths { struct Location; }

namespace NativeShortcutUfs {

inline constexpr uint32_t kUfsSection = 10;
inline constexpr uint64_t kQuota = 1024ULL * 1024 * 1024;
inline constexpr uint32_t kMaxFiles = 10000;

// The calls below operate on Steam-owned KeyValues. They are resolved for the
// exact client build; the core doesn't allocate, copy, or inspect KV fields.
struct Api {
    void* (*allocate)(size_t) = nullptr;
    void (*releaseRaw)(void*, size_t) = nullptr;
    void (*nameNode)(void*, const char*) = nullptr;
    void (*destroy)(void*) = nullptr;
    void* (*find)(void*, const char*, int, void*) = nullptr;
    void (*setString)(void*, const char*) = nullptr;
    void (*setInt)(void*, int32_t) = nullptr;
    void (*setU64)(void*, uint64_t) = nullptr;

    explicit operator bool() const noexcept;
};

// Requires the stock mapped x86-64 steamclient with the matching build ID and
// valid instruction anchors; returns empty without invoking anything in Steam.
Api ResolveApi(uintptr_t steamclientBase) noexcept;

// Build a detached rule for a verified account/shortcut. The caller owns the
// returned node until first publication, after which native borrowers may keep
// it indefinitely; do not destroy a published node.
void* BuildRule(const Api& api, uint32_t account, uint32_t app,
                const NativeShortcutPaths::Location& location) noexcept;

// The native quota helper does not use the borrowed KV lookup. This selects
// only its two ufs fields; all other reads must remain on the stock path.
std::optional<uint64_t> QuotaFor(uint32_t section, std::string_view key) noexcept;

} // namespace NativeShortcutUfs
