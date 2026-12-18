#pragma once

#include "shortcut_access.h"
#include <cstdint>
#include <string_view>

namespace NativeShortcutCloud {

// True only when the native Steam hooks are installed and this account and
// shortcut can use the current provider. This never consults loginusers.vdf
// for proof of a live Steam session.
ShortcutAccess::Grant Authorize(uint32_t account, uint32_t app) noexcept;
bool StillAuthorized(const ShortcutAccess::Grant& grant) noexcept;
// Unlike a transfer grant, allows a user to re-enable Steam Cloud in Properties.
bool CanShowProperties(uint32_t account, uint32_t app) noexcept;
// Activity needs a live login, not a save path or a transfer grant.
bool HasLiveAccount(uint32_t account) noexcept;

// Probe the SLSsteam bridge after the transport comes up and the live
// account is known. Returns true once the native integration is published,
// not an authorization for a particular account or shortcut.
bool TryActivate() noexcept;

// Revocation does not invalidate trees already borrowed by Steam.
void Stop() noexcept;
bool HasPublishedRules() noexcept;

// Checks both images and installs the engine-frame observer. Only a live
// matching account can then bind the metadata and scoped Play callbacks.
bool PublishHooks(uintptr_t steamclientBase, uintptr_t steamuiBase) noexcept;

// Only call from the native client metadata path. Returning nullptr/false
// means to use the stock value. A returned tree is borrowed (never owned).
void* BorrowUfs(uint32_t app) noexcept;
bool ReadQuota(uint32_t app, uint32_t section, std::string_view key, uint64_t& value) noexcept;

} // namespace NativeShortcutCloud
