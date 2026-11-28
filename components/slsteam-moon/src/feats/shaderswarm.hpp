// SPDX-License-Identifier: AGPL-3.0-only
//
// ShaderSwarm — suppresses remote pre-cached Shader Swarm bucket lookups for
// unowned AdditionalApps by detouring CShaderCacheManager::BYldGetBucketManifest.

#pragma once

#include "shaderswarm_policy.hpp"

namespace ShaderSwarm
{
	// Install the optional CShaderCacheManager::BYldGetBucketManifest detour.
	// Degrades to a safe no-op when the optional locator did not resolve.
	bool setup();

	// Tear the detour down (called from Hooks::remove).
	void remove();
} // namespace ShaderSwarm
