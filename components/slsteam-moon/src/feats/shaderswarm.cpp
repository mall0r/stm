// SPDX-License-Identifier: AGPL-3.0-only
//
// See shaderswarm.hpp and shaderswarm_policy.hpp for the design.

#include "shaderswarm.hpp"

#include "../config.hpp"
#include "../globals.hpp"
#include "../log.hpp"
#include "../patterns.hpp"
#include "stats_policy.hpp"

#include "libmem/libmem.h"

#include <cstdint>

namespace
{
	using GetBucketManifestFn_t = std::int32_t (*)(
		void* mgr,
		std::uint32_t appId,
		const char* gpuDesc,
		const char* driverDesc,
		ShaderSwarm::BucketManifestOut* out);

	GetBucketManifestFn_t g_orig = nullptr;
	lm_address_t          g_addr = LM_ADDRESS_BAD;
	lm_address_t          g_tramp = LM_ADDRESS_BAD;
	lm_size_t             g_size = 0;

	std::int32_t hkGetBucketManifest(void* mgr,
	                                 std::uint32_t appId,
	                                 const char* gpuDesc,
	                                 const char* driverDesc,
	                                 ShaderSwarm::BucketManifestOut* out)
	{
		bool suppress = false;
		try
		{
			if (appId != 0)
			{
				const bool isAdded = g_config.isAddedAppId(appId);
				const bool hasNative = isAdded && StatsPolicy::hasNativeLicense(appId);
				suppress = ShaderSwarm::shouldSuppressBucketLookup(appId, isAdded, hasNative);
			}
		}
		catch (...)
		{
			suppress = false;
		}

		if (suppress)
		{
			ShaderSwarm::clearBucketManifestOut(out);
			try
			{
				if (g_pLog)
				{
					g_pLog->infoOnce(
						"ShaderSwarm: suppressing remote bucket lookup for AdditionalApp %u\n",
						appId);
				}
			}
			catch (...)
			{
			}
			return ShaderSwarm::kEResultOK;
		}

		return g_orig(mgr, appId, gpuDesc, driverDesc, out);
	}
} // namespace

namespace ShaderSwarm
{
	bool setup()
	{
		if (g_orig != nullptr)
			return true;

		const auto& pat = Patterns::CShaderCacheManager::BYldGetBucketManifest;
		if (pat.address == LM_ADDRESS_BAD || pat.address == 0)
		{
			if (g_pLog)
			{
				g_pLog->info("%s", "ShaderSwarm: BYldGetBucketManifest not located; "
				                   "remote shader bucket suppression disabled\n");
			}
			return false;
		}

		g_addr = pat.address;
		g_size = LM_HookCode(
			g_addr,
			reinterpret_cast<lm_address_t>(&hkGetBucketManifest),
			&g_tramp);
		if (!g_size || g_tramp == LM_ADDRESS_BAD)
		{
			if (g_pLog)
			{
				g_pLog->warn("ShaderSwarm: failed to hook BYldGetBucketManifest at %p\n",
				             reinterpret_cast<void*>(g_addr));
			}
			g_addr = LM_ADDRESS_BAD;
			g_tramp = LM_ADDRESS_BAD;
			g_size = 0;
			g_orig = nullptr;
			return false;
		}

		g_orig = reinterpret_cast<GetBucketManifestFn_t>(g_tramp);
		if (g_pLog)
		{
			g_pLog->info("ShaderSwarm: hooked CShaderCacheManager::BYldGetBucketManifest at %p\n",
			             reinterpret_cast<void*>(g_addr));
		}
		return true;
	}

	void remove()
	{
		if (g_size && g_addr != LM_ADDRESS_BAD && g_tramp != LM_ADDRESS_BAD)
		{
			LM_UnhookCode(g_addr, g_tramp, g_size);
		}
		g_orig = nullptr;
		g_addr = LM_ADDRESS_BAD;
		g_tramp = LM_ADDRESS_BAD;
		g_size = 0;
	}
} // namespace ShaderSwarm
