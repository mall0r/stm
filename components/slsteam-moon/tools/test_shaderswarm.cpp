// SPDX-License-Identifier: AGPL-3.0-only
//
// Standalone unit test for ShaderSwarm::shouldSuppressBucketLookup and
// BucketManifestOut clearing behavior.

#include "feats/shaderswarm_policy.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string_view>

namespace
{
	int failures = 0;

	void expect(bool condition, std::string_view message)
	{
		if (condition)
			return;
		std::cerr << "FAIL: " << message << '\n';
		++failures;
	}
} // namespace

int main()
{
	// EResult::k_EResultOK contract.
	expect(ShaderSwarm::kEResultOK == 1, "kEResultOK must be 1");

	// Struct layout contract (matches CShaderCacheManager::BYldGetBucketManifest).
	expect(sizeof(ShaderSwarm::BucketManifestOut) == 24,
	       "BucketManifestOut must be 24 bytes");
	expect(offsetof(ShaderSwarm::BucketManifestOut, bucketId) == 0,
	       "bucketId offset must be 0");
	expect(offsetof(ShaderSwarm::BucketManifestOut, manifestId) == 8,
	       "manifestId offset must be 8");
	expect(offsetof(ShaderSwarm::BucketManifestOut, depotSize) == 16,
	       "depotSize offset must be 16");

	// Policy truth table.
	expect(ShaderSwarm::shouldSuppressBucketLookup(2054970, true, false),
	       "unowned AdditionalApp (DD2) must suppress remote shader bucket lookup");
	expect(!ShaderSwarm::shouldSuppressBucketLookup(2054970, true, true),
	       "natively owned app also listed in AdditionalApps must NOT be suppressed");
	expect(!ShaderSwarm::shouldSuppressBucketLookup(582010, false, false),
	       "non-AdditionalApp (MHW) must NOT be suppressed even before license observation");
	expect(!ShaderSwarm::shouldSuppressBucketLookup(582010, false, true),
	       "natively owned non-AdditionalApp must NOT be suppressed");
	expect(!ShaderSwarm::shouldSuppressBucketLookup(0, true, false),
	       "invalid appId 0 must NOT be suppressed");

	// Output clearing helper.
	ShaderSwarm::BucketManifestOut out{0x1122334455667788ULL,
	                                   0x99AABBCCDDEEFF00ULL,
	                                   0x123456789ABCDEF0ULL};
	ShaderSwarm::clearBucketManifestOut(&out);
	expect(out.bucketId == 0 && out.manifestId == 0 && out.depotSize == 0,
	       "clearBucketManifestOut must zero all 24 bytes");

	// Null pointer safety.
	ShaderSwarm::clearBucketManifestOut(nullptr);

	if (failures != 0)
	{
		std::cerr << failures << " test(s) failed\n";
		return 1;
	}
	std::cout << "ShaderSwarm policy tests passed\n";
	return 0;
}
