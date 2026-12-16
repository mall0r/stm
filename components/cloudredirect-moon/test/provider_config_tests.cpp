#include "cloud_provider.h"
#include "cloud_provider_base.h"
#include "onedrive_provider.h"
#include <thread>
#include "app_sync_settings.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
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

using HttpUtil::HttpResp;

class GraphTransport final : public IHttpTransport {
public:
    std::unordered_map<std::string, HttpResp> pages;
    std::vector<std::string> deletes;
    int reads = 0, deleteStatus = 204;

    bool Init() override { return true; }
    void Shutdown() override {}
    bool IsReady() const override { return true; }
    HttpResp Request(const char* method, const char* host, const std::string& path, const std::string& body,
                     const std::vector<std::string>& headers) override {
        CHECK(std::string_view(host) == "graph.microsoft.com" && body.empty() &&
              std::find(headers.begin(), headers.end(), "Authorization: Bearer fixture") != headers.end(),
              "only authenticated Graph metadata requests or recycling");
        if (std::string_view(method) == "GET") {
            ++reads;
            const auto it = pages.find(path.substr(0, path.find("?$select=")));
            CHECK(it != pages.end(), "unexpected Graph lookup or traversal");
            return it == pages.end() ? HttpResp{500} : it->second;
        }
        deletes.push_back(path);
        CHECK(std::string_view(method) == "DELETE" &&
              std::find(headers.begin(), headers.end(), "If-Match: \"{version},2\"") != headers.end(),
              "recycle with the exact quoted Graph eTag");
        return {deleteStatus};
    }
    HttpResp RequestUrl(const char*, const std::string&, const std::string&,
                        const std::vector<std::string>&) override {
        CHECK(false, "no direct URLs");
        return {500};
    }
    HttpResp AuthenticatedGetWithRedirect(const std::string&, const std::string&, const std::string&) override {
        CHECK(false, "no blob downloads");
        return {500};
    }
};

class TestOneDrive final : public OneDriveProvider {
public:
    TestOneDrive() {
        m_transport = std::make_unique<GraphTransport>();
        m_initialized = true;
        m_tok.access = "fixture";
        m_tok.expiresAt = INT64_MAX;
    }
    uint64_t ApiSpacingMs() const noexcept override { return 0; }
    GraphTransport& Graph() { return static_cast<GraphTransport&>(*m_transport); }
};

static void TestOneDriveRetirement() {
    using File = ICloudProvider::FileInfo;
    constexpr uint32_t app = 2147484000u;
    const std::string prefix = "42/2147484000/blobs/", sha(40, 'a');
    const File compact{prefix + "Slot 1/" + sha, 3};
    const File legacy{prefix + ".stm-shortcut-cloud/42/2147484000/Slot 1/" + sha, 3};
    const std::string items = "/v1.0/me/drive/items/";
    const auto children = [&](const std::string& id) { return items + id + "/children"; };
    const auto entry = [](const std::string& parent, const std::string& id, const std::string& name,
                          const std::string& facets = R"("folder":{})") {
        return "{\"parentReference\":{\"driveId\":\"d\",\"id\":\"" + parent + "\"},\"id\":\"" + id +
               "\",\"name\":\"" + name + "\"," + facets + "}";
    };
    const auto page = [](const std::string& entries, const std::string& next = {}) {
        return HttpResp{200, "{\"value\":[" + entries + "]" + (next.empty() ? std::string{} :
            ",\"@odata.nextLink\":\"https://graph.microsoft.com" + next + "\"") + "}"};
    };
    const std::string file = R"("file":{},"size":3,"eTag":"\"{version},2\"")";
    const auto leaf = entry("slot", "old!1", sha, file);
    TestOneDrive drive;
    auto& graph = drive.Graph();
    auto& get = graph.pages;
    int checks = 0;
    const auto allow = [&] { ++checks; return true; };
    CHECK(!drive.RetireShortcutBlobs(42, app, {compact, {"Slot 1/" + sha, 3}}, allow) &&
          !drive.RetireShortcutBlobs(42, app, {compact, compact}, allow) &&
          !drive.RetireShortcutBlobs(43, app, {legacy}, allow) && graph.reads == 0,
          "validate all full shortcut keys before looking up any IDs");

    get["/v1.0/me/drive/root/children"] = page(entry("root", "cloud", "CloudRedirect"));
    get[children("cloud")] = page(entry("cloud", "account", "42"));
    get[children("account")] = page(entry("account", "app", "2147484000"));
    get[children("app")] = page(entry("app", "blobs", "blobs"));
    auto& blobs = get[children("blobs")];
    blobs = page(entry("blobs", "other", "slot 1") + ',' + entry("blobs", "escaped", "Slot%201"));
    CHECK(drive.RetireShortcutBlobs(42, app, {compact, legacy}, allow) && checks == 0 && graph.deletes.empty(),
          "different spelling, percent escapes and a missing legacy tree are not matches");
    blobs = page(entry("blobs", "slot", "Slot 1", R"("folder":{},"remoteItem":{})"));
    CHECK(!drive.RetireShortcutBlobs(42, app, {compact}, allow), "never follow a remote shortcut");
    blobs = page(entry("blobs", "slot", "Slot 1"));
    auto& slot = get[children("slot")];
    for (const auto& bad : {entry("slot", "old", sha), entry("slot", "old", sha, file + ",\"shared\":{}"),
                            entry("slot", "old", sha, R"("file":{},"size":3,"eTag":"*")"),
                            entry("wrong", "old", sha, file)}) {
        slot = page(bad);
        CHECK(!drive.RetireShortcutBlobs(42, app, {compact}, allow), "reject ambiguous OneDrive items");
    }
    const auto more = children("slot") + "?$skiptoken=more";
    slot = page(leaf, more);
    for (const auto& spelling : {sha, std::string(40, 'A')}) {
        get[more] = page(entry("slot", "duplicate", spelling, file));
        CHECK(!drive.RetireShortcutBlobs(42, app, {compact}, allow), "detect ambiguous names across pages");
    }
    get[more] = page("", more);
    CHECK(!drive.RetireShortcutBlobs(42, app, {compact}, allow) && checks == 0 && graph.deletes.empty(),
          "never mutate from an incomplete listing");

    get[more] = page(entry("slot", "live", std::string(40, 'b'), file));
    blobs = page(entry("blobs", "slot", "Slot 1") + ',' + entry("blobs", "alias", ".stm-shortcut-cloud"));
    get[children("alias")] = page(entry("alias", "uid", "42"));
    get[children("uid")] = page(entry("uid", "game", "2147484000"));
    get[children("game")] = page(entry("game", "oldslot", "Slot 1"));
    auto& oldSlot = get[children("oldslot")];
    oldSlot = page(entry("oldslot", "old!2", sha, file));
    CHECK(!drive.RetireShortcutBlobs(42, app, {compact, {legacy.path, 4}}, allow) && checks == 0 && graph.deletes.empty(),
          "a wrong size late in the walk blocks the entire plan");
    CHECK(!drive.RetireShortcutBlobs(42, app, {compact, legacy}, [&] { return ++checks == 1; }) &&
          checks == 2 && graph.deletes.size() == 1, "revalidate before each independent DELETE");
    oldSlot = page("");
    graph.deletes.clear();
    auto& probe = get["/v1.0/me/drive/root:/CloudRedirect/" + HttpUtil::UrlEncode(compact.path, true) + ':'];
    probe = {200, R"({"id":"stale"})"};
    CHECK(drive.CheckExists(compact.path) == ICloudProvider::ExistsStatus::Exists, "warm an outdated path ID");
    probe = {404};
    CHECK(drive.RetireShortcutBlobs(42, app, {compact, legacy}, allow) && checks == 3 &&
          graph.deletes == std::vector<std::string>{items + "old!1"} &&
          drive.CheckExists(compact.path) == ICloudProvider::ExistsStatus::Missing,
          "recycle only the live ID, invalidate the cache and leave even empty legacy folders alone");
    for (int status : {0, 412}) {
        graph.deleteStatus = status;
        graph.deletes.clear();
        CHECK(!drive.RetireShortcutBlobs(42, app, {compact}, allow) && graph.deletes.size() == 1,
              "do not replay a timed out or failed conditional delete");
    }
}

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
    TestOneDriveRetirement();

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
