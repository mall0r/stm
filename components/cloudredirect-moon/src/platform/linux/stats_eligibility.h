#pragma once
#include "protobuf.h"

namespace StatsEligibility {
// 0 = official passthrough. Nonzero = account/license generation. Only Steam
// hook threads may refresh; background workers only consult cached evidence.
uint64_t Epoch(uint32_t appId, bool refresh = false);
uint64_t RequestEpoch(const std::vector<PB::Field>& fields, bool legacy, uint32_t& appId);
bool IsLocalApp(uint32_t appId);
// True when SLSsteam observed a real native license on the active Steam account.
// Thread-safe and never calls into Steam; returns false when SLSsteam is absent.
bool HasNativeLicense(uint32_t appId);
std::vector<uint8_t> FilterLastPlayed(const std::vector<uint8_t>& body);
}
