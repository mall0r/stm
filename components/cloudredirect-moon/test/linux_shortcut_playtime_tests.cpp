#include "json.h"
#include "metadata_sync.h"
#include "shortcut_playtime.h"
#include "stats_handlers.h"
#include "stats_store.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace fs = std::filesystem;
using Blob = std::unordered_map<uint32_t, std::string>;
static constexpr uint32_t start = 1790000000, first = 0x877fdb9b, second = 0xd1a1ef89;
static constexpr uint32_t portable = 4193870645u; // pinned save vector for Hollow Knight
static int failures;

static void Check(bool ok, const char* label) {
    std::printf("%s: %s\n", ok ? "ok" : "FAIL", label);
    if (!ok) ++failures;
}

static void Shortcuts(const fs::path& dir, const std::map<uint32_t, std::string>& shortcuts,
                      uint32_t last = 0, bool complete = true) {
    fs::create_directories(dir);
    std::ofstream out(dir / "shortcuts.vdf", std::ios::binary);
    auto key = [&](char type, const std::string& name) { out << type << name << '\0'; };
    auto number = [&](const char* name, uint32_t value) {
        key(2, name);
        for (int i = 0; i < 4; ++i) out.put(static_cast<char>(value >> (8 * i)));
    };
    key(0, "shortcuts");
    int n = 0;
    for (const auto& [id, name] : shortcuts) {
        key(0, std::to_string(n++));
        key(1, "AppName"); out << name << '\0';
        number("appid", id);
        number("LastPlayTime", last);
        key(0, "tags"); number("appid", 0x80000003); out.put(8);
        out.put(8);
    }
    out.put(8);
    if (complete) out.put(8);
}

static void Native(const fs::path& dir, uint32_t id, uint32_t minutes, bool negative = true) {
    std::ofstream out(dir / "localconfig.vdf");
    out << "\"UserLocalConfigStore\"\n{\n\"Software\"\n{\n\"Valve\"\n{\n\"Steam\"\n{\n"
        << (negative ? "\"apps\"" : "\"Apps\"") << "\n{\n\""
        << (negative ? std::to_string(static_cast<int32_t>(id)) : std::to_string(id)) << "\"\n{\n"
        << "\"Playtime\" \"" << minutes << "\"\n\"Playtime2wks\" \"" << minutes << "\"\n"
        << "\"nested\"\n{\n\"Playtime\" \"9000\"\n}\n}\n"
        << "\"440\"\n{\n\"Playtime\" \"999\"\n}\n"
        << "\"-2147483645\"\n{\n\"Playtime\" \"777\"\n}\n}\n}\n}\n}\n}\n";
}

static std::vector<uint32_t> Playing(uint32_t id = 0, uint32_t observedAccount = 77) {
    PB::Writer message;
    if (id) {
        PB::Writer game;
        game.WriteFixed64(2, (uint64_t(id) << 32) | 0x02000000u);
        message.WriteSubmessage(1, game);
    }
    message.WriteVarint(2, 1);
    return StatsHandlers::ObserveGamesPlayed(message.Data().data(), message.Size(), observedAccount);
}

int main() {
    char tmp[] = "/tmp/stm-shortcut-playtime-XXXXXX";
    if (!mkdtemp(tmp)) return 2;
    const fs::path root(tmp);
    const auto a = root / "a", b = root / "b";
    const auto dirA = a / "steam/userdata/77/config", dirB = b / "steam/userdata/77/config";
    const auto config = root / "config/CloudRedirect";
    fs::create_directories(config);
    setenv("HOME", tmp, 1);
    setenv("XDG_CONFIG_HOME", (root / "config").c_str(), 1);
    std::atomic<uint32_t> account{77};
    std::mutex mutex;
    std::condition_variable updated;
    std::map<uint32_t, Blob> cloud;
    size_t pushes = 0;
    StatsStore::SetCloudProvider([&](uint32_t acct, Blob& out) {
        std::lock_guard lock(mutex);
        out = cloud[acct];
        return true;
    }, [&](uint32_t acct, const Blob& all) {
        std::lock_guard lock(mutex);
        auto& remote = cloud[acct];
        for (const auto& [id, data] : all) remote[id] = StatsStore::MergeAppStatsJson(remote[id], data);
        ++pushes;
        updated.notify_all();
    });
    auto expect = [&](size_t count, uint32_t total, const char* label) {
        std::unique_lock lock(mutex);
        updated.wait_for(lock, std::chrono::seconds(3), [&] { return pushes >= count; });
        const auto entry = Json::Parse(cloud[77][portable]);
        Check(pushes == count && entry["shortcut_key"].str() == "hollow knight" &&
              entry["playtime"]["minutes_forever"].integer() == total &&
              !entry["achievements"].size() && !entry["stats"].size(), label);
    };
    auto boot = [&](const fs::path& machine) {
        StatsStore::ResetForTesting();
        StatsStore::Init((machine / "cr").string(), (machine / "steam").string());
        StatsStore::SeedApps({}); // no managed Steam games and no save folders required
    };
    const auto counter = ShortcutPlaytime::CounterKey("machine-one", 77, first);
    Check(counter == ShortcutPlaytime::CounterKey("machine-one", 77, first) &&
          counter != ShortcutPlaytime::CounterKey("machine-two", 77, first) &&
          counter != ShortcutPlaytime::CounterKey("machine-one", 78, first),
          "the same shortcut ID on two machines or accounts has independent stable counters");
    MetadataSync::syncAchievements = true;
    MetadataSync::syncPlaytime = true;
    StatsStore::SetClockForTesting(start);
    StatsStore::SetAccountIdProvider([&] { return account.load(); });
    StatsStore::SetNamespacePredicate([](uint32_t) { return false; });
    StatsStore::SetEligibilityPredicate([](uint32_t) { return false; });
    Shortcuts(dirA, {{first, "  Hollow-Knight™ "}}, start - 100);
    Native(dirA, first, 120);
    boot(a);
    expect(1, 120, "signed localconfig import goes to the portable save ID");
    Check(fs::exists(a / "cr/stats/77/4193870645.json") &&
          !fs::exists(a / "cr/stats/77/2273303451.json"), "no local AppID in the archive path");
    Check(!StatsStore::StartSession(440, 77) && !StatsStore::StartSession(0x80000003, 77) &&
          !StatsStore::StartSession(portable, 77), "official, nested and unregistered IDs are ineligible");
    Check(StatsStore::GetTrackedApps().empty() && StatsHandlers::HandleGetLastPlayedTimes({}).body.Size() == 0,
          "never echo the aggregate into Steam's native local counter");

    Shortcuts(dirB, {{second, "HOLLOW KNIGHT"}, {portable, "A different game"}});
    boot(b);
    uint32_t minutes = 0, last = 0;
    Check(StatsStore::GetShortcutPlaytime(77, second, minutes, last) && minutes == 120 && last == start - 100,
          "a different local shortcut with the same name receives the history before its first launch");
    Check(!StatsStore::GetShortcutPlaytime(77, portable, minutes, last) &&
          !StatsStore::GetShortcutPlaytime(78, second, minutes, last), "local/portable collisions and other accounts stay isolated");
    Native(dirB, second, 30, false);
    StatsStore::RefreshShortcutPlaytime();
    expect(2, 150, "unsigned spelling adds only the second PC's local counter");
    for (int i = 0; i < 3; ++i) StatsStore::RefreshFromCloud({});
    boot(b);
    Check(StatsStore::GetPlaytime(second).minutesForever == 150 &&
          StatsStore::GetPlaytime(second).perDevice.size() == 2, "restart and repeated pulls are idempotent");

    Playing(second, 78);
    Check(Playing().empty(), "a different live login cannot start a timer under the boot account");
    Playing(second, 0);
    Check(Playing().empty(), "an unknown live login cannot start a shortcut timer");
    Playing(second);
    StatsStore::SetClockForTesting(start + 90);
    Shortcuts(dirB, {{second, "HOLLOW KNIGHT"}}, 0, false);
    StatsStore::RefreshShortcutPlaytime();
    Check(!StatsStore::StartSession(second, 77) && !StatsStore::GetShortcutPlaytime(77, second, minutes, last),
          "an incomplete rewrite cannot authorize new sessions or UI reads");
    Shortcuts(dirB, {{second, "HOLLOW KNIGHT"}});
    StatsStore::RefreshShortcutPlaytime();
    Playing(second);
    StatsStore::SetClockForTesting(start + 180);
    Check(Playing() == std::vector<uint32_t>{second}, "GamesPlayed fixed64 shortcut ended once");
    expect(3, 153, "a three-minute session survives a transient shortcut index rewrite");
    Native(dirB, second, 33);
    StatsStore::RefreshShortcutPlaytime();
    Playing(second);
    StatsStore::SetClockForTesting(start + 300);
    Native(dirB, second, 35);
    StatsStore::RefreshShortcutPlaytime();
    expect(4, 155, "native flush may arrive before the end message");
    Playing();
    expect(5, 155, "neither early nor late native flush counts a session twice");
    boot(a);
    Check(StatsStore::GetPlaytime(first).minutesForever == 155, "the first PC gets the combined total back");
    Native(dirA, first, 125);
    StatsStore::RefreshShortcutPlaytime();
    expect(6, 160, "offline minutes after a remote merge still count");

    std::ofstream(config / "app-sync.json") << "{\"shortcuts\":{\"77\":{\"" << second << "\":"
        R"({"cloud_id":4193870645,"cloud_key":"hollow knight","cloud_name":"Hollow Knight","enabled":false,"steam_disabled":true}}}})";
    Shortcuts(dirB, {{second, "My renamed shortcut"}});
    boot(b);
    Check(StatsStore::GetPlaytime(second).minutesForever == 160,
          "a linked cloud name overrides a local rename independently of save toggles");
    Shortcuts(dirB, {{second, "Alias"}, {first, "Hollow Knight"}});
    StatsStore::RefreshShortcutPlaytime();
    Check(!StatsStore::StartSession(second, 77) && !StatsStore::StartSession(first, 77), "ambiguous local names fail closed");
    Shortcuts(dirB, {{second, "Alias"}}, 0, false);
    StatsStore::RefreshShortcutPlaytime();
    Check(!StatsStore::StartSession(second, 77), "a truncated index cannot authorize an entry");
    Shortcuts(dirB, {{second, "Alias"}});
    StatsStore::RefreshShortcutPlaytime();
    Playing(second);
    StatsStore::SetClockForTesting(start + 360);
    account = 78;
    Check(StatsStore::ResetForAccountSwitch(78), "switch drains the old session");
    expect(7, 161, "outgoing minutes are pushed under the old account");
    StatsStore::SeedApps({});
    Check(!StatsStore::GetShortcutPlaytime(77, second, minutes, last) &&
          !StatsStore::StartSession(second, 78), "account switch clears the local mapping");
    Playing();
    account = 77;
    MetadataSync::syncPlaytime = false;
    boot(b);
    Playing(second);
    Check(Playing().empty() && !StatsStore::GetShortcutPlaytime(77, second, minutes, last),
          "achievements-only mode neither imports nor reports shortcut playtime");

    const std::string left = R"({"shortcut_key":"portable game 145625","playtime":{"per_device":{"alpha":{"linux":15}}}})";
    const std::string right = R"({"shortcut_key":"portable game 151669","playtime":{"per_device":{"beta":{"linux":7}}}})";
    const auto collision = ShortcutIdentity::DeriveCloudId("portable game 145625");
    Check(collision == ShortcutIdentity::DeriveCloudId("portable game 151669") &&
          StatsStore::MergeAppStatsJson(left, right) == left && StatsStore::MergeAppStatsJson("{}", right) == "{}",
          "a real 31-bit hash collision or unkeyed legacy entry cannot be overwritten");
    {
        std::lock_guard lock(mutex);
        Check(pushes == 7 && cloud[78].empty() && cloud[77].size() == 1, "no unrelated uploads or account leakage");
        cloud[77][collision] = left;
    }
    MetadataSync::syncPlaytime = true;
    boot(b);
    {
        std::lock_guard lock(mutex);
        auto& game = cloud[77][portable];
        game = StatsStore::MergeAppStatsJson(game,
            R"({"shortcut_key":"hollow knight","playtime":{"last_played":1790000500,"per_device":{"another-pc":{"linux":40}}}})");
    }
    StatsStore::RefreshFromCloud({});
    Check(StatsStore::GetShortcutPlaytime(77, second, minutes, last) && minutes == 201 && last == start + 500,
          "a remote session reaches the open page on the next account poll, without a restart");
    StatsStore::RefreshFromCloud({});
    Check(StatsStore::GetPlaytime(second).minutesForever == 201, "a repeated remote update is not another session");
    Shortcuts(dirA, {{first, "Portable Game 151669"}});
    boot(a);
    Check(!StatsStore::StartSession(first, 77) && !StatsStore::GetPlaytime(first).minutesForever,
          "different normalized key in remote slot blocks delivery and capture");
    StatsStore::SetCloudProvider({}, {});
    StatsStore::ResetForTesting();
    fs::remove_all(root);
    return failures ? 1 : 0;
}
