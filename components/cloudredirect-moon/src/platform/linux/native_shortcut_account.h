#pragma once

#include <cstdint>

namespace NativeShortcutAccount {

// Install only after matching the mapped SteamRT64 build and pinning both
// modules. Install and Stop are serialized by the Cloud publication lock.
bool Install(uintptr_t verifiedBase, void (*prepare)(uint32_t) noexcept = nullptr) noexcept;
void Stop() noexcept;
const char* State() noexcept;

// A successful read is specific to a continuous authenticated session. A
// reconnect with the same account must not complete an earlier transfer.
struct Session {
    uint64_t token = 0;
    uint32_t Account() const noexcept { return static_cast<uint32_t>(token); }
};

// Called inline on the Steam engine dispatcher. Other threads request a sample
// from the owner; they never follow Steam pointers themselves.
// prepareApp is a coalescing hint to construct a missing rule on the owner;
// callers still check that their specific rule was actually published.
Session Read(uintptr_t base, uint32_t prepareApp = 0) noexcept;
bool Current(uintptr_t base, Session session) noexcept;

// Nonblocking cross-check for GamesPlayed, which cannot wait for an engine
// frame. Never use a previous observation for UI access or a transfer grant.
uint32_t ObservedAccount() noexcept;

// Only the engine owner can service pending account reads during a native
// shortcut wait. Cold rule construction remains queued for a normal frame.
using WaitPump = void (*)() noexcept;
WaitPump GetOwnerWaitPump() noexcept;

} // namespace NativeShortcutAccount
