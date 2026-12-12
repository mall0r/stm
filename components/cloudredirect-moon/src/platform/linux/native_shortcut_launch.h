#pragma once

#include <cstdint>

namespace NativeShortcutLaunch {

// Linux x86-64, one supported SteamUI build. The caller must keep the relocated
// UI image and this code loaded until native callers are quiescent after Stop().
// eligible must confirm real shortcut membership and current redirect readiness;
// it runs on the Play thread and must not reenter Steam or this hook's lifecycle.
// Publish readiness only after Install returns true. Once pointer patching has
// been attempted, this hook cannot be reinstalled in the same process.
// The details callback additionally requires an actual published native rule.
bool Install(uintptr_t verifiedUiBase, bool (*eligible)(uint32_t) noexcept,
             bool (*details)(uint32_t) noexcept = nullptr) noexcept;

// Permanently revoke the exception, wait out any eligibility check, and restore
// the slots still owned by this hook when possible. A cached wrapper always
// delegates to the original after revocation, so Stop alone is not an unload barrier.
void Stop() noexcept;

} // namespace NativeShortcutLaunch
