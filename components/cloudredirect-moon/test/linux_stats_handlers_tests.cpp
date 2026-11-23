#include "stats_handlers.h"
#include "stats_store.h"
#include "metadata_sync.h"
#include "protobuf.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <unistd.h>

namespace fs = std::filesystem;

static int g_failures = 0;
static void Check(bool cond, const char* label) {
    std::printf("%s: %s\n", cond ? "ok" : "FAIL", label);
    if (!cond) ++g_failures;
}

static std::vector<PB::Field> MakeGetUserStatsReq(uint32_t appId, uint32_t clientCrc) {
    PB::Writer w;
    w.WriteVarint(1, 76561198000000001ULL);
    w.WriteVarint(2, appId);
    if (clientCrc != 0) w.WriteVarint(4, clientCrc);
    return PB::Parse(w.Data().data(), w.Size());
}

int main() {
    fs::path tmp = fs::temp_directory_path() /
        ("cr_stats_handlers_test_" + std::to_string(getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp / "storage");
    fs::create_directories(tmp / "steam");

    StatsStore::ResetForTesting();
    StatsStore::SetAccountIdProvider([]() -> uint32_t { return 39734273; });
    StatsStore::SetNamespacePredicate([](uint32_t id) { return id == 12345; });
    StatsStore::SetEligibilityPredicate([](uint32_t id) { return id == 12345; });
    StatsStore::Init((tmp / "storage").string(), (tmp / "steam").string());
    StatsStore::SeedApps({12345});

    StatsHandlers::SetNamespacePredicate([](uint32_t id) { return id == 12345; });
    StatsHandlers::Init();
    MetadataSync::syncAchievements = true;

    // 1. Missing schema -> MUST return empty body (passthrough so Steam/SLSsteam fetches schema).
    {
        auto req = MakeGetUserStatsReq(12345, 0);
        auto res = StatsHandlers::HandleGetUserStats(12345, req);
        Check(res.body.Size() == 0, "missing schema passes through instead of swallowing RPC");
    }

    // 2. Missing schema even when cloud stats/achievements exist -> still passthrough.
    {
        StatsStore::SetAchievement(12345, 1, 2, 1700000123);
        auto req = MakeGetUserStatsReq(12345, 0);
        auto res = StatsHandlers::HandleGetUserStats(12345, req);
        Check(res.body.Size() == 0, "missing schema with unlocks still passes through");
    }

    // 3. Schema present, 0 unlocks (crcStats == 0), clientCrc == 0 -> sends schema (not crc-only no-op).
    {
        StatsStore::ResetStats(12345);
        const uint8_t fakeSchema[] = {0x00, '1', '2', '3', '4', '5', 0x00, 0x08};
        StatsStore::SetSchema(12345, fakeSchema, sizeof(fakeSchema));
        auto req = MakeGetUserStatsReq(12345, 0);
        auto res = StatsHandlers::HandleGetUserStats(12345, req);
        auto fields = PB::Parse(res.body.Data().data(), res.body.Size());
        auto* schemaField = PB::FindField(fields, 3);
        Check(schemaField != nullptr && schemaField->dataLen == sizeof(fakeSchema),
              "clientCrc==0 with schema and 0 unlocks still delivers schema");
    }

    // 4. Schema + achievement block without matching stat entry -> reconciles stat bitmask + unlock time.
    {
        uint32_t crc = StatsStore::SetAchievement(12345, 7, 3, 1700000456);
        Check(crc != 0, "SetAchievement produces non-zero crc");

        auto req = MakeGetUserStatsReq(12345, 0);
        auto res = StatsHandlers::HandleGetUserStats(12345, req);
        auto fields = PB::Parse(res.body.Data().data(), res.body.Size());
        auto* crcField = PB::FindField(fields, 2);
        auto* schemaField = PB::FindField(fields, 3);
        auto* statField = PB::FindField(fields, 4);
        Check(crcField != nullptr && crcField->varintVal == crc, "response carries authoritative crc");
        Check(schemaField != nullptr && schemaField->dataLen > 0, "response carries schema");
        Check(statField != nullptr && statField->wireType == PB::LengthDelimited,
              "reconciled achievement stat entry is emitted");

        bool gotBitMask = false;
        bool gotUnlockTime = false;
        if (statField) {
            auto sub = PB::Parse(statField->data, statField->dataLen);
            auto* sid = PB::FindField(sub, 1);
            auto* sval = PB::FindField(sub, 2);
            auto* unlock = PB::FindField(sub, 3);
            if (sid && sval && sid->varintVal == 7 && (sval->varintVal & (1u << 3)) != 0)
                gotBitMask = true;
            if (unlock && unlock->wireType == PB::LengthDelimited) {
                auto uSub = PB::Parse(unlock->data, unlock->dataLen);
                auto* bit = PB::FindField(uSub, 1);
                auto* ts = PB::FindField(uSub, 2);
                if (bit && ts && bit->varintVal == 3 && ts->varintVal == 1700000456u)
                    gotUnlockTime = true;
            }
        }
        Check(gotBitMask, "reconciled stat_value contains achievement bit");
        Check(gotUnlockTime, "stat entry carries unlock_time for unlocked bit");

        // 5. Client already matches non-zero crc -> crc-only no-op (no schema resent).
        auto syncReq = MakeGetUserStatsReq(12345, crc);
        auto syncRes = StatsHandlers::HandleGetUserStats(12345, syncReq);
        auto syncFields = PB::Parse(syncRes.body.Data().data(), syncRes.body.Size());
        Check(PB::FindField(syncFields, 2) != nullptr &&
              PB::FindField(syncFields, 2)->varintVal == crc &&
              PB::FindField(syncFields, 3) == nullptr,
              "matching non-zero clientCrc returns crc-only no-op");
    }

    fs::remove_all(tmp);
    return g_failures ? 1 : 0;
}
