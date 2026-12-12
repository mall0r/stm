#pragma once

#include <cstdint>
#include <string>
#include "shortcut_save_key.h"

namespace ShortcutAccess {

struct Grant {
    uint64_t token = 0;
    uint32_t account = 0;
    uint32_t app = 0;
    uint64_t revision = 0;
    bool operator==(const Grant&) const = default;
};

using Validator = bool (*)(const Grant&) noexcept;

struct Context {
    Grant grant;
    Validator check = nullptr;
};

inline std::string VersionQuery(const Grant& grant) {
    return "&session=" + std::to_string(grant.token >> 32) + "&revision=" + std::to_string(grant.revision);
}

// Issued by the transport after resolving the authenticated Steam user. Do not
// implicitly inherit a grant in a worker or in a nested RPC for another game.
class Scope {
    inline static thread_local const Scope* current_ = nullptr;
    const Scope* previous_;
    Grant grant_;
    Validator check_;
    ShortcutSaveKey::SteamPath path_;
    friend Grant Capture(uint32_t, uint32_t) noexcept;
    friend ShortcutSaveKey::SteamPath GetSteamPath(uint32_t, uint32_t) noexcept;
    friend bool Valid(const Grant&) noexcept;
    friend Context CaptureContext(uint32_t, uint32_t) noexcept;
public:
    Scope(Grant grant, Validator check, ShortcutSaveKey::SteamPath path = {}) noexcept
        : previous_(current_), grant_(grant), check_(check), path_(path) { current_ = this; }
    ~Scope() { current_ = previous_; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

inline Grant Capture(uint32_t account, uint32_t app) noexcept {
    const auto* scope = Scope::current_;
    return scope && scope->grant_.account == account && scope->grant_.app == app ? scope->grant_ : Grant{};
}

inline ShortcutSaveKey::SteamPath GetSteamPath(uint32_t account, uint32_t app) noexcept {
    return Capture(account, app).token ? Scope::current_->path_ : ShortcutSaveKey::SteamPath{};
}

inline bool Valid(const Grant& grant) noexcept {
    const auto* scope = Scope::current_;
    return grant.token && scope && scope->grant_ == grant && scope->check_ && scope->check_(grant);
}

// A worker must restore this exact context and run its validator again.
inline Context CaptureContext(uint32_t account, uint32_t app) noexcept {
    const auto grant = Capture(account, app);
    if (!Valid(grant)) return {};
    return {grant, Scope::current_->check_};
}

} // namespace ShortcutAccess
