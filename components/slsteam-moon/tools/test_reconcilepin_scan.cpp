// Unit test for the drift-tolerant ReconcilePin locators and pure policy
// helpers (ReconcilePin::detail), x86-64 forms.
//
// Build: g++ -std=c++20 -I src tools/test_reconcilepin_scan.cpp -o /tmp/test_reconcilepin_scan && /tmp/test_reconcilepin_scan

#include "../src/feats/reconcilepin.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <vector>

static int g_failures = 0;

#define CHECK(cond, msg)                                                     \
	do {                                                                     \
		if (!(cond)) { std::printf("FAIL: %s\n", msg); ++g_failures; }       \
		else         { std::printf("ok:   %s\n", msg); }                     \
	} while (0)

using ReconcilePin::detail::InstalledDepot;
using ReconcilePin::detail::allInstalledPinnedMatch;
using ReconcilePin::detail::depotsExactMatch;
using ReconcilePin::detail::findBuilderCall;
using ReconcilePin::detail::findBuilderCallRel32;
using ReconcilePin::detail::findCtxDepotVectorOffset;
using ReconcilePin::detail::findSetStateFlagsCall;
using ReconcilePin::detail::kStateFilesCorrupt;
using ReconcilePin::detail::kStateFilesMissing;
using ReconcilePin::detail::kStateFullyInstalled;
using ReconcilePin::detail::kStateUninstalled;
using ReconcilePin::detail::kStateUninstalling;
using ReconcilePin::detail::kStateUpdateOptional;
using ReconcilePin::detail::kStateUpdateQueued;
using ReconcilePin::detail::kStateUpdateRequired;
using ReconcilePin::detail::kStateUpdateRunning;
using ReconcilePin::detail::resolvePinSizeFallback;
using ReconcilePin::detail::shouldClearStaleUpdateRequired;
using ReconcilePin::detail::shouldSkipLockedReconcile;
using ReconcilePin::detail::shouldSuppressSpuriousBootDiff;
using ReconcilePin::detail::shouldSuppressStateFlagUpdate;

// Encode an `E8 rel32` at buf[off] whose near-call target is `targetAbs`,
// given the buffer's runtime base address `base`.
static void putCall(std::vector<uint8_t>& buf, std::size_t off,
                    std::uintptr_t base, std::uintptr_t targetAbs)
{
	buf[off] = 0xE8;
	const int32_t rel = static_cast<int32_t>(
	    static_cast<intptr_t>(targetAbs) -
	    static_cast<intptr_t>(base + off + 5));
	std::memcpy(buf.data() + off + 1, &rel, sizeof(rel));
}

// `mov $0x61a, %edx ; xor %esi, %esi ; mov %rbx, %rdi ; call rel32`
static void putSetStateFlagsCall(std::vector<uint8_t>& buf, std::size_t off,
                                 std::uintptr_t base, std::uintptr_t targetAbs)
{
	static constexpr uint8_t prefix[] = {
		0xBA, 0x1A, 0x06, 0x00, 0x00,
		0x31, 0xF6,
		0x48, 0x89, 0xDF,
	};
	std::memcpy(buf.data() + off, prefix, sizeof(prefix));
	putCall(buf, off + sizeof(prefix), base, targetAbs);
}

// `mov r11,[rbx+disp]; mov r14,r15; shl r14,5; add r14,r11`: the per-entry
// index into the context's DepotEntry vector.
static void putDepotIndex(std::vector<uint8_t>& buf, std::size_t off,
                          uint32_t disp, bool disp32)
{
	static constexpr uint8_t tail[] = {
		0x4D, 0x89, 0xFE, 0x49, 0xC1, 0xE6, 0x05, 0x4D, 0x01, 0xDE};
	buf[off] = 0x4C;
	buf[off + 1] = 0x8B;
	std::size_t at = off + 3;
	if (disp32)
	{
		buf[off + 2] = 0x9B;
		std::memcpy(buf.data() + at, &disp, sizeof(disp));
		at += 4;
	}
	else
	{
		buf[off + 2] = 0x5B;
		buf[at++] = static_cast<uint8_t>(disp);
	}
	std::memcpy(buf.data() + at, tail, sizeof(tail));
}

int main()
{
	constexpr std::size_t EXP = ReconcilePin::detail::kBuilderCallOff;
	constexpr std::size_t WIN = ReconcilePin::detail::kBuilderCallWindow;
	constexpr std::uintptr_t BASE = 0x10b53f0;
	constexpr std::uintptr_t BUILDER = 0x1079640;
	constexpr std::uintptr_t SET_STATE_FLAGS = 0x10ada20;
	const auto isBuilder = [](std::uintptr_t a) { return a == BUILDER; };

	const std::vector<uint8_t> nop(0x400, 0x90);  // NOP fill, no stray 0xE8

	CHECK(EXP == 0x1ae, "the RE'd x86-64 builder call offset is +0x1ae");

	// 1. Exact RE'd offset still holds -> used directly.
	{
		auto b = nop; putCall(b, EXP, BASE, BUILDER);
		CHECK(findBuilderCallRel32(b.data(), b.size(), BASE, EXP, WIN, isBuilder)
		          == static_cast<long>(EXP),
		      "exact RE'd offset calling the builder is used");
	}

	// 2. Offset drifted, one nearby call to the builder.
	{
		auto b = nop; b[EXP] = 0xFF; putCall(b, EXP + 9, BASE, BUILDER);
		CHECK(findBuilderCallRel32(b.data(), b.size(), BASE, EXP, WIN, isBuilder)
		          == static_cast<long>(EXP + 9),
		      "a unique drifted call in the window is recovered");
	}

	// 3. Two builder calls in the window -> ambiguous -> safe disable.
	{
		auto b = nop; b[EXP] = 0xFF;
		putCall(b, EXP + 9, BASE, BUILDER);
		putCall(b, EXP + 22, BASE, BUILDER);
		CHECK(findBuilderCallRel32(b.data(), b.size(), BASE, EXP, WIN, isBuilder) == -2,
		      "two candidate calls in the window are rejected as ambiguous");
	}

	// 4. No call at all in the window -> disabled.
	{
		auto b = nop; b[EXP] = 0xFF;
		CHECK(findBuilderCallRel32(b.data(), b.size(), BASE, EXP, WIN, isBuilder) == -1,
		      "no call in the window leaves the fix disabled");
	}

	// 5. The exact offset wins even if another builder call sits nearby.
	{
		auto b = nop; putCall(b, EXP, BASE, BUILDER); putCall(b, EXP + 16, BASE, BUILDER);
		CHECK(findBuilderCallRel32(b.data(), b.size(), BASE, EXP, WIN, isBuilder)
		          == static_cast<long>(EXP),
		      "the exact RE'd offset wins over a nearby call");
	}

	// 6. findBuilderCall: only a call to the resolved builder qualifies.
	{
		auto b = nop; putCall(b, EXP, BASE, BASE - 0x5000); putCall(b, EXP + 8, BASE, BUILDER);
		CHECK(findBuilderCall(b.data(), b.size(), BASE, BUILDER) ==
		          static_cast<long>(EXP + 8),
		      "the RE'd offset is accepted only when it calls the builder");
		CHECK(findBuilderCall(b.data(), b.size(), BASE, BASE - 0x4000) == -1,
		      "no call to the resolved builder leaves the fix disabled");
		CHECK(findBuilderCall(b.data(), b.size(), BASE, 0) == -1,
		      "without a resolved builder no call is redirected");
	}

	// 7. Context depot vector: disp32 form (x86-64 betas, ctx+0xc0).
	{
		auto b = nop; putDepotIndex(b, 0x318, 0xc0, true);
		CHECK(findCtxDepotVectorOffset(b.data(), b.size()) == 0xc0,
		      "the disp32 depot-vector index decodes the context offset");
	}

	// 8. Context depot vector: disp8 form.
	{
		auto b = nop; putDepotIndex(b, 0x100, 0x78, false);
		CHECK(findCtxDepotVectorOffset(b.data(), b.size()) == 0x78,
		      "the disp8 depot-vector index decodes the context offset");
	}

	// 9. Absent or ambiguous index loads keep the context patch disabled.
	{
		CHECK(findCtxDepotVectorOffset(nop.data(), nop.size()) == -1,
		      "no depot-vector index leaves the context patch disabled");
		auto b = nop;
		putDepotIndex(b, 0x40, 0x78, false);
		putDepotIndex(b, 0x80, 0xc0, true);
		CHECK(findCtxDepotVectorOffset(b.data(), b.size()) == -1,
		      "two depot-vector index loads are rejected as ambiguous");
	}

	// 10. A sequence cut off by the readable range is not decoded.
	{
		auto b = nop; putDepotIndex(b, 0x10, 0xc0, true);
		CHECK(findCtxDepotVectorOffset(b.data(), 0x10 + 12) == -1,
		      "a truncated disp32 index is not decoded");
	}

	// 11. Implausible displacements are rejected.
	{
		auto b = nop; putDepotIndex(b, 0x10, 0xc4, true);
		CHECK(findCtxDepotVectorOffset(b.data(), b.size()) == -1,
		      "a context offset that is not pointer-aligned is rejected");
		auto c = nop; putDepotIndex(c, 0x10, 0x20000, true);
		CHECK(findCtxDepotVectorOffset(c.data(), c.size()) == -1,
		      "an out-of-range context offset is rejected");
	}

	// 12. disp8 0x90 is [rbx-0x70], not a field of the context.
	{
		auto b = nop; putDepotIndex(b, 0x10, 0x90, false);
		CHECK(findCtxDepotVectorOffset(b.data(), b.size()) == -1,
		      "a negative disp8 is not read as a context offset");
	}

	// 13. findSetStateFlagsCall: exact, drifted, truncated, absent, ambiguous.
	{
		auto b = nop;
		putSetStateFlagsCall(b, 0x86, BASE, SET_STATE_FLAGS);
		CHECK(findSetStateFlagsCall(b.data(), 0x160, BASE) == SET_STATE_FLAGS,
		      "findSetStateFlagsCall decodes SetStateFlags from +0x86");
		CHECK(findSetStateFlagsCall(b.data(), 0x86 + 14, BASE) == 0,
		      "findSetStateFlagsCall rejects a truncated sequence");
		CHECK(findSetStateFlagsCall(nop.data(), 0x160, BASE) == 0,
		      "findSetStateFlagsCall returns 0 when absent");

		auto c = nop;
		putSetStateFlagsCall(c, 0x50, BASE, SET_STATE_FLAGS);
		CHECK(findSetStateFlagsCall(c.data(), 0x160, BASE) == SET_STATE_FLAGS,
		      "findSetStateFlagsCall tolerates prologue drift");

		putSetStateFlagsCall(c, 0xa0, BASE, SET_STATE_FLAGS);
		CHECK(findSetStateFlagsCall(c.data(), 0x160, BASE) == 0,
		      "findSetStateFlagsCall rejects ambiguous matches");
	}

	// 14. allInstalledPinnedMatch: matches installed pins, ignores unmounted OS pins.
	{
		const std::unordered_map<uint32_t, uint64_t> pins = {
			{1030301, 1111},  // Linux depot (not installed)
			{1030303, 2222},  // Windows depot (installed)
		};
		const auto getPin = [&](uint32_t depotId) -> uint64_t {
			const auto it = pins.find(depotId);
			return it == pins.end() ? 0 : it->second;
		};

		const InstalledDepot atPin[] = {
			{1030303, 2222, 5000},
			{228988, 9999, 100},  // unpinned redistributable
		};
		CHECK(allInstalledPinnedMatch(atPin, 2, getPin),
		      "installed pinned depot matches even with unmounted OS pin in map");

		const InstalledDepot wrongGid[] = {
			{1030303, 3333, 5000},
		};
		CHECK(!allInstalledPinnedMatch(wrongGid, 1, getPin),
		      "mismatched installed depot does not freeze (allows downgrade)");

		const InstalledDepot noPinnedInstalled[] = {
			{228988, 9999, 100},
		};
		CHECK(!allInstalledPinnedMatch(noPinnedInstalled, 1, getPin),
		      "app with zero pinned depots installed does not freeze vacuously");
		CHECK(!allInstalledPinnedMatch(nullptr, 0, getPin),
		      "empty installed vector does not match");
	}

	// 15. shouldSkipLockedReconcile & shouldSuppressStateFlagUpdate.
	{
		// Locked app already at pin -> skip non-user reconcile & block SetStateFlags.
		CHECK(shouldSkipLockedReconcile(
		          true, true, true, false, kStateFullyInstalled, false, true),
		      "locked added app at pinned gid skips EvaluateConfigChanges");
		CHECK(!shouldSkipLockedReconcile(
		          true, true, true, false, kStateFullyInstalled, false, false),
		      "locked added app NOT at pinned gid allows EvaluateConfigChanges (downgrade)");
		CHECK(!shouldSkipLockedReconcile(
		          true, true, true, false, kStateFullyInstalled, true, true),
		      "userConfigChanged=true bypasses lock skip");
		CHECK(!shouldSkipLockedReconcile(
		          true, true, true, false, kStateFullyInstalled | kStateFilesCorrupt, false, true),
		      "FilesCorrupt bypasses lock skip");
		CHECK(!shouldSkipLockedReconcile(
		          true, true, true, false, kStateUninstalled, false, true),
		      "Uninstalled bypasses lock skip");
		CHECK(!shouldSkipLockedReconcile(
		          false, true, true, false, kStateFullyInstalled, false, true),
		      "non-added app is never skipped");

		// Global AutoUpdateApps=false freezes unpinned added apps, not pinned ones.
		CHECK(shouldSkipLockedReconcile(
		          true, false, false, true, kStateFullyInstalled, false, false),
		      "unpinned added app skips reconcile when AutoUpdateApps is off");
		CHECK(!shouldSkipLockedReconcile(
		          true, false, true, true, kStateFullyInstalled, false, false),
		      "unlocked pinned app still runs reconcile even when AutoUpdateApps is off");

		// SetStateFlags suppression (e.g., 228980 shared-dep propagation).
		CHECK(shouldSuppressStateFlagUpdate(
		          true, true, true, false, kStateFullyInstalled,
		          kStateUpdateRequired, false, true),
		      "SetStateFlags blocks UpdateRequired propagation onto locked app at pin");
		CHECK(!shouldSuppressStateFlagUpdate(
		          true, true, true, false, kStateFullyInstalled,
		          kStateUpdateRequired | kStateFilesMissing, false, true),
		      "SetStateFlags never suppresses repair flags (FilesMissing)");
		CHECK(!shouldSuppressStateFlagUpdate(
		          true, true, true, false, kStateFullyInstalled,
		          kStateUpdateRequired | kStateFilesCorrupt, false, true),
		      "SetStateFlags never suppresses repair flags (FilesCorrupt)");
		CHECK(!shouldSuppressStateFlagUpdate(
		          true, true, true, false, kStateFullyInstalled,
		          kStateUpdateRequired, true, true),
		      "SetStateFlags allows UpdateRequired during userConfigChanged eval");
		CHECK(!shouldSuppressStateFlagUpdate(
		          true, true, true, false, kStateFullyInstalled,
		          kStateUpdateRequired, false, false),
		      "SetStateFlags allows UpdateRequired when locked app is not yet at pin");
		CHECK(shouldSuppressStateFlagUpdate(
		          true, false, false, true, kStateFullyInstalled,
		          kStateUpdateOptional, false, false),
		      "SetStateFlags blocks UpdateOptional for unpinned app when AutoUpdateApps is off");
	}

	// 16. shouldSuppressSpuriousBootDiff.
	{
		const InstalledDepot winInstalled[] = {{1030303, 7420806435975159877ULL, 1000}};
		const InstalledDepot linuxTarget[] = {{1030301, 5603727319263442347ULL, 1000}};
		const InstalledDepot winPatchTarget[] = {{1030303, 8888888888888888888ULL, 1100}};

		CHECK(shouldSuppressSpuriousBootDiff(
		          true, kStateFullyInstalled, false, false,
		          winInstalled, 1, nullptr, 0),
		      "empty target on fully installed added app is suppressed even outside boot window");
		CHECK(shouldSuppressSpuriousBootDiff(
		          true, kStateFullyInstalled, false, true,
		          winInstalled, 1, linuxTarget, 1),
		      "disjoint OS depot flip during boot compat window is suppressed");
		CHECK(!shouldSuppressSpuriousBootDiff(
		          true, kStateFullyInstalled, false, false,
		          winInstalled, 1, linuxTarget, 1),
		      "disjoint OS depot flip outside boot window is NOT suppressed");
		CHECK(!shouldSuppressSpuriousBootDiff(
		          true, kStateFullyInstalled, false, true,
		          winInstalled, 1, winPatchTarget, 1),
		      "real patch on same depot ID during boot window is NEVER suppressed");
		CHECK(!shouldSuppressSpuriousBootDiff(
		          true, kStateFullyInstalled, true, true,
		          winInstalled, 1, linuxTarget, 1),
		      "user-initiated config change is NEVER suppressed");
		CHECK(!shouldSuppressSpuriousBootDiff(
		          false, kStateFullyInstalled, false, true,
		          winInstalled, 1, nullptr, 0),
		      "non-added app is NEVER suppressed");
		CHECK(!shouldSuppressSpuriousBootDiff(
		          true, kStateFullyInstalled | kStateUninstalling, false, true,
		          winInstalled, 1, nullptr, 0),
		      "uninstalling app is NEVER suppressed");
	}

	// 17. depotsExactMatch & shouldClearStaleUpdateRequired.
	{
		const InstalledDepot a[] = {{101, 1000, 10}, {102, 2000, 20}};
		const InstalledDepot bReordered[] = {{102, 2000, 99}, {101, 1000, 88}};
		const InstalledDepot bDiffGid[] = {{101, 1000, 10}, {102, 2001, 20}};
		const InstalledDepot bShort[] = {{101, 1000, 10}};

		CHECK(depotsExactMatch(a, 2, bReordered, 2),
		      "depotsExactMatch matches reordered identical (depot, gid) sets");
		CHECK(!depotsExactMatch(a, 2, bDiffGid, 2),
		      "depotsExactMatch rejects differing manifest GID");
		CHECK(!depotsExactMatch(a, 2, bShort, 1),
		      "depotsExactMatch rejects differing count");
		CHECK(!depotsExactMatch(nullptr, 0, nullptr, 0),
		      "depotsExactMatch rejects empty sets");

		CHECK(shouldClearStaleUpdateRequired(
		          true, kStateFullyInstalled | kStateUpdateRequired, true, false),
		      "stale UpdateRequired on idle healthy added app with exactMatch is cleared");
		CHECK(!shouldClearStaleUpdateRequired(
		          true, kStateFullyInstalled | kStateUpdateRequired, true, true),
		      "UpdateRequired requested during this eval (e.g. shared depot) is NOT cleared");
		CHECK(!shouldClearStaleUpdateRequired(
		          true, kStateFullyInstalled | kStateUpdateRequired | kStateUpdateRunning, true, false),
		      "active UpdateRunning is NOT cleared");
		CHECK(!shouldClearStaleUpdateRequired(
		          true, kStateFullyInstalled | kStateUpdateRequired | kStateUpdateQueued, true, false),
		      "active UpdateQueued is NOT cleared");
		CHECK(!shouldClearStaleUpdateRequired(
		          true, kStateFullyInstalled | kStateUpdateRequired | kStateFilesMissing, true, false),
		      "FilesMissing is NOT cleared");
		CHECK(!shouldClearStaleUpdateRequired(
		          false, kStateFullyInstalled | kStateUpdateRequired, true, false),
		      "non-added app is NOT cleared");
	}

	// 18. resolvePinSizeFallback.
	{
		const InstalledDepot installed[] = {{2054971, 5555, 777777}};
		CHECK(resolvePinSizeFallback(std::optional<uint64_t>{999999}, installed, 1, 2054971, 5555, 123456) == 999999,
		      "resolvePinSizeFallback prefers cached ManifestStore size");
		CHECK(resolvePinSizeFallback(std::nullopt, installed, 1, 2054971, 5555, 123456) == 777777,
		      "resolvePinSizeFallback falls back to installed depot size when .manifest missing");
		CHECK(resolvePinSizeFallback(std::nullopt, installed, 1, 2054971, 6666, 123456) == 123456,
		      "resolvePinSizeFallback preserves current target size when neither store nor installed matches pin");
	}

	if (g_failures == 0) std::printf("\nall reconcilepin-scan checks passed\n");
	else                 std::printf("\n%d reconcilepin-scan check(s) FAILED\n", g_failures);
	return g_failures == 0 ? 0 : 1;
}
