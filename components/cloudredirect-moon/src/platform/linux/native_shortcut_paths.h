#pragma once

#include <cstdint>
#include <string>
#include "shortcut_save_key.h"

namespace NativeShortcutPaths {

struct Location {
    std::string root;
    std::string path;
    explicit operator bool() const noexcept { return !path.empty(); }
    ShortcutSaveKey::SteamPath WirePath() const noexcept {
        using namespace ShortcutSaveKey;
        return {root == DataRoot ? DataToken : root == NativeRoot ? NativeToken : "", path};
    }
};

// Returns the physical Steam root and relative path, independently from the
// stable Cloud key. External paths use a private XDG link with a process lease.
Location Resolve(uint32_t account, uint32_t app);

} // namespace NativeShortcutPaths
