// SPDX-License-Identifier: AGPL-3.0-only
//
// ReconcilePin — manifest-pin reconciliation, update-lock enforcement, and
// boot-race guard for added apps.
//
// Hooks CDepotDownloadMgr::EvaluateConfigChanges and CSteamApp::SetStateFlags
// (located from EvaluateConfigChanges' prologue) and cooperates with the
// CUserAppManager::BuildDepotDependency detour in hooks.cpp:
//
//   * EvaluateConfigChanges(CSteamApp* app, CUser* user, uint32_t userConfigChanged)
//     diffs `app->m_InstalledDepots` (ACTIVE/installed, at app + g_ctxDepotVecOff,
//     read-only) against the appinfo-derived TARGET and SHARED CUtlVectors
//     populated by CUserAppManager::BuildDepotDependency.
//
//   * Target & shared depot patching: during EvaluateConfigChanges, both
//     depots and sharedDepots have managed size-zero placeholders removed and
//     configured ManifestPins applied (always rewriting the gid even if the
//     archived .manifest size is not cached locally). Patching rides the
//     64-bit CUserAppManager::BuildDepotDependency detour so it never fails
//     under ±2 GiB rel32 ASLR distance, with the legacy call-site redirect
//     kept only as a fallback when that detour is unavailable.
//
//   * Update-lock & AutoUpdateApps enforcement: locked added apps whose
//     installed depots already match their configured pins (and unpinned added
//     apps when AutoUpdateApps is disabled) skip non-user-initiated
//     EvaluateConfigChanges passes and have spurious UpdateRequired /
//     UpdateOptional flags stripped in CSteamApp::SetStateFlags (blocking
//     shared-dependency propagation such as 228980). User-initiated config
//     changes (Proton/language/DLC) and repair flags (FilesMissing /
//     FilesCorrupt) are never suppressed.
//
//   * Spurious boot/empty-target diff guard: suppresses UpdateRequired for
//     fully installed added apps when BuildDepotDependency transiently returns
//     0 depots (pre-package-0 / pre-appinfo) or a completely disjoint depot set
//     during the boot-time Steam Play / Proton initialization window after
//     package-0 license reconciliation.
//
//   * Stale UpdateRequired self-heal: if EvaluateConfigChanges finishes with
//     installed == target and never requested an update, any stale
//     UpdateRequired / UpdateOptional flag left on a healthy added app is
//     cleared.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace ReconcilePin
{
	// Resolve EvaluateConfigChanges + SetStateFlags and install detours.
	// Returns false when EvaluateConfigChanges fails to resolve or hook.
	bool setup();

	// Tear the detours back down (called from Hooks::remove).
	void remove();

	// Called from hkUserAppManager_BuildDepotDependency right after
	// Apps::buildDepotDependency(). Only acts when invoked inside an active
	// EvaluateConfigChanges pass on the current thread.
	void onBuildDepotDependency(std::uint32_t appId,
	                            void* depotsVec,
	                            void* sharedDepotsVec) noexcept;

	// Called by PackagePatch when package-0 license reconciliation fires at
	// boot, arming the transient compat-cache mismatch guard window.
	void notePackage0LicenseReconcile() noexcept;

	namespace detail
	{
		// EAppState bit values (mirrors sdk/IClientAppManager.hpp so standalone
		// unit tests can include this header without pulling in SDK headers).
		inline constexpr std::uint32_t kStateUninstalled    = 0x0001u;
		inline constexpr std::uint32_t kStateUpdateRequired = 0x0002u;
		inline constexpr std::uint32_t kStateFullyInstalled = 0x0004u;
		inline constexpr std::uint32_t kStateUpdateQueued   = 0x0008u;
		inline constexpr std::uint32_t kStateUpdateOptional = 0x0010u;
		inline constexpr std::uint32_t kStateFilesMissing   = 0x0020u;
		inline constexpr std::uint32_t kStateFilesCorrupt   = 0x0080u;
		inline constexpr std::uint32_t kStateUpdateRunning  = 0x0100u;
		inline constexpr std::uint32_t kStateUpdatePaused   = 0x0200u;
		inline constexpr std::uint32_t kStateUpdateStarted  = 0x0400u;
		inline constexpr std::uint32_t kStateUninstalling   = 0x0800u;

		inline constexpr std::uint32_t kStateUpdateFlags =
			kStateUpdateRequired | kStateUpdateOptional;
		inline constexpr std::uint32_t kStateBrokenFlags =
			kStateUninstalled | kStateFilesMissing | kStateFilesCorrupt | kStateUninstalling;
		inline constexpr std::uint32_t kStateRepairFlags =
			kStateFilesMissing | kStateFilesCorrupt;
		inline constexpr std::uint32_t kStateActiveUpdateFlags =
			kStateUpdateQueued | kStateUpdateRunning | kStateUpdatePaused | kStateUpdateStarted;

		struct InstalledDepot
		{
			std::uint32_t depotId = 0;
			std::uint64_t manifestGid = 0;
			std::uint64_t size = 0;
		};

		// RE'd offset of the target-vector builder `call rel32`, relative to the
		// EvaluateConfigChanges entry (x86-64 betas 1792711043 and 1793235415
		// and the 2026-10-21 stable client; i386 cfe99f0c had +0x183).
		inline constexpr std::size_t kBuilderCallOff = 0x19e;
		// How far to look on either side of kBuilderCallOff when the function
		// body was recompiled and the call moved.
		inline constexpr std::size_t kBuilderCallWindow = 0x40;

		// Locate the `call rel32` (opcode 0xE8) to the target-vector builder.
		//
		// The exact offset drifts when Steam recompiles EvaluateConfigChanges
		// (the byte at kBuilderCallOff may not be the call), so instead of
		// giving up on any drift this searches around it.
		// `code`/`len` is the readable function prologue, `codeAddr` its runtime
		// base (to decode the near-call target), and `targetOk(addr)` accepts
		// a decoded absolute target.
		//
		// Returns the offset of the call, -1 when no call qualifies, or -2 when
		// more than one does. Either failure keeps the target-local fix off:
		// a guessed-address hook could corrupt the reconcile.
		template <typename TargetOk>
		inline long findBuilderCallRel32(
			const std::uint8_t* code, std::size_t len, std::uintptr_t codeAddr,
			std::size_t expectedOff, std::size_t window, TargetOk targetOk)
		{
			// On x86-64 the builder's eight arguments travel in registers and
			// two stack slots the caller pops later, so no cleanup right after
			// the call marks it; the decoded target alone decides.
			const auto callTargetOk = [&](std::size_t off) -> bool
			{
				if (off + 5 > len) return false;
				if (code[off] != 0xE8) return false;
				std::int32_t rel = 0;
				std::memcpy(&rel, code + off + 1, sizeof(rel));
				const std::uintptr_t target = codeAddr + off + 5 +
					static_cast<std::uintptr_t>(static_cast<std::intptr_t>(rel));
				return targetOk(target);
			};

			// Fast path: the RE'd offset still holds (unambiguous by design).
			if (callTargetOk(expectedOff)) return static_cast<long>(expectedOff);

			// Drift: accept a nearby call ONLY if it is the unique valid one in
			// the window. Two candidates are ambiguous and a wrong hook is worse
			// than none, so give up safely.
			long found = -1;
			const std::size_t lo = expectedOff > window ? expectedOff - window : 0;
			const std::size_t hi = expectedOff + window;
			for (std::size_t off = lo; off <= hi; ++off)
			{
				if (off == expectedOff) continue;  // tried above, it failed
				if (!callTargetOk(off)) continue;
				if (found != -1) return -2;         // ambiguous
				found = static_cast<long>(off);
			}
			return found;
		}

		// The builder is CUserAppManager::BuildDepotDependency; only a call to
		// it qualifies. Without that locator (`builder` == 0) nothing tells the
		// builder call from its neighbours, so no call is redirected.
		inline long findBuilderCall(
			const std::uint8_t* code, std::size_t len, std::uintptr_t codeAddr,
			std::uintptr_t builder)
		{
			if (builder == 0) return -1;
			return findBuilderCallRel32(
				code, len, codeAddr, kBuilderCallOff, kBuilderCallWindow,
				[builder](std::uintptr_t target) { return target == builder; });
		}

		// Bytes of EvaluateConfigChanges scanned for the prologue's call to
		// CSteamApp::SetStateFlags(app, 0, 0x61a) (+0x86 on x86-64 clients).
		inline constexpr std::size_t kSetStateFlagsScanLen = 0x160;

		// Locate CSteamApp::SetStateFlags from EvaluateConfigChanges' prologue:
		//
		//   mov $0x61a, %edx ; xor %esi, %esi ; mov %rbx, %rdi ; call rel32
		//   BA 1A 06 00 00     31 F6            48 89 DF         E8 <rel32>
		//
		// Returns the decoded absolute address when the sequence appears
		// uniquely inside [0, len), or 0 when absent, truncated, or ambiguous.
		inline std::uintptr_t findSetStateFlagsCall(
			const std::uint8_t* code, std::size_t len, std::uintptr_t codeAddr)
		{
			static constexpr std::uint8_t kPrefix[] = {
				0xBA, 0x1A, 0x06, 0x00, 0x00,  // mov $0x61a, %edx
				0x31, 0xF6,                    // xor %esi, %esi
				0x48, 0x89, 0xDF,              // mov %rbx, %rdi
				0xE8,                          // call rel32
			};
			if (!code || len < sizeof(kPrefix) + 4) return 0;

			std::uintptr_t found = 0;
			for (std::size_t off = 0; off + sizeof(kPrefix) + 4 <= len; ++off)
			{
				if (std::memcmp(code + off, kPrefix, sizeof(kPrefix)) != 0)
					continue;
				std::int32_t rel = 0;
				const std::size_t callOff = off + sizeof(kPrefix) - 1;
				std::memcpy(&rel, code + callOff + 1, sizeof(rel));
				const std::uintptr_t target = codeAddr + callOff + 5 +
					static_cast<std::uintptr_t>(static_cast<std::intptr_t>(rel));
				if (target == 0) return 0;
				if (found != 0) return 0;  // ambiguous
				found = target;
			}
			return found;
		}

		// Largest context offset accepted for the depot vector; the struct is
		// a few hundred bytes, so anything beyond this is a mis-decode.
		inline constexpr std::size_t kMaxCtxDepotVectorOff = 0x1000;
		// Bytes of EvaluateConfigChanges searched for the depot-vector loop
		// (+0x318 on the x86-64 clients).
		inline constexpr std::size_t kCtxDepotLoopScanLen = 0x600;

		// Decode the content-update context's DepotEntry vector offset from
		// EvaluateConfigChanges' per-entry loop (rbx = ctx, r15 = index):
		//
		//   mov r11,[rbx+disp] ; mov r14,r15 ; shl r14,5 ; add r14,r11
		//
		// The context grows between client builds (i386 0x78 -> 0x90; 0xc0 on
		// the x86-64 clients), so pinning the offset silently aims the patch at
		// another field.  Accepts the disp8 (4C 8B 5B) and disp32 (4C 8B 9B)
		// forms.  Returns the offset, or -1 when the load is absent, ambiguous,
		// truncated, or implausible, so the caller keeps the patch disabled.
		inline long findCtxDepotVectorOffset(
			const std::uint8_t* code, std::size_t len)
		{
			static constexpr std::uint8_t kTail[] = {
				0x4D, 0x89, 0xFE, 0x49, 0xC1, 0xE6, 0x05, 0x4D, 0x01, 0xDE};
			long found = -1;
			for (std::size_t off = 0; off + 4 <= len; ++off)
			{
				if (code[off] != 0x4C || code[off + 1] != 0x8B) continue;
				std::uint32_t disp = 0;
				std::size_t tail = 0;
				if (code[off + 2] == 0x5B)
				{
					// disp8 is signed: 0x80 and up address below the context.
					if (code[off + 3] >= 0x80) return -1;
					disp = code[off + 3];
					tail = off + 4;
				}
				else if (code[off + 2] == 0x9B && off + 7 <= len)
				{
					std::memcpy(&disp, code + off + 3, sizeof(disp));
					tail = off + 7;
				}
				else
				{
					continue;
				}
				if (tail + sizeof(kTail) > len ||
				    std::memcmp(code + tail, kTail, sizeof(kTail)) != 0)
					continue;
				if (found != -1) return -1;  // ambiguous
				if (disp == 0 || disp % alignof(void*) != 0 ||
				    disp > kMaxCtxDepotVectorOff)
					return -1;
				found = static_cast<long>(disp);
			}
			return found;
		}

		// True iff the app is fully installed and not broken/uninstalling.
		inline bool isHealthyInstalledState(std::uint32_t stateFlags) noexcept
		{
			return (stateFlags & kStateFullyInstalled) != 0 &&
			       (stateFlags & kStateBrokenFlags) == 0;
		}

		// True iff `installed` is non-empty, every installed depot that has a
		// configured pin matches its pinned manifest GID, and at least one
		// pinned depot is installed (so an unmounted/different-OS depot in the
		// pin map never blocks freezing, while a not-yet-installed app never
		// freezes vacuously).
		template <typename GetPin>
		inline bool allInstalledPinnedMatch(
			const InstalledDepot* installed, std::size_t installedCount,
			GetPin&& getPin)
		{
			if (!installed || installedCount == 0) return false;
			bool anyPinnedInstalled = false;
			for (std::size_t i = 0; i < installedCount; ++i)
			{
				const std::uint64_t pin = getPin(installed[i].depotId);
				if (pin == 0) continue;
				if (installed[i].manifestGid != pin) return false;
				anyPinnedInstalled = true;
			}
			return anyPinnedInstalled;
		}

		// True iff policy freezes updates for this app once healthy-installed:
		//   - Locked app: frozen iff installed depots already match configured pins
		//     (lets a pending downgrade run once, then locks it down).
		//   - Unlocked unpinned app: frozen iff global AutoUpdateApps is off.
		inline bool shouldFreezeUpdates(
			bool isAddedApp, bool isLocked, bool hasPins,
			bool freezeUnpinned, bool installedMatchesPins) noexcept
		{
			if (!isAddedApp) return false;
			if (isLocked) return installedMatchesPins;
			return !hasPins && freezeUnpinned;
		}

		// True iff EvaluateConfigChanges should be skipped entirely for this
		// app (and any stale UpdateRequired / UpdateOptional cleared).
		inline bool shouldSkipLockedReconcile(
			bool isAddedApp, bool isLocked, bool hasPins, bool freezeUnpinned,
			std::uint32_t stateFlags, bool userConfigChanged,
			bool installedMatchesPins) noexcept
		{
			if (userConfigChanged) return false;
			if (!isHealthyInstalledState(stateFlags)) return false;
			return shouldFreezeUpdates(
				isAddedApp, isLocked, hasPins, freezeUnpinned, installedMatchesPins);
		}

		// True iff CSteamApp::SetStateFlags should strip UpdateRequired /
		// UpdateOptional from `setMask` (e.g., blocking shared-dependency
		// propagation from 228980 onto a locked app). Never blocks user-driven
		// config evaluations or repair flags (FilesMissing / FilesCorrupt).
		inline bool shouldSuppressStateFlagUpdate(
			bool isAddedApp, bool isLocked, bool hasPins, bool freezeUnpinned,
			std::uint32_t curFlags, std::uint32_t setMask,
			bool inUserConfigEval, bool installedMatchesPins) noexcept
		{
			if ((setMask & kStateUpdateFlags) == 0) return false;
			if ((setMask & kStateRepairFlags) != 0) return false;
			if (inUserConfigEval) return false;
			if (!isHealthyInstalledState(curFlags)) return false;
			return shouldFreezeUpdates(
				isAddedApp, isLocked, hasPins, freezeUnpinned, installedMatchesPins);
		}

		// True iff a diff during EvaluateConfigChanges is a known startup/empty-
		// metadata artifact for an added app rather than a genuine game update:
		//   1. targetCount == 0 on a fully installed added app (pre-package-0
		//      or incomplete appinfo: a real installed added game never drops
		//      every single depot).
		//   2. During the boot compat-cache window, targetCount > 0 with ZERO
		//      depot IDs overlapping `installed` (transient Linux<->Windows OS
		//      flip before CCacheOffSteamPlayStateJob finishes).
		// Normal game updates keep the same depot ID with a new manifest GID,
		// so they overlap and are never suppressed.
		inline bool shouldSuppressSpuriousBootDiff(
			bool isAddedApp, std::uint32_t stateFlags, bool userConfigChanged,
			bool inBootCompatWindow,
			const InstalledDepot* installed, std::size_t installedCount,
			const InstalledDepot* target, std::size_t targetCount) noexcept
		{
			if (!isAddedApp || userConfigChanged) return false;
			if (!isHealthyInstalledState(stateFlags)) return false;
			if (!installed || installedCount == 0) return false;

			if (targetCount == 0) return true;
			if (!inBootCompatWindow || !target) return false;

			for (std::size_t i = 0; i < targetCount; ++i)
			{
				for (std::size_t j = 0; j < installedCount; ++j)
				{
					if (target[i].depotId == installed[j].depotId)
						return false;
				}
			}
			return true;
		}

		// True iff `installed` and `target` are non-empty, have the same count,
		// and contain the exact same (depotId, manifestGid) pairs regardless of
		// ordering.
		inline bool depotsExactMatch(
			const InstalledDepot* installed, std::size_t installedCount,
			const InstalledDepot* target, std::size_t targetCount) noexcept
		{
			if (!installed || !target || installedCount == 0 ||
			    installedCount != targetCount)
				return false;

			for (std::size_t i = 0; i < installedCount; ++i)
			{
				bool found = false;
				for (std::size_t j = 0; j < targetCount; ++j)
				{
					if (installed[i].depotId == target[j].depotId &&
					    installed[i].manifestGid == target[j].manifestGid)
					{
						found = true;
						break;
					}
				}
				if (!found) return false;
			}
			for (std::size_t j = 0; j < targetCount; ++j)
			{
				bool found = false;
				for (std::size_t i = 0; i < installedCount; ++i)
				{
					if (target[j].depotId == installed[i].depotId &&
					    target[j].manifestGid == installed[i].manifestGid)
					{
						found = true;
						break;
					}
				}
				if (!found) return false;
			}
			return true;
		}

		// True iff EvaluateConfigChanges found installed == target without
		// requesting an update, so a pre-existing UpdateRequired /
		// UpdateOptional bit on a healthy idle added app is stale and should be
		// cleared.
		inline bool shouldClearStaleUpdateRequired(
			bool isAddedApp, std::uint32_t stateFlags,
			bool exactMatch, bool updateRequestedDuringEval) noexcept
		{
			if (!isAddedApp || !exactMatch || updateRequestedDuringEval)
				return false;
			if (!isHealthyInstalledState(stateFlags)) return false;
			if ((stateFlags & kStateUpdateFlags) == 0) return false;
			if ((stateFlags & kStateActiveUpdateFlags) != 0) return false;
			return true;
		}

		// Choose the manifest size to pair with a rewritten pinned gid in
		// EvaluateConfigChanges:
		//   1. Archived/cached manifest size from ManifestStore when known
		//      and non-zero.
		//   2. Installed depot's own size if `(depotId, pin)` is already
		//      installed on disk.
		//   3. Zero if ManifestStore explicitly reported 0.
		//   4. Otherwise preserve `currentTargetSize`.
		// Unlike the old code, this never abandons the gid rewrite when the
		// local .manifest file has been pruned.
		inline std::uint64_t resolvePinSizeFallback(
			std::optional<std::uint64_t> storeSize,
			const InstalledDepot* installed, std::size_t installedCount,
			std::uint32_t depotId, std::uint64_t pin,
			std::uint64_t currentTargetSize) noexcept
		{
			if (storeSize.has_value() && *storeSize != 0)
				return *storeSize;
			if (installed)
			{
				for (std::size_t i = 0; i < installedCount; ++i)
				{
					if (installed[i].depotId == depotId &&
					    installed[i].manifestGid == pin &&
					    installed[i].size != 0)
					{
						return installed[i].size;
					}
				}
			}
			if (storeSize.has_value())
				return *storeSize;
			return currentTargetSize;
		}
	}
}
