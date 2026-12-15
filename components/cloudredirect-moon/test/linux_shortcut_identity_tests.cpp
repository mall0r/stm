#include "app_state.h"
#include "app_sync_settings.h"
#include "cli.h"
#include "json.h"
#include "shortcut_identity.h"
#include "shortcut_save_key.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Check(bool ok, const char* msg) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

struct TempDir {
    fs::path path;
    ~TempDir() {
        std::error_code ec;
        if (!path.empty()) fs::remove_all(path, ec);
    }
};

void WriteText(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

} // namespace

int main() {
    // 1. Normalization rules
    Check(ShortcutIdentity::NormalizeKey("Hollow Knight") == "hollow knight",
          "basic ASCII lowercasing");
    Check(ShortcutIdentity::NormalizeKey("  Hollow   Knight  ") == "hollow knight",
          "trim and collapse whitespace");
    Check(ShortcutIdentity::NormalizeKey("The Witcher 3: Wild Hunt") == "the witcher 3 wild hunt" &&
          ShortcutIdentity::NormalizeKey("The Witcher 3 - Wild Hunt") == "the witcher 3 wild hunt" &&
          ShortcutIdentity::NormalizeKey("The_Witcher_3___Wild_Hunt") == "the witcher 3 wild hunt",
          "colon, hyphen, underscore separators normalize identically");
    Check(ShortcutIdentity::NormalizeKey("Baldur's Gate 3") == "baldurs gate 3" &&
          ShortcutIdentity::NormalizeKey("Baldur\xE2\x80\x99s Gate 3") == "baldurs gate 3" &&
          ShortcutIdentity::NormalizeKey("Baldurs Gate 3") == "baldurs gate 3",
          "ASCII and curly apostrophes stripped");
    Check(ShortcutIdentity::NormalizeKey("Hades\xE2\x84\xA2") == "hades" &&
          ShortcutIdentity::NormalizeKey("DOOM\xC2\xAE Eternal\xC2\xA9") == "doom eternal",
          "trademark/copyright symbols stripped");
    Check(ShortcutIdentity::NormalizeKey("Cyberpunk\xE2\x80\x94""2077\xC2\xA0Phantom\xE2\x80\x93Liberty") ==
          "cyberpunk 2077 phantom liberty",
          "em-dash, en-dash, NBSP act as separators");
    Check(ShortcutIdentity::NormalizeKey("Elden Ring") != ShortcutIdentity::NormalizeKey("Elden Ring (Modded)") &&
          ShortcutIdentity::NormalizeKey("Elden Ring (Modded)") == "elden ring modded",
          "distinct editions/profiles stay distinct");
    Check(ShortcutIdentity::NormalizeKey("Pok\xC3\xA9mon") == "pok\xC3\xA9mon" &&
          ShortcutIdentity::NormalizeKey("POK\xC3\x89MON") == "pok\xC3\xA9mon" &&
          ShortcutIdentity::NormalizeKey("A\xC3\x87\xC3\x83O") == "a\xC3\xA7\xC3\xA3o",
          "Latin-1 accented uppercase folded deterministically");
    Check(ShortcutIdentity::NormalizeKey("\xE5\x8E\x9F\xE7\xA5\x9E") == "\xE5\x8E\x9F\xE7\xA5\x9E",
          "CJK UTF-8 preserved");
    Check(ShortcutIdentity::NormalizeKey("   ---:::'''???   ").empty(),
          "punctuation-only normalizes to empty");

    // 2. Deterministic SHA-256 Cloud ID derivation & range
    const uint32_t hkId = ShortcutIdentity::DeriveCloudIdFromName("Hollow Knight");
    const uint32_t witcherColon = ShortcutIdentity::DeriveCloudIdFromName("The Witcher 3: Wild Hunt");
    const uint32_t witcherDash = ShortcutIdentity::DeriveCloudIdFromName("The Witcher 3 - Wild Hunt");
    const uint32_t bg3 = ShortcutIdentity::DeriveCloudIdFromName("Baldur's Gate 3");
    const uint32_t pokemon = ShortcutIdentity::DeriveCloudIdFromName("POK\xC3\x89MON");
    // Pinned cross-language test vectors (must match Lumen's test_cloudgames.lua)
    Check(hkId == 4193870645u && witcherColon == 2799236251u &&
          bg3 == 2693681562u && pokemon == 2604673371u,
          "pinned SHA-256 cloud ID vectors match expected values");

    Check(ShortcutIdentity::IsValidCloudId(hkId) && hkId == ShortcutIdentity::DeriveCloudId("hollow knight"),
          "DeriveCloudIdFromName matches DeriveCloudId on normalized key");
    Check(witcherColon == witcherDash && ShortcutIdentity::IsValidCloudId(witcherColon),
          "punctuation variants derive identical cloud ID");
    Check(hkId != bg3 && hkId != witcherColon, "distinct games derive distinct IDs");
    Check(ShortcutIdentity::DeriveCloudId("") == 0 && ShortcutIdentity::DeriveCloudId(" leading") == 0 &&
          ShortcutIdentity::DeriveCloudId("double  space") == 0,
          "invalid keys return 0");
    Check(!ShortcutIdentity::IsValidCloudId(0) &&
          !ShortcutIdentity::IsValidCloudId(730) &&
          !ShortcutIdentity::IsValidCloudId(0x7FFFFFFFu) &&
          ShortcutIdentity::IsValidCloudId(0x80000000u) &&
          ShortcutIdentity::IsValidCloudId(0xFFFFFFFEu) &&
          !ShortcutIdentity::IsValidCloudId(0xFFFFFFFFu),
          "valid cloud ID bounds strictly 0x80000000..0xFFFFFFFE");

    // 3. AppSyncSettings::ReadShortcutConfig validation
    char tmp[] = "/tmp/stm-shortcut-identity-XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    TempDir td{fs::canonical(tmp)};
    const auto cfgDir = td.path / "config" / "CloudRedirect";
    const auto syncFolder = td.path / "cloud_folder";
    fs::create_directories(cfgDir);
    fs::create_directories(syncFolder);
    setenv("XDG_CONFIG_HOME", (td.path / "config").c_str(), 1);
    setenv("XDG_STATE_HOME", (td.path / "state").c_str(), 1);

    constexpr uint32_t acct = 77;
    constexpr uint32_t legacyApp = 0x90000001u;
    constexpr uint32_t portableApp = 0x90000002u;
    constexpr uint32_t linkedApp = 0x90000003u;
    constexpr uint32_t badSteamId = 0x90000004u;
    constexpr uint32_t badSentinelId = 0x90000005u;
    constexpr uint32_t badKeyMismatch = 0x90000006u;
    constexpr uint32_t badKeyNoCloudId = 0x90000007u;
    constexpr uint32_t badNameCtrl = 0x90000008u;

    Json::Value doc = Json::Object();
    Json::Value shortcutsByAcct = Json::Object();
    Json::Value acctShortcuts = Json::Object();
    auto& s = acctShortcuts.objVal;

    auto mkEntry = [](const char* path, uint32_t rev) {
        Json::Value e = Json::Object();
        e.objVal["enabled"].type = Json::Type::Bool;
        e.objVal["enabled"].boolVal = true;
        e.objVal["path"] = Json::String(path);
        e.objVal["revision"] = Json::Number(rev);
        return e;
    };

    s[std::to_string(legacyApp)] = mkEntry("/tmp/saves/legacy", 2);

    auto portable = mkEntry("/tmp/saves/hk", 4);
    portable.objVal["cloud_id"] = Json::Number(static_cast<double>(hkId));
    portable.objVal["cloud_key"] = Json::String("hollow knight");
    portable.objVal["cloud_name"] = Json::String("Hollow Knight");
    s[std::to_string(portableApp)] = std::move(portable);

    auto linked = mkEntry("/tmp/saves/linked", 1);
    linked.objVal["cloud_id"] = Json::Number(static_cast<double>(legacyApp));
    linked.objVal["cloud_name"] = Json::String("Legacy Game");
    s[std::to_string(linkedApp)] = std::move(linked);

    auto bad1 = mkEntry("/tmp/saves/bad1", 1);
    bad1.objVal["cloud_id"] = Json::Number(730);
    s[std::to_string(badSteamId)] = std::move(bad1);

    auto bad2 = mkEntry("/tmp/saves/bad2", 1);
    bad2.objVal["cloud_id"] = Json::Number(static_cast<double>(0xFFFFFFFFu));
    s[std::to_string(badSentinelId)] = std::move(bad2);

    auto bad3 = mkEntry("/tmp/saves/bad3", 1);
    bad3.objVal["cloud_id"] = Json::Number(static_cast<double>(hkId));
    bad3.objVal["cloud_key"] = Json::String("baldurs gate 3");
    s[std::to_string(badKeyMismatch)] = std::move(bad3);

    auto bad4 = mkEntry("/tmp/saves/bad4", 1);
    bad4.objVal["cloud_key"] = Json::String("hollow knight");
    s[std::to_string(badKeyNoCloudId)] = std::move(bad4);

    auto bad5 = mkEntry("/tmp/saves/bad5", 1);
    bad5.objVal["cloud_id"] = Json::Number(static_cast<double>(hkId));
    bad5.objVal["cloud_name"] = Json::String("Bad\nName");
    s[std::to_string(badNameCtrl)] = std::move(bad5);

    shortcutsByAcct.objVal[std::to_string(acct)] = std::move(acctShortcuts);
    doc.objVal["shortcuts"] = std::move(shortcutsByAcct);
    WriteText(cfgDir / "app-sync.json", Json::Stringify(doc));

    const auto cLegacy = AppSyncSettings::ReadShortcutConfig(acct, legacyApp);
    Check(cLegacy && cLegacy.cloudAppId == legacyApp && cLegacy.cloudKey.empty() && cLegacy.revision == 2,
          "legacy shortcut without cloud_id defaults to localAppId");

    const auto cPortable = AppSyncSettings::ReadShortcutConfig(acct, portableApp);
    Check(cPortable && cPortable.cloudAppId == hkId && cPortable.cloudKey == "hollow knight" &&
          cPortable.cloudName == "Hollow Knight" && cPortable.revision == 4,
          "portable shortcut reads cloud_id, cloud_key, cloud_name");

    const auto cLinked = AppSyncSettings::ReadShortcutConfig(acct, linkedApp);
    Check(cLinked && cLinked.cloudAppId == legacyApp && cLinked.cloudKey.empty() &&
          cLinked.cloudName == "Legacy Game",
          "explicit numeric link works without cloud_key");

    Check(!AppSyncSettings::ReadShortcutConfig(acct, badSteamId),
          "reject Steam store AppID as shortcut cloud_id");
    Check(!AppSyncSettings::ReadShortcutConfig(acct, badSentinelId),
          "reject kNoAppId sentinel 0xFFFFFFFF as shortcut cloud_id");
    Check(!AppSyncSettings::ReadShortcutConfig(acct, badKeyMismatch),
          "reject cloud_key that does not derive cloud_id");
    Check(!AppSyncSettings::ReadShortcutConfig(acct, badKeyNoCloudId),
          "reject cloud_key when cloud_id is omitted");
    Check(!AppSyncSettings::ReadShortcutConfig(acct, badNameCtrl),
          "reject control characters in cloud_name");

    // 4. CLI inspect-remote-shortcuts with folder provider
    Json::Value cfgJson = Json::Object();
    cfgJson.objVal["provider"] = Json::String("folder");
    cfgJson.objVal["sync_folder_path"] = Json::String(syncFolder.string());
    WriteText(cfgDir / "config.json", Json::Stringify(cfgJson));

    // Seed one portable shortcut state and one legacy shortcut state in syncFolder
    const std::string sha = "0123456789abcdef0123456789abcdef01234567";
    const auto makeShortcutState = [&](uint32_t cloudApp, uint64_t cn,
                                       const std::string& key, const std::string& name) {
        Json::Value root = Json::Object();
        root.objVal["shortcut_alias"] = Json::String(ShortcutSaveKey::Alias(acct, cloudApp));
        root.objVal["shortcut_relative_paths"].type = Json::Type::Bool;
        root.objVal["shortcut_relative_paths"].boolVal = true;
        if (!key.empty()) root.objVal["shortcut_key"] = Json::String(key);
        if (!name.empty()) root.objVal["shortcut_name"] = Json::String(name);
        root.objVal["v"] = Json::Number(2);
        root.objVal["cn"] = Json::Number(static_cast<double>(cn));
        root.objVal["build_id"] = Json::Number(0);
        Json::Value file = Json::Object();
        file.objVal["sha"] = Json::String(sha);
        file.objVal["ts"] = Json::Number(1700000000);
        file.objVal["size"] = Json::Number(420);
        Json::Value files = Json::Object();
        files.objVal["slot1.sav"] = std::move(file);
        root.objVal["files"] = std::move(files);
        return Json::Stringify(root);
    };

    WriteText(syncFolder / std::to_string(acct) / std::to_string(hkId) / "state.cloudredirect",
              makeShortcutState(hkId, 7, "hollow knight", "Hollow Knight"));
    WriteText(syncFolder / std::to_string(acct) / std::to_string(legacyApp) / "state.cloudredirect",
              makeShortcutState(legacyApp, 3, "", ""));

    const auto cliRaw = CloudRedirectCli::CmdInspectRemoteShortcuts(
        "folder", std::to_string(acct),
        {std::to_string(hkId), std::to_string(legacyApp), "730", "4294967295"});
    Json::Value parsed;
    Check(Json::ParseStrict(cliRaw, parsed) && parsed["success"].boolean() &&
          parsed["shortcuts"].type == Json::Type::Array && parsed["shortcuts"].arrVal.size() == 2,
          "CLI inspect-remote-shortcuts filters non-shortcut IDs and returns both shortcut records");
    if (parsed["shortcuts"].arrVal.size() == 2) {
        const auto& first = parsed["shortcuts"].arrVal[0];
        const auto& second = parsed["shortcuts"].arrVal[1];
        Check(static_cast<uint32_t>(first["app_id"].integer()) == hkId &&
              first["valid"].boolean() && !first["legacy"].boolean() &&
              first["shortcut_name"].str() == "Hollow Knight" &&
              first["shortcut_key"].str() == "hollow knight" &&
              first["cn"].integer() == 7 && first["files"].integer() == 1 && first["size"].integer() == 420,
              "CLI returns portable shortcut metadata accurately");
        Check(static_cast<uint32_t>(second["app_id"].integer()) == legacyApp &&
              second["valid"].boolean() && second["legacy"].boolean() &&
              second["shortcut_name"].str().empty() && second["cn"].integer() == 3 &&
              second["files"].integer() == 1 && second["size"].integer() == 420,
              "CLI returns legacy shortcut metadata accurately");
    }

    if (!g_failures) std::puts("linux_shortcut_identity_tests: PASS");
    return g_failures ? 1 : 0;
}
