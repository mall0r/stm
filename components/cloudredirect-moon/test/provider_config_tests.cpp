#include "cloud_provider.h"
#include "cloud_provider_base.h"
#include <thread>
#include "app_sync_settings.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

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

static thread_local unsigned waitPulses = 0;
static thread_local int listener = -1, peer = -1;

// A response only exists if the caller can service the fixture during curl's wait.
static void ReplyOnWaitPulse() noexcept {
    if (peer < 0) peer = accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (peer < 0) return;
    char request[1024];
    if (recv(peer, request, sizeof(request), 0) <= 0) return;
    constexpr char response[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
    send(peer, response, sizeof(response) - 1, MSG_NOSIGNAL);
}

static void TestPumpedCurl() {
    using namespace std::chrono_literals;
    listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(addr);
    if (listener < 0 || bind(listener, reinterpret_cast<sockaddr*>(&addr), size) != 0 ||
        listen(listener, 1) != 0 || getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &size) != 0) {
        if (listener >= 0) close(listener);
        CHECK(false, "create loopback fixture");
        return;
    }
    setenv("no_proxy", "*", 1);
    setenv("NO_PROXY", "*", 1);
    const auto host = "127.0.0.1:" + std::to_string(ntohs(addr.sin_port));
    auto transport = CreateHttpTransport("[WaitPumpTest]");
    CHECK(transport->Init(), "initialize test transport");
    TransportOptions opts;
    opts.allowInsecureHttp = true;
    transport->SetOptions(opts);
    {
        ProviderDeadline deadline(1s, ReplyOnWaitPulse);
        const auto response = transport->Request("GET", host.c_str(), "/", {}, {});
        CHECK(response.status == 200 && response.body == "ok", "curl waits while its caller services pulses");
    }
    if (peer >= 0) close(peer);
    peer = -1;
    {
        const auto before = waitPulses;
        const auto start = std::chrono::steady_clock::now();
        ProviderDeadline deadline(100ms, []() noexcept { ++waitPulses; });
        const auto response = transport->Request("GET", host.c_str(), "/", {}, {});
        const auto elapsed = std::chrono::steady_clock::now() - start;
        CHECK(response.status == 0 && waitPulses > before && elapsed >= 60ms && elapsed < 1s,
              "a silent endpoint times out within the original budget while the caller pulses");
    }
    close(listener);
}

int main() {
    const std::string dir = "/tmp/cloudredirect-config/";
    using namespace std::chrono_literals;
    {
        ProviderDeadline rpc(10s, []() noexcept { ++waitPulses; });
        CHECK(ProviderDeadline::Limit(30s) <= 10s, "one budget for synchronous native RPCs");
        const auto start = std::chrono::steady_clock::now();
        ProviderDeadline::SleepFor(25ms);
        CHECK(waitPulses > 0 && std::chrono::steady_clock::now() - start >= 25ms,
              "pulses do not shorten provider pacing");
        const auto before = waitPulses;
        {
            ProviderDeadline expired(0ms);
            CHECK(ProviderDeadline::Limit(10s) == 0ms, "an expired RPC cannot start more HTTP requests");
            CHECK(!ProviderDeadline::HasWaitPump(), "a budget-only scope does not opt into pumping");
        }
        std::thread worker([] {
            CHECK(ProviderDeadline::Limit(30s) == 30s && !ProviderDeadline::HasWaitPump(),
                  "worker inherits neither deadline nor pump");
        });
        worker.join();
        ProviderDeadline::PulseWait();
        CHECK(waitPulses == before + 1, "nested deadline restores caller's pump");
    }
    CHECK(ProviderDeadline::Limit(30s) == 30s && !ProviderDeadline::HasWaitPump(),
          "normal Steam requests retain their original timeout and no pump");
    TestPumpedCurl();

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
        CHECK(!AppSyncSettings::ShouldRedirectSteamCloud(440, false, false),
              "owned Steam games (not in namespace) default off");
        CHECK(!AppSyncSettings::ShouldRedirectSteamCloud(440, true, true),
              "owned Steam games with a native license default off even if in namespace");
        CHECK(AppSyncSettings::ShouldRedirectSteamCloud(441, true, false),
              "non-owned namespace Steam games default on");
        CHECK(AppSyncSettings::ShortcutSavePath(77, 0xf0000001).empty(), "shortcuts default off");
        std::ofstream(config + "/app-sync.json") <<
            R"({"steam":{"440":false,"620":true,"621":true},"shortcuts":{"77":{"4026531841":{"enabled":true,"path":"/games/my saves"}}}})";
        CHECK(!AppSyncSettings::SteamEnabled(440) && AppSyncSettings::SteamEnabled(441),
              "disabling a Steam game does not disable other games");
        CHECK(!AppSyncSettings::ShouldRedirectSteamCloud(440, true, false),
              "explicitly disabling a non-owned game turns CloudRedirect off");
        CHECK(AppSyncSettings::ShouldRedirectSteamCloud(620, false, false),
              "explicitly enabling an owned Steam game redirects it to CloudRedirect");
        CHECK(AppSyncSettings::ShouldRedirectSteamCloud(621, true, true),
              "explicitly enabling a natively licensed namespace game redirects it to CloudRedirect");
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
