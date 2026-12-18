#include "app_state.h"
#include "cloud_storage.h"
#include "json.h"
#include "native_shortcut_cloud.h"
#include "shortcut_save_key.h"

#include <cstdio>
#include <string_view>
#include <unordered_map>

class MemoryProvider final : public ICloudProvider {
public:
    std::unordered_map<std::string, std::string> data;
    bool fail = false;
    int writes = 0;
    int deletes = 0;
    const char* Name() const override { return "test"; }
    bool Init(const std::string&) override { return true; }
    void Shutdown() override {}
    bool IsAuthenticated() const override { return true; }
    bool Upload(const std::string& name, const uint8_t* bytes, size_t size) override {
        ++writes;
        data[name].assign(reinterpret_cast<const char*>(bytes), size);
        return true;
    }
    bool Download(const std::string& name, std::vector<uint8_t>& bytes) override {
        const auto it = data.find(name);
        if (fail || it == data.end()) return false;
        bytes.assign(it->second.begin(), it->second.end());
        return true;
    }
    bool Remove(const std::string& name) override { ++deletes; return data.erase(name) != 0; }
    ExistsStatus CheckExists(const std::string& name) override {
        if (fail) return ExistsStatus::Error;
        return data.contains(name) ? ExistsStatus::Exists : ExistsStatus::Missing;
    }
    std::vector<FileInfo> List(const std::string&) override { return {}; }
};

int main() {
    constexpr uint32_t account = 77;
    constexpr uint32_t app = 0xf0000001u;
    int failures = 0;
    const auto check = [&](bool value, const char* description) {
        if (!value) {
            std::fprintf(stderr, "FAIL: %s\n", description);
            ++failures;
        }
    };
    const auto prefix = ShortcutSaveKey::Alias(account, app) + '/';
    check(prefix == ".stm-shortcut-cloud/77/4026531841/", "stable decimal internal key");
    using ShortcutSaveKey::FromSteam;
    const ShortcutSaveKey::SteamPath home{ShortcutSaveKey::NativeToken, "Games/Title/Saves"};
    const ShortcutSaveKey::SteamPath xdg{ShortcutSaveKey::DataToken, "Other Title, Same Game/My Saves"};
    check(FromSteam(account, app, home, "%LinuxHome%Games/Title/Saves/profiles/Save 1.sav") ==
          FromSteam(account, app, xdg, "%LinuxXdgDataHome%Other Title, Same Game/My Saves/profiles/Save 1.sav") &&
          FromSteam(account, app, xdg, "Other Title, Same Game/My Saves/profiles/Save 1.sav") == prefix + "profiles/Save 1.sav",
          "different machines' physical directories map to the same save-relative key");
    check(FromSteam(account, app, home, "%LinuxHome%Games/Title/Saves/../credentials").empty() &&
          FromSteam(account, app, home, "%LinuxXdgDataHome%Games/Title/Saves/Save.sav").empty() &&
          FromSteam(account, app, home, "%LinuxHome%Games/Title/SavesElsewhere/Save.sav").empty() &&
          FromSteam(account, app, {}, "%LinuxHome%Games/Title/Saves/Save.sav").empty(),
          "no implicit rule, traversal, adjacent folder or token substitution");
    check(ShortcutSaveKey::Contains(account, app, prefix + "profiles/Save 1.sav"), "accept a save under the alias");
    for (std::string_view suffix : {"", "/x", "slot/", "../outside.sav", "slot/./x", "slot//x", "slot\\x",
                                   "slot?test", "slot#fragment", "%252E", "before\nafter"}) {
        check(!ShortcutSaveKey::Contains(account, app, prefix + std::string(suffix)), "reject ambiguous key");
    }
    check(!ShortcutSaveKey::Contains(account, app, "manual/slot.sav"), "exclude legacy helper keys");
    check(!ShortcutSaveKey::Contains(78, app, prefix + "slot.sav"), "exclude another account");
    check(!ShortcutSaveKey::Contains(account, app + 1, prefix + "slot.sav"), "exclude another shortcut");
    check(!ShortcutSaveKey::Contains(account, app, ".stm-shortcut-cloud/077/4026531841/save"), "require a canonical alias");
    check(!NativeShortcutCloud::TryActivate(), "startup does not report success without the native transport");
    check(!NativeShortcutCloud::CanShowProperties(account, app) && !NativeShortcutCloud::Authorize(account, app).token,
          "never redirect before native hooks are published");
    check(!NativeShortcutCloud::PublishHooks(0, 0) && !NativeShortcutCloud::PublishHooks(0x10000, 0x20000),
          "never publish absent or unrecognized modules");
    NativeShortcutCloud::Stop();
    check(!NativeShortcutCloud::TryActivate(), "a late startup probe cannot republish after shutdown");
    check(!NativeShortcutCloud::CanShowProperties(account, app) && !NativeShortcutCloud::HasPublishedRules(),
          "inactive shutdown never advertises readiness or keeps transport hooks");

    using namespace CloudStorage;
    MemoryProvider provider;
    AppState_Init(&provider);
    const auto manifest = CloudMetadataPath(account, app, "state.cloudredirect");
    const auto oldCn = CloudMetadataPath(account, app, "cn.dat");
    check(FetchCloudState(account, app).status == StateFetchStatus::NotFound, "empty new provider namespace");
    provider.fail = true;
    check(FetchCloudState(account, app).status == StateFetchStatus::FetchFailed, "provider failure is not empty");
    provider.fail = false;
    provider.data[oldCn] = "2";
    CloudAppState empty;
    check(FetchCloudState(account, app).status == StateFetchStatus::ParseFailed &&
          !PublishCloudState(account, app, empty, true), "old metadata blocks publishing and is not migrated");
    provider.data.erase(oldCn);
    provider.data[manifest] = SerializeState(empty);
    check(FetchCloudState(account, app).status == StateFetchStatus::ParseFailed &&
          !PublishCloudState(account, app, empty, true), "empty unmarked helper inventory is not a fresh namespace");
    check(provider.writes == 0 && provider.deletes == 0, "old backups never changed");
    provider.data.erase(manifest);
    check(PublishCloudState(account, app, empty, true), "publish marked native inventory");
    const auto canonicalEmpty = provider.data[manifest];
    check(FetchCloudState(account, app).status == StateFetchStatus::Ok, "native empty inventory accepted");

    CloudAppState withSave;
    withSave.files[prefix + "slot.sav"].sha.resize(20, 0x01);
    check(PublishCloudState(account, app, withSave, true), "publish a native SHA-1 entry");
    auto fetched = FetchCloudState(account, app);
    check(fetched.status == StateFetchStatus::Ok && fetched.state.files.size() == 1 &&
          fetched.state.files.contains(prefix + "slot.sav"), "round trip the in-scope save key");
    auto withLegacy = Json::Parse(provider.data[manifest]);
    withLegacy.objVal.erase("shortcut_relative_paths");
    auto& files = withLegacy.objVal.at("files").objVal;
    files.emplace("manual/slot.sav", files.at("slot.sav"));
    files.erase("slot.sav");
    provider.data[manifest] = Json::Stringify(withLegacy);
    check(FetchCloudState(account, app).status == StateFetchStatus::ParseFailed &&
          !PublishCloudState(account, app, empty, true), "marked inventory with old paths is still unsafe");
    provider.data[manifest] = canonicalEmpty.substr(0, canonicalEmpty.size() - 1);
    check(FetchCloudState(account, app).status == StateFetchStatus::ParseFailed, "truncated inventory is not empty");
    provider.data[manifest] = canonicalEmpty + " garbage";
    check(FetchCloudState(account, app).status == StateFetchStatus::ParseFailed, "reject partial JSON parse");
    AppState_Shutdown();
    return failures ? 1 : 0;
}
