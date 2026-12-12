#include "cloud_provider.h"
#include "cloud_provider_base.h"
#include <thread>
#include "app_sync_settings.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "FAIL: %s\n", message); \
        ++failures; \
    } \
} while (0)

class ListingProvider final : public ICloudProvider {
public:
    bool fail = false;
    std::vector<FileInfo> files;
    const char* Name() const override { return "test"; }
    bool Init(const std::string&) override { return true; }
    void Shutdown() override {}
    bool IsAuthenticated() const override { return true; }
    bool Upload(const std::string&, const uint8_t*, size_t) override { return false; }
    bool Download(const std::string&, std::vector<uint8_t>&) override { return false; }
    bool Remove(const std::string&) override { return false; }
    ExistsStatus CheckExists(const std::string&) override { return ExistsStatus::Missing; }
    std::vector<FileInfo> List(const std::string&) override { return files; }
    bool ListChecked(const std::string&, std::vector<FileInfo>& out,
                     bool* complete) override {
        if (complete) *complete = !fail;
        if (fail) return false;
        out = files;
        return true;
    }
};

int main() {
    const std::string dir = "/tmp/cloudredirect-config/";
    using namespace std::chrono_literals;
    {
        ProviderDeadline rpc(10s);
        CHECK(ProviderDeadline::Limit(30s) <= 10s, "one budget for synchronous native RPCs");
        ProviderDeadline expired(0ms);
        CHECK(ProviderDeadline::Limit(10s) == 0ms, "an expired RPC cannot start more HTTP requests");
        std::thread worker([] { CHECK(ProviderDeadline::Limit(30s) == 30s, "worker has an independent timeout"); });
        worker.join();
    }
    CHECK(ProviderDeadline::Limit(30s) == 30s, "normal Steam requests retain their original timeout");

    CHECK(ResolveProviderTokenPath(
              dir,
              R"({"provider":"gdrive","token_paths":{"gdrive":"providers/google.json"}})",
              "gdrive") == dir + "providers/google.json",
          "relative token_paths entries resolve beside config.json");

    CHECK(ResolveProviderTokenPath(
              dir,
              R"({"provider":"onedrive","token_path":"legacy.json"})",
              "onedrive") == dir + "legacy.json",
          "relative legacy token_path resolves beside config.json");

    CHECK(ResolveProviderTokenPath(
              dir,
              R"({"provider":"folder","sync_folder_path":"/mnt/cloud-saves"})",
              "folder") == "/mnt/cloud-saves",
          "folder provider initializes from sync_folder_path");

    CHECK(ResolveProviderTokenPath(dir, "{}", "r2") ==
              dir + "r2_credentials.json",
          "R2 keeps its convention filename");
    CHECK(ResolveProviderTokenPath(dir, "{}", "s3") ==
              dir + "s3_credentials.json",
          "S3 keeps its convention filename");
    CHECK(ResolveProviderTokenPath("/tmp/cloudredirect-config", "{}", "r2") ==
              "/tmp/cloudredirect-config/r2_credentials.json",
          "convention filenames do not require a trailing config separator");

    ListingProvider listing;
    listing.files = { {"77/42/a.sav"}, {"77/42/b.sav"}, {"77/99/c.sav"} };
    std::vector<std::string> folders;
    bool complete = false;
    CHECK(listing.ListSubfoldersChecked("77/", folders, &complete) && complete,
          "checked folder listing reports a complete provider result");
    CHECK(folders.size() == 2 && folders[0] == "42" && folders[1] == "99",
          "checked folder listing derives unique immediate folders");
    listing.fail = true;
    CHECK(!listing.ListSubfoldersChecked("77/", folders, &complete) && !complete,
          "checked folder listing preserves provider failures");

    char temp[] = "/tmp/cloudredirect-app-sync-XXXXXX";
    if (mkdtemp(temp)) {
        setenv("HOME", temp, 1);
        const std::string xdg = std::string(temp) + "/.config";
        setenv("XDG_CONFIG_HOME", xdg.c_str(), 1);
        const auto config = xdg + "/CloudRedirect";
        std::filesystem::create_directories(config);
        CHECK(AppSyncSettings::SteamEnabled(440), "Steam defaults to its existing CloudRedirect behavior");
        CHECK(AppSyncSettings::ShortcutSavePath(77, 0xf0000001).empty(), "shortcuts default off");
        std::ofstream(config + "/app-sync.json") <<
            R"({"steam":{"440":false},"shortcuts":{"77":{"4026531841":{"enabled":true,"path":"/games/my saves"}}}})";
        CHECK(!AppSyncSettings::SteamEnabled(440) && AppSyncSettings::SteamEnabled(441),
              "disabling a Steam game does not disable other games");
        CHECK(AppSyncSettings::ShortcutSavePath(77, 0xf0000001) == "/games/my saves",
              "the shortcut keeps its manually selected path");
        CHECK(AppSyncSettings::ShortcutSavePath(78, 0xf0000001).empty(), "shortcuts are scoped to the account");
        std::ofstream(config + "/app-sync.json") <<
            R"({"shortcuts":{"77":{"4026531841":{"enabled":true,"steam_disabled":true,"path":"/games/my saves"}}}})";
        CHECK(AppSyncSettings::ShortcutSavePath(77, 0xf0000001).empty() &&
              AppSyncSettings::ShortcutSavePath(77, 0xf0000001, nullptr, AppSyncSettings::Purpose::Properties) == "/games/my saves",
              "native opt-out suppresses transfer but not the Properties control");
        std::ofstream(config + "/disable").close();
        CHECK(AppSyncSettings::ShortcutSavePath(77, 0xf0000001).empty(), "shortcut sync honors the kill switch");
        std::filesystem::remove_all(temp);
        CHECK(AppSyncSettings::SteamEnabled(440), "settings changes take effect without a restart");
    } else {
        CHECK(false, "could not create settings fixture");
    }

    if (failures != 0) {
        std::fprintf(stderr, "%d provider config test(s) failed\n", failures);
        return 1;
    }
    std::puts("provider config tests passed");
    return 0;
}
