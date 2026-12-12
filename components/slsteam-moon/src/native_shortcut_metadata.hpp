#pragma once

#include <cstdint>

struct link_map;

namespace NativeShortcutMetadata {

using BorrowUfs = const void* (*)(uint32_t app) noexcept;
using ReadQuota = bool (*)(uint32_t app, uint32_t section, const char* key, uint64_t* value) noexcept;

// Loader-only operation: invoke from la_objopen on the first base-namespace
// mapping, before relocation, initializers, or returning the handle to Steam.
bool ObserveFirstClientMapping(const link_map& image) noexcept;
void ObserveClientClose(const link_map& image) noexcept;

// Versioned CloudRedirect handoff. Passing two null callbacks disables it.
// A consumer must pin its code and both Steam images for as long as Steam can
// retain a callback or a detached UFS tree. This ABI conveys no account proof.
extern "C" bool slsteam_shortcut_metadata_v1(uintptr_t steamclientBase,
                                              BorrowUfs borrow, ReadQuota quota) noexcept;

} // namespace NativeShortcutMetadata
