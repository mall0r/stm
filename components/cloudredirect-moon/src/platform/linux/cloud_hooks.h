#pragma once

#include <cstdint>
#include <cstddef>

namespace CloudHooks
{
    // Save the original function pointers before the transport slots are patched.
    void SetOriginals(void* origSlot5, void* origSlot7, void* origSlot8);

    // Resolve protobuf helper functions from the loaded steamclient.so.
    // Must be called after steamclient is loaded. Returns true on success.
    bool ResolveProtobufHelpers(void* steamclientBase, size_t steamclientSize);

    // Install the GamesPlayed observer (playtime tracking) using the resolved
    // protobuf serializer. Call after ResolveProtobufHelpers succeeds.
    void InstallGamesPlayedObserver(uintptr_t steamclientBase, size_t steamclientSize);

    // Called after all transport hooks are installed and protobuf resolution has run.
    // Eagerly initialize storage, cloud provider, stats store, and background poller.
    void EnsureReady();

    // True only while the installed shortcut transport has its protobuf helpers,
    // loopback listener and an authenticated provider. Not per-app authorization.
    bool NativeShortcutTransportReady() noexcept;

    // Signal hooks to stop and wait for in-flight calls to drain.
    void BeginShutdown();
}
