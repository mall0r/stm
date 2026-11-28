// SPDX-License-Identifier: AGPL-3.0-only
//
// See reconcilepin.hpp for the design.

#include "reconcilepin_guard.hpp"
#include "reconcilepin.hpp"

#include "../config.hpp"
#include "../globals.hpp"
#include "../hooks.hpp"
#include "../log.hpp"
#include "../patterns.hpp"
#include "../sdk/CUtl.hpp"

#include "depotkey.hpp"
#include "manageddepotfilter.hpp"
#include "manifeststore.hpp"

#include "libmem/libmem.h"

#include <atomic>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <vector>


namespace
{
	using ReconcilePin::detail::InstalledDepot;
	using ReconcilePin::detail::kStateActiveUpdateFlags;
	using ReconcilePin::detail::kStateRepairFlags;
	using ReconcilePin::detail::kStateUpdateFlags;
	using ReconcilePin::detail::kStateUpdateRequired;

	// EvaluateConfigChanges on x86-64: (CSteamApp* app, CUser* user, uint32_t userConfigChanged).
	// The third argument is passed through pointer-sized so no register bits are dropped.
	using ReconFn_t = std::uintptr_t (*)(
	    void* ctx, void* user, std::uintptr_t a2);
	using SetStateFlagsFn_t = bool (*)(
	    void* app, uint32_t setMask, uint32_t clearMask);

	ReconFn_t    g_orig = nullptr;
	lm_address_t g_addr = LM_ADDRESS_BAD;
	lm_address_t g_tramp = LM_ADDRESS_BAD;
	lm_size_t    g_size = 0;

	SetStateFlagsFn_t g_origSetStateFlags = nullptr;
	lm_address_t      g_setStateAddr = LM_ADDRESS_BAD;
	lm_address_t      g_setStateTramp = LM_ADDRESS_BAD;
	lm_size_t         g_setStateSize = 0;

	bool g_pinActive = false;   // SLSSTEAM_RECONCILE_PIN: perform the gid rewrite

	// Monotonic deadline (ns since steady_clock epoch) for the boot-time
	// Steam Play / Proton compat-cache guard window.
	std::atomic<int64_t> g_bootCompatWindowUntilNs{0};
	constexpr int kSetupBootWindowSecs = 20;
	constexpr int kLicenseReconcileWindowSecs = 15;

	int64_t steadyNowNs() noexcept
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
		           std::chrono::steady_clock::now().time_since_epoch())
		    .count();
	}

	void armBootCompatWindow(int seconds) noexcept
	{
		const int64_t target =
		    steadyNowNs() + static_cast<int64_t>(seconds) * 1000000000LL;
		int64_t cur = g_bootCompatWindowUntilNs.load(std::memory_order_relaxed);
		while (cur < target &&
		       !g_bootCompatWindowUntilNs.compare_exchange_weak(
		           cur, target, std::memory_order_release, std::memory_order_relaxed))
		{
		}
	}

	bool inBootCompatWindow() noexcept
	{
		const int64_t until = g_bootCompatWindowUntilNs.load(std::memory_order_acquire);
		return until != 0 && steadyNowNs() < until;
	}

	// CSteamApp layout on x86-64:
	//   +0x08: uint32_t m_eAppState (EAppState bitmask)
	//   +0x0c: uint32_t m_nAppId
	//   +g_ctxDepotVecOff (0xc0): CUtlVector<DepotEntry> m_InstalledDepots (ACTIVE/installed)
	constexpr size_t kCtxFlagsOff = 0x08;
	constexpr size_t kCtxAppIdOff = 0x0c;
	size_t g_ctxDepotVecOff = 0;
	constexpr size_t kVecBaseOff = offsetof(CUtlMemory<char>, base);
	constexpr size_t kVecCountOff = offsetof(CUtlVector<char>, size);

	// DepotEntry: DepotId @ +0, AppId @ +0x4, ManifestGid @ +0x8, Size @ +0x10,
	// stride 0x20.
	constexpr size_t kDepotEntryStride = ManagedDepotFilter::kDepotEntryStride;
	constexpr size_t kDepotEntryGidOff = 0x08;
	constexpr size_t kDepotEntrySizeOff = ManagedDepotFilter::kDepotSizeOff;
	constexpr int32_t kMaxDepots = 512;

	struct EvalContext
	{
		bool     active = false;
		void*    ctx = nullptr;
		uint32_t appId = 0;
		uint32_t entryFlags = 0;
		bool     userConfigChanged = false;
		bool     buildHandled = false;
		bool     suppressDiff = false;
		bool     exactMatch = false;
		bool     updateRequested = false;
	};

	thread_local EvalContext t_activeEval{};

	struct EvalScope
	{
		EvalContext prev;

		EvalScope(void* ctx, uint32_t appId, uint32_t entryFlags, bool userConfigChanged) noexcept
		    : prev(t_activeEval)
		{
			t_activeEval = EvalContext{};
			t_activeEval.active = true;
			t_activeEval.ctx = ctx;
			t_activeEval.appId = appId;
			t_activeEval.entryFlags = entryFlags;
			t_activeEval.userConfigChanged = userConfigChanged;
		}

		~EvalScope() noexcept
		{
			t_activeEval = prev;
		}
	};

	// Read a CUtlVector<DepotEntry> without mutating it.
	void readDepotVec(const void* vecv, std::vector<InstalledDepot>& out)
	{
		out.clear();
		if (!vecv) return;
		const auto* vec = reinterpret_cast<const uint8_t*>(vecv);
		const auto* base = *reinterpret_cast<const uint8_t* const*>(vec + kVecBaseOff);
		const int32_t count = *reinterpret_cast<const int32_t*>(vec + kVecCountOff);
		if (!base || count <= 0 || count > kMaxDepots) return;

		out.reserve(static_cast<size_t>(count));
		const auto* e = base;
		for (int32_t i = 0; i < count; ++i, e += kDepotEntryStride)
		{
			InstalledDepot entry{};
			std::memcpy(&entry.depotId, e, sizeof(entry.depotId));
			std::memcpy(&entry.manifestGid, e + kDepotEntryGidOff, sizeof(entry.manifestGid));
			std::memcpy(&entry.size, e + kDepotEntrySizeOff, sizeof(entry.size));
			out.push_back(entry);
		}
	}

	// Read CSteamApp::m_InstalledDepots (ACTIVE/installed depots) read-only.
	// Unlike the old code, this NEVER mutates m_InstalledDepots.
	void readInstalledDepots(const void* ctxv, std::vector<InstalledDepot>& out)
	{
		out.clear();
		if (!ctxv || g_ctxDepotVecOff == 0) return;
		const auto* ctx = reinterpret_cast<const uint8_t*>(ctxv);
		readDepotVec(ctx + g_ctxDepotVecOff, out);
	}

	struct FreezePolicyState
	{
		bool isAdded = false;
		bool isLocked = false;
		bool hasPins = false;
		bool freezeUnpinned = false;
		bool installedMatchesPins = false;
	};

	FreezePolicyState evaluateFreezeState(
	    uint32_t appId, const std::vector<InstalledDepot>& installed)
	{
		FreezePolicyState st{};
		st.isAdded = g_config.isAddedAppId(appId);
		if (!st.isAdded) return st;

		st.isLocked = g_config.isAppLocked(appId);
		const auto pins = g_config.getAppPinnedDepots(appId);
		st.hasPins = !pins.empty();
		st.freezeUnpinned = g_config.disableUpdates.get() && !g_config.autoUpdateApps.get();
		if (st.hasPins)
		{
			st.installedMatchesPins = ReconcilePin::detail::allInstalledPinnedMatch(
			    installed.data(), installed.size(),
			    [&pins](uint32_t depotId) -> uint64_t
			    {
				    const auto it = pins.find(depotId);
				    return it == pins.end() ? 0 : it->second;
			    });
		}
		return st;
	}

	bool applyPinnedEntry(const char* site, uint32_t appId, uint8_t* entry,
	                      uint32_t depotId, uint64_t pin,
	                      const std::vector<InstalledDepot>& installed)
	{
		auto* const gidp =
		    reinterpret_cast<uint64_t*>(entry + kDepotEntryGidOff);
		auto* const sizep =
		    reinterpret_cast<uint64_t*>(entry + kDepotEntrySizeOff);
		const auto storeSize = ManifestStore::installedSize(depotId, pin);
		const uint64_t targetSize = ReconcilePin::detail::resolvePinSizeFallback(
		    storeSize, installed.data(), installed.size(), depotId, pin, *sizep);

		if (*gidp != pin || *sizep != targetSize)
		{
			// Once per text: the target vector is rebuilt on every reconcile.
			g_pLog->infoOnce(
			    "ReconcilePin[%s]: app=%u depot=%u target gid=%llu size=%llu "
			    "-> pinned gid=%llu size=%llu%s\n",
			    site, appId, depotId, static_cast<unsigned long long>(*gidp),
			    static_cast<unsigned long long>(*sizep),
			    static_cast<unsigned long long>(pin),
			    static_cast<unsigned long long>(targetSize),
			    storeSize.has_value() ? "" : " (size fallback)");
		}
		*gidp = pin;
		*sizep = targetSize;
		return true;
	}

	int32_t filterEmptyManaged(uint8_t* base, int32_t count,
	                           uint32_t appId, const char* side)
	{
		return ManagedDepotFilter::compactEmptyManaged(
		    base, count,
		    [](uint32_t depotId) { return DepotKey::isManagedDepot(depotId); },
		    [appId, side](uint32_t depotId)
		    {
			    g_pLog->infoOnce(
			        "ReconcilePin: app=%u %s dropping empty managed depot=%u "
			        "from target\n",
			        appId, side, depotId);
		    });
	}

	// Walk an appinfo-derived TARGET or SHARED CUtlVector<DepotEntry>.
	// Filters managed size-zero entries (matching ManifestBind) and rewrites
	// configured ManifestPins. Never touches ACTIVE/installed depots.
	void patchDepotVector(const char* site, void* vecv, uint32_t appId,
	                      const std::vector<InstalledDepot>& installed)
	{
		if (!vecv) return;
		auto* vec = reinterpret_cast<uint8_t*>(vecv);
		auto* base = *reinterpret_cast<uint8_t* const*>(vec + kVecBaseOff);
		auto* const countPtr = reinterpret_cast<int32_t*>(vec + kVecCountOff);
		int32_t count = *countPtr;
		if (!base || count <= 0 || count > kMaxDepots) return;

		count = filterEmptyManaged(base, count, appId, site);
		*countPtr = count;

		if (!g_pinActive) return;

		auto* e = base;
		for (int32_t i = 0; i < count; ++i, e += kDepotEntryStride)
		{
			const uint32_t depotId = *reinterpret_cast<const uint32_t*>(e);
			const uint64_t pin = g_config.getManifestPin(appId, depotId);
			if (!pin) continue;
			applyPinnedEntry(site, appId, e, depotId, pin, installed);
		}
	}

	// Run target + shared depot patching and boot/exact-match checks for the
	// active EvaluateConfigChanges call on this thread.
	void handleEvalBuild(uint32_t appId, void* targetVec, void* sharedVec)
	{
		if (!t_activeEval.active || t_activeEval.appId != appId ||
		    t_activeEval.buildHandled)
			return;
		t_activeEval.buildHandled = true;

		std::vector<InstalledDepot> installed;
		readInstalledDepots(t_activeEval.ctx, installed);

		if (targetVec)
			patchDepotVector("target-local", targetVec, appId, installed);
		if (sharedVec)
			patchDepotVector("shared-local", sharedVec, appId, installed);

		std::vector<InstalledDepot> target;
		readDepotVec(targetVec, target);

		const bool isAdded = g_config.isAddedAppId(appId);
		const bool bootWin = inBootCompatWindow();
		if (ReconcilePin::detail::shouldSuppressSpuriousBootDiff(
		        isAdded, t_activeEval.entryFlags, t_activeEval.userConfigChanged,
		        bootWin, installed.data(), installed.size(),
		        target.data(), target.size()))
		{
			t_activeEval.suppressDiff = true;
			g_pLog->infoOnce(
			    "ReconcilePin: suppressing spurious %s diff for app=%u "
			    "(installed=%zu target=%zu boot_win=%d)\n",
			    target.empty() ? "empty-target" : "boot-compat",
			    appId, installed.size(), target.size(), static_cast<int>(bootWin));
		}

		t_activeEval.exactMatch = ReconcilePin::detail::depotsExactMatch(
		    installed.data(), installed.size(), target.data(), target.size());
	}

	// Both hooks run on Steam's content thread: a failed patch is logged once
	// and Steam goes on with the vector as it is.
	void notePatchFailure() noexcept
	{
		static std::atomic<bool> logged{false};
		if (logged.exchange(true, std::memory_order_relaxed)) return;
		try
		{
			g_pLog->warn("%s", "ReconcilePin: a depot patch failed; Steam keeps "
			                   "its own plan for that pass\n");
		}
		catch (...)
		{
		}
	}

	// --- Legacy rel32 call-site fallback ----------------------------------
	// Only installed if Hooks::CUserAppManager_BuildDepotDependency was not
	// placed.  When the 64-bit detour in hooks.cpp is active it invokes
	// ReconcilePin::onBuildDepotDependency directly at any ASLR distance.
	using BuildTargetFn_t = void* (*)(void*, uint32_t, void*, void*, void*,
	                                  void*, void*, void*);
	BuildTargetFn_t g_origBuild = nullptr;
	lm_address_t    g_buildAddr = LM_ADDRESS_BAD;
	lm_size_t       g_buildSize = 0;
	uint8_t         g_buildCall[5]{};

	__attribute__((noinline))
	void* hkBuildTarget(void* a0, uint32_t appId, void* a2, void* targetVec,
	                    void* sharedVec, void* ctx, void* a6, void* a7)
	{
		void* r = g_origBuild(a0, appId, a2, targetVec, sharedVec, ctx, a6, a7);
		ReconcilePin::detail::runPatched(
		    [&] { handleEvalBuild(appId, targetVec, sharedVec); },
		    notePatchFailure);
		return r;
	}

	bool installBuildTargetHook(lm_address_t evalAddr)
	{
		const auto* fn = reinterpret_cast<const uint8_t*>(evalAddr);
		const size_t scanLen = ReconcilePin::detail::kBuilderCallOff
		                     + ReconcilePin::detail::kBuilderCallWindow + 8;
		const lm_address_t builder =
		    Patterns::CUserAppManager::BuildDepotDependency.address;
		const long callOff = ReconcilePin::detail::findBuilderCall(
		    fn, scanLen, reinterpret_cast<uintptr_t>(fn),
		    builder == LM_ADDRESS_BAD ? 0 : static_cast<uintptr_t>(builder));
		if (callOff < 0)
		{
			using ReconcilePin::detail::kBuilderCallOff;
			using ReconcilePin::detail::kBuilderCallWindow;
			char builderText[32] = "unresolved";
			if (builder != LM_ADDRESS_BAD)
				std::snprintf(builderText, sizeof(builderText), "%p",
				              reinterpret_cast<void*>(builder));
			g_pLog->warn("ReconcilePin: %s call to the builder (%s) in +0x%zx..+0x%zx; "
			             "fallback target-local redirect disabled\n",
			             callOff == -2 ? "more than one" : "no",
			             builderText, kBuilderCallOff - kBuilderCallWindow,
			             kBuilderCallOff + kBuilderCallWindow);
			return false;
		}
		const auto* site = fn + callOff;
		int32_t rel = 0;
		__builtin_memcpy(&rel, site + 1, sizeof(rel));
		const lm_address_t builderAddr = reinterpret_cast<lm_address_t>(
		    const_cast<uint8_t*>(site) + 5 + rel);

		const intptr_t hookRel = reinterpret_cast<intptr_t>(&hkBuildTarget)
		    - (reinterpret_cast<intptr_t>(site) + 5);
		if (hookRel < INT32_MIN || hookRel > INT32_MAX)
		{
			g_pLog->warn("%s", "ReconcilePin: fallback target-vector call redirect "
			                   "is out of rel32 range; fallback disabled\n");
			return false;
		}

		uint8_t replacement[5] = {0xE8, 0, 0, 0, 0};
		const int32_t hookRel32 = static_cast<int32_t>(hookRel);
		__builtin_memcpy(replacement + 1, &hookRel32, sizeof(hookRel32));
		__builtin_memcpy(g_buildCall, site, sizeof(g_buildCall));
		g_buildAddr = reinterpret_cast<lm_address_t>(const_cast<uint8_t*>(site));

		lm_prot_t oldProt = LM_PROT_NONE;
		if (!LM_ProtMemory(
		        g_buildAddr, sizeof(replacement), LM_PROT_XRW, &oldProt))
		{
			g_pLog->warn("%s", "ReconcilePin: failed to make target-vector call "
			                   "writable; fallback disabled\n");
			g_buildAddr = LM_ADDRESS_BAD;
			return false;
		}
		const bool wrote =
		    LM_WriteMemory(g_buildAddr, replacement, sizeof(replacement))
		    == sizeof(replacement);
		LM_ProtMemory(g_buildAddr, sizeof(replacement), oldProt, nullptr);
		if (!wrote)
		{
			g_pLog->warn("%s", "ReconcilePin: failed to redirect target-vector "
			                   "call; fallback disabled\n");
			g_buildAddr = LM_ADDRESS_BAD;
			return false;
		}
		g_buildSize = sizeof(replacement);
		g_origBuild = reinterpret_cast<BuildTargetFn_t>(builderAddr);
		g_pLog->info("ReconcilePin: redirected fallback target-vector call at %p "
		             "(builder=%p)\n",
		             reinterpret_cast<void*>(g_buildAddr),
		             reinterpret_cast<void*>(builderAddr));
		return true;
	}

	bool hkSetStateFlags(void* app, uint32_t setMask, uint32_t clearMask)
	{
		if (app && (setMask & kStateUpdateFlags) != 0)
		{
			ReconcilePin::detail::runPatched([&]
			{
				const auto* c = reinterpret_cast<const uint8_t*>(app);
				const uint32_t curFlags = *reinterpret_cast<const uint32_t*>(c + kCtxFlagsOff);
				const uint32_t appId = *reinterpret_cast<const uint32_t*>(c + kCtxAppIdOff);

				const bool inThisEval = t_activeEval.active && t_activeEval.ctx == app;
				if (inThisEval)
				{
					t_activeEval.updateRequested = true;
					if (t_activeEval.suppressDiff && (setMask & kStateRepairFlags) == 0)
					{
						setMask &= ~kStateUpdateFlags;
						return;
					}
				}

				if ((setMask & kStateUpdateFlags) != 0 && g_config.isAddedAppId(appId))
				{
					std::vector<InstalledDepot> installed;
					readInstalledDepots(app, installed);
					const auto freeze = evaluateFreezeState(appId, installed);
					const bool inUserConfigEval = inThisEval && t_activeEval.userConfigChanged;
					if (ReconcilePin::detail::shouldSuppressStateFlagUpdate(
					        freeze.isAdded, freeze.isLocked, freeze.hasPins,
					        freeze.freezeUnpinned, curFlags, setMask,
					        inUserConfigEval, freeze.installedMatchesPins))
					{
						g_pLog->infoOnce(
						    "ReconcilePin: blocked UpdateRequired flag for frozen "
						    "app=%u (locked=%d setMask=0x%x)\n",
						    appId, static_cast<int>(freeze.isLocked), setMask);
						setMask &= ~kStateUpdateFlags;
					}
				}
			}, notePatchFailure);

			if (setMask == 0 && clearMask == 0)
				return false;
		}
		return g_origSetStateFlags(app, setMask, clearMask);
	}

	std::uintptr_t hkEvaluate(void* ctx, void* user, std::uintptr_t a2)
	{
		if (!ctx)
			return g_orig(ctx, user, a2);

		uint32_t appId = 0;
		uint32_t entryFlags = 0;
		const bool userConfigChanged = (a2 != 0);
		bool skipReconcile = false;

		ReconcilePin::detail::runPatched([&]
		{
			const auto* c = reinterpret_cast<const uint8_t*>(ctx);
			entryFlags = *reinterpret_cast<const uint32_t*>(c + kCtxFlagsOff);
			appId = *reinterpret_cast<const uint32_t*>(c + kCtxAppIdOff);

			if (g_config.isAddedAppId(appId))
			{
				std::vector<InstalledDepot> installed;
				readInstalledDepots(ctx, installed);
				const auto freeze = evaluateFreezeState(appId, installed);
				if (ReconcilePin::detail::shouldSkipLockedReconcile(
				        freeze.isAdded, freeze.isLocked, freeze.hasPins,
				        freeze.freezeUnpinned, entryFlags, userConfigChanged,
				        freeze.installedMatchesPins))
				{
					skipReconcile = true;
					if (g_origSetStateFlags != nullptr &&
					    (entryFlags & kStateUpdateFlags) != 0 &&
					    (entryFlags & kStateActiveUpdateFlags) == 0)
					{
						g_origSetStateFlags(ctx, 0, kStateUpdateFlags);
						g_pLog->infoOnce(
						    "ReconcilePin: cleared stale UpdateRequired for "
						    "frozen app=%u (locked=%d)\n",
						    appId, static_cast<int>(freeze.isLocked));
					}
					else
					{
						g_pLog->debugOnce(
						    "ReconcilePin: skipped EvaluateConfigChanges for "
						    "frozen app=%u (locked=%d)\n",
						    appId, static_cast<int>(freeze.isLocked));
					}
				}
			}
		}, notePatchFailure);

		if (skipReconcile)
			return 0;

		EvalScope scope(ctx, appId, entryFlags, userConfigChanged);
		std::uintptr_t ret = g_orig(ctx, user, a2);

		ReconcilePin::detail::runPatched([&]
		{
			const auto* c = reinterpret_cast<const uint8_t*>(ctx);
			const uint32_t afterFlags = *reinterpret_cast<const uint32_t*>(c + kCtxFlagsOff);

			if (t_activeEval.suppressDiff && (afterFlags & kStateUpdateRequired) == 0)
			{
				ret = 0;
				return;
			}

			if (g_origSetStateFlags != nullptr &&
			    ReconcilePin::detail::shouldClearStaleUpdateRequired(
			        g_config.isAddedAppId(appId), afterFlags,
			        t_activeEval.exactMatch, t_activeEval.updateRequested))
			{
				g_origSetStateFlags(ctx, 0, kStateUpdateFlags);
				g_pLog->infoOnce(
				    "ReconcilePin: app=%u cleared stale UpdateRequired "
				    "(installed depots already match target)\n",
				    appId);
				ret = 0;
			}
		}, notePatchFailure);

		return ret;
	}
}


namespace ReconcilePin
{
	void onBuildDepotDependency(std::uint32_t appId,
	                            void* depotsVec,
	                            void* sharedDepotsVec) noexcept
	{
		if (!t_activeEval.active || t_activeEval.appId != appId ||
		    t_activeEval.buildHandled)
			return;

		ReconcilePin::detail::runPatched(
		    [&] { handleEvalBuild(appId, depotsVec, sharedDepotsVec); },
		    notePatchFailure);
	}

	void notePackage0LicenseReconcile() noexcept
	{
		armBootCompatWindow(kLicenseReconcileWindowSecs);
	}

	bool setup()
	{
		// The gid rewrite is on by default and driven by any configured
		// ManifestPins entry; SLSSTEAM_RECONCILE_PIN=0 turns it off.
		g_pinActive = true;
		if (const char* e = std::getenv("SLSSTEAM_RECONCILE_PIN"))
		{
			g_pinActive = !(e[0] == '0' && e[1] == '\0');
		}
		auto& pat = Patterns::CDepotDownloadMgr::EvaluateConfigChanges;
		if (pat.address == LM_ADDRESS_BAD)
		{
			g_pLog->warn("ReconcilePin: EvaluateConfigChanges pattern not found; "
			             "loop fix disabled\n");
			return false;
		}

		armBootCompatWindow(kSetupBootWindowSecs);

		// Decode CSteamApp::m_InstalledDepots offset and CSteamApp::SetStateFlags
		// from EvaluateConfigChanges before placing hooks, reading no further
		// than the end of the code segment.
		g_ctxDepotVecOff = 0;
		uintptr_t setStateAddr = 0;
		lm_segment_t segment{};
		if (LM_FindSegment(pat.address, &segment) && segment.end > pat.address)
		{
			const size_t readable = static_cast<size_t>(segment.end - pat.address);
			const auto* code = reinterpret_cast<const uint8_t*>(pat.address);
			const long vecOff = ReconcilePin::detail::findCtxDepotVectorOffset(
			    code,
			    readable < ReconcilePin::detail::kCtxDepotLoopScanLen
			        ? readable : ReconcilePin::detail::kCtxDepotLoopScanLen);
			if (vecOff > 0) g_ctxDepotVecOff = static_cast<size_t>(vecOff);

			setStateAddr = ReconcilePin::detail::findSetStateFlagsCall(
			    code,
			    readable < ReconcilePin::detail::kSetStateFlagsScanLen
			        ? readable : ReconcilePin::detail::kSetStateFlagsScanLen,
			    static_cast<uintptr_t>(pat.address));
		}
		if (g_ctxDepotVecOff == 0)
		{
			g_pLog->warn("%s", "ReconcilePin: context depot vector not located; "
			                   "installed-depot checks degraded\n");
		}

		// Hook CSteamApp::SetStateFlags first so hkEvaluate can rely on it
		// immediately once EvaluateConfigChanges is hooked.
		if (setStateAddr != 0)
		{
			g_setStateAddr = static_cast<lm_address_t>(setStateAddr);
			g_setStateSize = LM_HookCode(
			    g_setStateAddr,
			    reinterpret_cast<lm_address_t>(&hkSetStateFlags),
			    &g_setStateTramp);
			if (g_setStateSize && g_setStateTramp != LM_ADDRESS_BAD)
			{
				g_origSetStateFlags =
				    reinterpret_cast<SetStateFlagsFn_t>(g_setStateTramp);
				g_pLog->info("ReconcilePin: hooked CSteamApp::SetStateFlags at %p\n",
				             reinterpret_cast<void*>(g_setStateAddr));
			}
			else
			{
				g_pLog->warn("ReconcilePin: failed to hook CSteamApp::SetStateFlags at %p\n",
				             reinterpret_cast<void*>(g_setStateAddr));
				g_setStateAddr = LM_ADDRESS_BAD;
				g_setStateTramp = LM_ADDRESS_BAD;
				g_setStateSize = 0;
				g_origSetStateFlags = nullptr;
			}
		}
		else
		{
			g_pLog->warn("%s", "ReconcilePin: CSteamApp::SetStateFlags not located; "
			                   "flag guard & stale-flag self-heal disabled\n");
		}

		g_addr = pat.address;
		g_size = LM_HookCode(g_addr,
		                     reinterpret_cast<lm_address_t>(&hkEvaluate),
		                     &g_tramp);
		if (!g_size || g_tramp == LM_ADDRESS_BAD)
		{
			g_pLog->warn("ReconcilePin: failed to install EvaluateConfigChanges hook\n");
			g_addr = LM_ADDRESS_BAD;
			g_tramp = LM_ADDRESS_BAD;
			g_size = 0;
			// Clean up SetStateFlags hook if EvaluateConfigChanges failed.
			if (g_setStateSize && g_setStateAddr != LM_ADDRESS_BAD &&
			    g_setStateTramp != LM_ADDRESS_BAD)
			{
				LM_UnhookCode(g_setStateAddr, g_setStateTramp, g_setStateSize);
			}
			g_origSetStateFlags = nullptr;
			g_setStateAddr = LM_ADDRESS_BAD;
			g_setStateTramp = LM_ADDRESS_BAD;
			g_setStateSize = 0;
			return false;
		}
		g_orig = reinterpret_cast<ReconFn_t>(g_tramp);
		g_pLog->info("ReconcilePin: hooked EvaluateConfigChanges at %p "
		             "(pin=%d empty=1 ctx_depots=+0x%zx set_state=%d)\n",
		             reinterpret_cast<void*>(g_addr),
		             static_cast<int>(g_pinActive), g_ctxDepotVecOff,
		             static_cast<int>(g_origSetStateFlags != nullptr));

		// Prefer the 64-bit CUserAppManager::BuildDepotDependency detour in
		// hooks.cpp (works at any ASLR distance); only patch the rel32 call
		// site as a fallback when that detour was not placed.
		if (Hooks::CUserAppManager_BuildDepotDependency.size != 0)
		{
			g_pLog->info("%s", "ReconcilePin: target/shared patching active via "
			                   "CUserAppManager::BuildDepotDependency detour\n");
		}
		else
		{
			installBuildTargetHook(g_addr);
		}
		return true;
	}

	void remove()
	{
		if (g_buildSize && g_buildAddr != LM_ADDRESS_BAD)
		{
			lm_prot_t oldProt = LM_PROT_NONE;
			if (LM_ProtMemory(g_buildAddr, g_buildSize, LM_PROT_XRW, &oldProt))
			{
				LM_WriteMemory(g_buildAddr, g_buildCall, g_buildSize);
				LM_ProtMemory(g_buildAddr, g_buildSize, oldProt, nullptr);
			}
		}
		g_origBuild = nullptr;
		g_buildAddr = LM_ADDRESS_BAD;
		g_buildSize = 0;

		if (g_size && g_addr != LM_ADDRESS_BAD && g_tramp != LM_ADDRESS_BAD)
		{
			LM_UnhookCode(g_addr, g_tramp, g_size);
		}
		g_orig = nullptr;
		g_addr = LM_ADDRESS_BAD;
		g_tramp = LM_ADDRESS_BAD;
		g_size = 0;

		if (g_setStateSize && g_setStateAddr != LM_ADDRESS_BAD &&
		    g_setStateTramp != LM_ADDRESS_BAD)
		{
			LM_UnhookCode(g_setStateAddr, g_setStateTramp, g_setStateSize);
		}
		g_origSetStateFlags = nullptr;
		g_setStateAddr = LM_ADDRESS_BAD;
		g_setStateTramp = LM_ADDRESS_BAD;
		g_setStateSize = 0;
		g_bootCompatWindowUntilNs.store(0, std::memory_order_release);
	}
}
