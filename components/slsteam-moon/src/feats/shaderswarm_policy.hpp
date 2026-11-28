// SPDX-License-Identifier: AGPL-3.0-only
//
// Pure policy helpers for ShaderSwarm bucket lookup suppression.

#pragma once

#include <cstdint>
#include <cstring>

namespace ShaderSwarm
{
	// EResult::k_EResultOK returned by CShaderCacheManager::BYldGetBucketManifest
	// when a bucket lookup completes with no remote shader bucket available.
	inline constexpr std::int32_t kEResultOK = 1;

	// 24-byte output struct populated by CShaderCacheManager::BYldGetBucketManifest.
	// Callers zero-initialize all 24 bytes before calling; returning kEResultOK
	// with bucketId == 0 and manifestId == 0 makes Steam finish the query cleanly
	// without queueing a remote Shader Swarm depot update or retrying.
	struct BucketManifestOut
	{
		std::uint64_t bucketId;
		std::uint64_t manifestId;
		std::uint64_t depotSize;
	};
	static_assert(sizeof(BucketManifestOut) == 24);

	// Suppress remote Shader Swarm bucket lookups only for AdditionalApps that
	// do not have a native Steam license. Valve's CM rejects
	// ContentServerDirectory.GetManifestRequestCode#1 with AccessDenied (15)
	// for unowned shader depots (depotId == appId), and dynamic per-GPU/driver
	// shader manifests are not archived externally, causing an endless boot-time
	// empty-depot update loop ("Completed downloads" on every startup).
	// Natively owned apps and non-AdditionalApps keep Shader Pre-Caching intact,
	// and local shader compilation (shadercache/<appid>/) is unaffected.
	inline constexpr bool shouldSuppressBucketLookup(std::uint32_t appId,
	                                                 bool isAddedApp,
	                                                 bool hasNativeLicense) noexcept
	{
		return appId != 0 && isAddedApp && !hasNativeLicense;
	}

	inline void clearBucketManifestOut(BucketManifestOut* out) noexcept
	{
		if (out != nullptr)
		{
			std::memset(out, 0, sizeof(BucketManifestOut));
		}
	}
} // namespace ShaderSwarm
