#include "google_drive_provider.h"
#include "app_state.h"
#include "json.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <atomic>
#include <functional>
#include <latch>
#include <limits>
#include <thread>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using HttpUtil::HttpResp;

static int failures = 0;

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "FAIL: %s\n", message); \
        ++failures; \
    } \
} while (0)

class ScriptedTransport final : public IHttpTransport {
public:
    explicit ScriptedTransport(std::vector<HttpResp> responses)
        : m_responses(std::move(responses)) {}

    bool Init() override { return true; }
    void Shutdown() override {}
    bool IsReady() const override { return true; }

    HttpResp Request(const char* method, const char*, const std::string& path,
                     const std::string& body, const std::vector<std::string>&) override {
        if (handle) return handle(method, path, body);
        if (allowTrash && std::strcmp(method, "PATCH") == 0) {
            CHECK(path.starts_with("/drive/v3/files/") && path.ends_with("?fields=id,trashed") &&
                  body == R"({"trashed":true})", "retirement only moves an exact Drive ID to trash");
        } else if (allowUpload && std::strcmp(method, "POST") == 0) {
            CHECK(path.starts_with("/upload/drive/v3/files?uploadType=multipart"), "only CAS uploads expected");
            ++uploads;
        } else {
            CHECK(std::strcmp(method, "GET") == 0, "catalog requests must be read-only");
            CHECK(path.starts_with("/drive/v3/files?") || path == "/drive/v3/files/state?alt=media",
                  "drive.file allows listing app files, not a direct read of My Drive");
        }
        size_t next = urls.size();
        urls.push_back(path);
        CHECK(next < m_responses.size(), "unexpected network request");
        return next < m_responses.size() ? m_responses[next] : HttpResp{500};
    }

    HttpResp RequestUrl(const char* method, const std::string& url, const std::string& body,
                        const std::vector<std::string>&) override {
        if (handleUrl) return handleUrl(method, url, body);
        CHECK(false, "unexpected direct URL request");
        return HttpResp{500};
    }

    HttpResp AuthenticatedGetWithRedirect(const std::string&, const std::string&,
                                         const std::string&) override {
        CHECK(false, "unexpected blob download");
        return HttpResp{500};
    }

    std::function<HttpResp(const char*, const std::string&, const std::string&)> handle, handleUrl;
    bool allowUpload = false, allowTrash = false;
    int uploads = 0;
    std::vector<std::string> urls;

private:
    std::vector<HttpResp> m_responses;
};

class FixtureTokenStore final : public ITokenStore {
public:
    explicit FixtureTokenStore(std::string initial) : data(std::move(initial)) {}
    std::string Read(const std::string&) override { return data; }
    bool Write(const std::string&, const std::string& json) override {
        data = json;
        ++writes;
        return true;
    }
    bool IsEncryptionAvailable() const override { return false; }

    std::string data;
    unsigned writes = 0;
};

class DriveTestProvider final : public GoogleDriveProvider {
public:
    explicit DriveTestProvider(std::vector<HttpResp> responses, const char* refresh = "test-login",
                               const std::string& config = {}) : GoogleDriveProvider(config) {
        m_transport = std::make_unique<ScriptedTransport>(std::move(responses));
        m_initialized = true;
        m_tok.access = "test-access";
        m_tok.refresh = refresh;
        m_tok.expiresAt = (std::numeric_limits<int64_t>::max)();
    }

    auto& Transport() { return static_cast<ScriptedTransport&>(*m_transport); }
    const auto& Urls() { return Transport().urls; }
    bool LoadFixtureToken(const char* json) {
        m_tokenStore = std::make_unique<FixtureTokenStore>(json);
        return LoadTokens();
    }
    const auto& TokenStore() const { return static_cast<const FixtureTokenStore&>(*m_tokenStore); }
    using CloudProviderBase::GetAccessToken;
};

static void TestOAuthClientBinding(const fs::path& installedProfile) {
    const char* config = R"({"gdrive_client_id":"personal-client","gdrive_client_secret":"test&secret"})";
    const char* legacy = R"({"access_token":"cached-old-token","refresh_token":"legacy-token","expires_at":4102444800})";
    constexpr auto official = R"({"client_id":"stm-fixture.apps.googleusercontent.com","client_secret":"desktop-fixture"})";
    {
        auto drive = CreateCloudProvider("gdrive", "{}");
        CHECK(drive && !drive->Init("unused"), "a missing profile cannot select another OAuth project");
    }
    for (const auto& invalid : std::vector<std::string>{
             R"({"client_id":"stm-fixture.apps.googleusercontent.com"})",
             R"({"client_id":"stm-fixture.apps.googleusercontent.com","client_secret":"ok","access_token":"bad"})",
             R"({"client_id":"stm-fixture.apps.googleusercontent.com","client_secret":"o\u006b"})",
             R"({"client_id":"stm-fixture.apps.googleusercontent.com","client_secret":"ok","client_secret":"duplicate"})",
             R"({"client_id":"unrecognized","client_secret":"ok"})",
             std::string(official) + std::string(4096, ' '),
         }) {
        std::ofstream(installedProfile, std::ios::binary) << invalid;
        auto drive = CreateCloudProvider("gdrive", "{}");
        CHECK(drive && !drive->Init("unused"), "a malformed installed profile cannot authenticate");
    }
    std::ofstream(installedProfile, std::ios::binary) << official;
    {
        auto drive = CreateCloudProvider("gdrive", R"({"gdrive_client_id":"personal-client"})");
        CHECK(drive && !drive->Init("unused"), "incomplete private pair cannot silently select the official client");
    }
    {
        DriveTestProvider drive({}, "unused", config);
        CHECK(!drive.LoadFixtureToken(R"({"oauth_client_id":"another-client","access_token":"foreign","refresh_token":"old","expires_at":4102444800})") &&
              !drive.IsAuthenticated() && drive.GetAccessToken().empty() && drive.Urls().empty(),
              "an explicitly foreign token never reaches Google APIs even while valid");
    }
    for (bool accepted : {false, true}) {
        DriveTestProvider drive({}, "unused", config);
        int refreshes = 0;
        drive.Transport().handle = [&](const char* method, const std::string& path, const std::string& body) {
            CHECK(std::strcmp(method, "POST") == 0 && path == "/token", "first use sends only the validation refresh");
            CHECK(body == "client_id=personal-client&client_secret=test%26secret&refresh_token=legacy-token&grant_type=refresh_token",
                  "refresh request uses and encodes the configured pair");
            ++refreshes;
            return accepted ? HttpResp{200, R"({"access_token":"refreshed","expires_in":3600})"}
                            : HttpResp{400, R"({"error":"invalid_grant"})"};
        };
        CHECK(drive.LoadFixtureToken(legacy), "legacy token is available for validation");
        CHECK(drive.GetAccessToken() == (accepted ? "refreshed" : ""),
              "do not reuse the legacy access token without an accepted refresh");
        CHECK(refreshes == 1, "validate the legacy token once for the configured client");
        if (accepted) {
            const auto saved = Json::Parse(drive.TokenStore().data);
            CHECK(drive.TokenStore().writes == 1 && saved["oauth_client_id"].str() == "personal-client" &&
                  saved["refresh_token"].str() == "legacy-token" && !saved.has("client_secret"),
                  "successful refresh records the binding without persisting the client secret");
            CHECK(drive.GetAccessToken() == "refreshed" && refreshes == 1, "reuse the now-verified token");
        } else {
            CHECK(drive.TokenStore().writes == 0 && drive.TokenStore().data == legacy,
                  "rejected refresh leaves the old token file unchanged");
        }
    }
    {
        DriveTestProvider drive({}, "unused", config);
        CHECK(drive.LoadFixtureToken(R"({"oauth_client_id":"personal-client","access_token":"matching","refresh_token":"personal","expires_at":4102444800})") &&
              drive.GetAccessToken() == "matching" && drive.Urls().empty(),
              "a valid token for this client does not need to be refreshed again");
    }
    {
        DriveTestProvider drive({}, "unused", R"({"provider":"gdrive","gdrive_client_id":"","gdrive_client_secret":""})");
        int refreshes = 0;
        drive.Transport().handle = [&](const char* method, const std::string& path, const std::string& body) {
            CHECK(std::strcmp(method, "POST") == 0 && path == "/token", "official client refreshes at Google's token endpoint");
            CHECK(body == "client_id=stm-fixture.apps.googleusercontent.com&client_secret=desktop-fixture&refresh_token=legacy-token&grant_type=refresh_token",
                  "refresh uses the installed STM pair without a per-user override");
            ++refreshes;
            return HttpResp{200, R"({"access_token":"refreshed","expires_in":3600})"};
        };
        CHECK(drive.LoadFixtureToken(legacy) && drive.GetAccessToken() == "refreshed" && refreshes == 1,
              "an unbound token always needs verification, even with the STM default");
        const auto saved = Json::Parse(drive.TokenStore().data);
        CHECK(saved["oauth_client_id"].str() == "stm-fixture.apps.googleusercontent.com",
              "verified tokens retain the installed client's ID for the next launch");
        CHECK(drive.LoadFixtureToken(R"({"oauth_client_id":"stm-fixture.apps.googleusercontent.com","access_token":"already-matching","refresh_token":"r","expires_at":4102444800})") &&
              drive.GetAccessToken() == "already-matching" && refreshes == 1,
              "an already linked user keeps their token after switching to the installed default");
    }
}

static void TestStateReads() {
    using namespace CloudStorage;
    constexpr uint32_t shortcut = 0xf0000001u;
    const HttpResp root{200, R"({"files":[{"id":"root"}]})"};
    const HttpResp account{200, R"({"files":[{"id":"account"}]})"};
    const HttpResp app{200, R"({"files":[{"id":"app"}]})"};
    const HttpResp empty{200, R"({"files":[]})"};
    const HttpResp quota{403, R"({"error":{"errors":[{"reason":"rateLimitExceeded"}]}})"};
    const HttpResp state{200, R"({"files":[{"name":"state.cloudredirect","id":"state","mimeType":"application/octet-stream"}]})"};
    const HttpResp native{200, R"({"v":2,"files":{},"cn":1,"build_id":0,"shortcut_alias":".stm-shortcut-cloud/77/4026531841"})"};
    {
        // The next Drive list would hit quota. No second lookup of the same
        // state or separate lookups of four absent legacy names are needed.
        DriveTestProvider drive({root, account, app, empty, empty, quota});
        AppState_Init(&drive);
        CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::NotFound && drive.Urls().size() == 4,
              "first sync reads all state names in a single app folder listing");
        CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::NotFound && drive.Urls().size() == 5,
              "begin batch rechecks the base exactly once");
        CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::FetchFailed,
              "Drive quota failure is not an empty inventory");
        CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::FetchFailed && drive.Urls().size() == 6,
              "the quota cooldown prevents extra requests");
        AppState_Shutdown();
    }
    {
        DriveTestProvider drive({root, account, app, empty});
        AppState_Init(&drive);
        CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::NotFound, "establish the last API dispatch");
        {
            ProviderDeadline deadline(std::chrono::milliseconds(15));
            CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::FetchFailed && drive.Urls().size() == 4,
                  "a request that cannot be paced within the RPC budget does not go on the wire");
        }
        AppState_Shutdown();
    }
    {
        DriveTestProvider drive({root, account, empty, app, state, native});
        AppState_Init(&drive);
        CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::NotFound, "new shortcut has no folder");
        auto reread = FetchCloudState(77, shortcut);
        CHECK(reread.status == StateFetchStatus::Ok && reread.state.cn == 1,
              "a newly created remote state is visible immediately on base recheck");
        AppState_Shutdown();
    }
    {
        DriveTestProvider drive({root, account, app, empty, quota});
        AppState_Init(&drive);
        CHECK(FetchCloudState(77, 440).status == StateFetchStatus::NotFound && drive.Urls().size() == 4,
              "a missing Steam state at startup does not burn quota on individual legacy probes");
        AppState_Shutdown();
    }
    for (const auto& response : {HttpResp{200, R"({"files":[],"incompleteSearch":true})"},
                                 HttpResp{200, R"({"files":[] )"}, HttpResp{404}, HttpResp{503}}) {
        DriveTestProvider drive({root, account, app, response});
        AppState_Init(&drive);
        CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::FetchFailed,
              "unreliable metadata cannot authorize an upload");
        AppState_Shutdown();
    }
    {
        DriveTestProvider drive({root, account, app, HttpResp{200, R"({"files":[],"nextPageToken":"more"})"},
            HttpResp{200, R"({"files":[{"id":"old","name":"manifest.dat","mimeType":"application/octet-stream"}]})"}});
        AppState_Init(&drive);
        CHECK(FetchCloudState(77, shortcut).status == StateFetchStatus::ParseFailed && drive.Urls().size() == 5,
              "a legacy manifest on a later page still blocks native sync");
        AppState_Shutdown();
    }
}

static std::string DriveEntry(std::string id, std::string name, std::string parent, bool dir = true) {
    return "{\"id\":\"" + id + "\",\"name\":\"" + name + "\",\"parents\":[\"" + parent +
        "\"],\"mimeType\":\"" + (dir ? "application/vnd.google-apps.folder\"}" : "application/octet-stream\",\"size\":\"3\"}");
}

static HttpResp DrivePage(const std::string& items, const std::string& next = {}) {
    return HttpResp{200, "{\"files\":[" + items + "]" + (next.empty() ? "" : ",\"nextPageToken\":\"" + next + "\"") + "}"};
}

static void TestShortcutBlobs() {
    const std::string prefix = "77/4026531841/blobs/";
    const std::string alias = ".stm-shortcut-cloud/77/4026531841/";
    const std::string sha(40, 'a');
    const auto folder = [](const std::string& id) {
        return HttpResp{200, "{\"files\":[{\"id\":\"" + id + "\"}]}"};
    };
    const auto root = DriveEntry("alias", ".stm-shortcut-cloud", "blobs");
    const auto uid = DriveEntry("uid", "77", "alias");
    const auto game = DriveEntry("game", "4026531841", "uid");
    std::string profiles, files, leaves;
    for (int i = 0; i < 5; ++i) {
        const auto profile = "profile" + std::to_string(i);
        if (i) profiles += ',';
        profiles += DriveEntry(profile, profile, "game");
        for (int j = 0; j < 4; ++j) {
            const auto file = "file" + std::to_string(i * 4 + j);
            if (i || j) { files += ','; leaves += ','; }
            files += DriveEntry(file, std::to_string(j), profile);
            leaves += DriveEntry("blob" + file, sha, file, false);
        }
    }
    const auto tree = root + ',' + uid + ',' + game + ',' + profiles + ',' + files + ',' + leaves;
    DriveTestProvider drive({folder("root"), folder("account"), folder("app"), folder("blobs"),
        DrivePage(root), DrivePage(uid), DrivePage(game), DrivePage(profiles), DrivePage(files), DrivePage(leaves),
        folder("blobs"), DrivePage(tree), folder("blobs"), DrivePage(files + ',' + leaves),
        folder("blobs"), DrivePage(DriveEntry("bad", sha, "unrelated", false)),
        folder("existing"), DrivePage(""), HttpResp{201, R"({"id":"new"})"},
        DrivePage(""), HttpResp{403, R"({"error":{"errors":[{"reason":"userRateLimitExceeded"}]}})"}});
    std::vector<ICloudProvider::FileInfo> result;
    bool complete = false;
    const auto verify = [&] {
        return drive.ListChecked(prefix, result, &complete) && complete && result.size() == 20 &&
            result[0].path == prefix + alias + "profile0/0/" + sha && result[0].size == 3 &&
            result.back().path == prefix + alias + "profile4/3/" + sha;
    };
    CHECK(verify() && drive.Urls().size() == 10, "cold CAS listing groups sibling folders by level");
    CHECK(verify() && drive.Urls().size() == 12, "warm CAS listing verifies 20 paths with two requests");
    CHECK(drive.ListChecked(prefix, result, &complete) && complete && result.empty(),
          "prefetched blobs whose ancestor disappeared cannot pass verification");
    CHECK(!drive.ListChecked(prefix, result, &complete) && !complete, "unrelated parent rejects the listing");
    drive.Transport().allowUpload = true;
    const auto put = [&](char ch) {
        return drive.UploadBatch({{prefix + alias + "profile0/0/" + std::string(40, ch), {1, 2, 3}}});
    };
    CHECK(put('a') && drive.Transport().uploads == 0, "existing CAS leaf skips upload");
    CHECK(put('b') && drive.Transport().uploads == 1 && drive.Urls().size() == 19,
          "one lookup and one multipart request for a missing blob");
    CHECK(!put('c') && !put('c') && drive.Transport().uploads == 2 && drive.Urls().size() == 21,
          "a quota response on upload stops other PUTs during cooldown");
}

static void TestShortcutCandidateListing() {
    const std::string prefix = "77/4026531841/blobs/";
    const std::string alias = ".stm-shortcut-cloud/77/4026531841/";
    const std::string sha(40, 'a');
    struct Node { std::string id, name, parent; bool dir = true; };
    const std::vector<Node> tree{
        {"history", "old-versions", "blobroot"}, {"old-blob", sha, "history", false},
        {"current-dir", "slot.sav", "blobroot"}, {"current-blob", sha, "current-dir", false},
        {"alias", ".stm-shortcut-cloud", "blobroot"}, {"uid", "77", "alias"},
        {"game", "4026531841", "uid"}, {"legacy-dir", "portable.sav", "game"},
        {"legacy-blob", sha, "legacy-dir", false},
    };
    DriveTestProvider drive({});
    int historyQueries = 0;
    bool allowHistory = true, slotAttached = true, failSlotLookup = false;
    drive.Transport().handle = [&](const char* method, const std::string& url, const std::string&) -> HttpResp {
        if (std::strcmp(method, "GET") != 0) return HttpResp{500};
        const auto query = [&](const std::string& needle) {
            return url.find(HttpUtil::UrlEncode(needle)) != url.npos;
        };
        for (const auto& [name, id] : std::vector<std::pair<std::string, std::string>>{
            {"CloudRedirect", "root"}, {"77", "account"}, {"4026531841", "app"}, {"blobs", "blobroot"}}) {
            if (query("name='" + name + "'")) return HttpResp{200, "{\"files\":[{\"id\":\"" + id + "\"}]}"};
        }
        if (query("'history' in parents")) {
            ++historyQueries;
            if (!allowHistory) return HttpResp{503};
        }
        if (failSlotLookup && query("'current-dir' in parents")) return HttpResp{503};
        auto json = Json::Object();
        auto children = Json::Array();
        for (const auto& node : tree) {
            if (!query("'" + node.parent + "' in parents") || (!slotAttached && node.id == "current-dir")) continue;
            auto file = Json::Object();
            file.objVal["id"] = Json::String(node.id);
            file.objVal["name"] = Json::String(node.name);
            file.objVal["mimeType"] = Json::String(node.dir ? "application/vnd.google-apps.folder" : "application/octet-stream");
            auto parents = Json::Array();
            parents.arrVal.push_back(Json::String(node.parent));
            file.objVal["parents"] = std::move(parents);
            if (!node.dir) file.objVal["size"] = Json::String("3");
            children.arrVal.push_back(std::move(file));
        }
        json.objVal["files"] = std::move(children);
        return HttpResp{200, Json::Stringify(json)};
    };
    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    CHECK(drive.ListChecked(prefix, files, &complete) && complete && files.size() == 3 && historyQueries > 0,
          "ordinary listing still includes historical blobs and warms their folder IDs");
    const int before = historyQueries;
    allowHistory = false;
    const auto slot = prefix + "slot.sav/" + sha;
    const auto legacy = prefix + alias + "portable.sav/" + sha;
    const std::vector<std::string> paths{slot, prefix + "portable.sav/" + sha, legacy};
    CHECK(drive.ListCheckedPaths(prefix, paths, files) && files.size() == 2 &&
          files.front().path == slot && files.back().path == legacy && historyQueries == before,
          "commit checks only exact live CAS paths, including legacy alternatives, not historical folders");
    slotAttached = false;
    CHECK(drive.ListCheckedPaths(prefix, paths, files) && files.size() == 1 && files.front().path == legacy,
          "warm IDs cannot verify a blob whose parent was detached");
    slotAttached = true;
    failSlotLookup = true;
    CHECK(!drive.ListCheckedPaths(prefix, paths, files) && files.empty(),
          "an error in a required branch cannot authorize publication");
}

static void TestShortcutRetirement() {
    using File = ICloudProvider::FileInfo;
    constexpr uint32_t app = 2147484000u;
    const std::string prefix = "42/2147484000/blobs/", sha(40, 'a');
    const File compact{prefix + "v81/x.dat/" + sha, 3};
    const File legacy{prefix + ".stm-shortcut-cloud/42/2147484000/v81/x.dat/" + sha, 3};
    const File direct{prefix + "x.dat/" + sha, 3};
    // files.get(root) returns 404 with drive.file. The list query accepts
    // 'root' but the returned folder has the actual My Drive ID as its parent.
    const auto root = DriveEntry("cloud", "CloudRedirect", "my-drive");
    const auto version = DriveEntry("version", "v81", "blobs");
    const auto slot = DriveEntry("slot", "x.dat", "version");
    const auto top = DriveEntry("slot", "x.dat", "blobs");
    const auto leaf = DriveEntry("old", sha, "slot", false);
    const auto twoSlots = DrivePage(top + ',' + DriveEntry("y", "y.dat", "blobs"));
    const auto twoLeaves = DrivePage(leaf + ',' + DriveEntry("second", sha, "y", false));
    const auto script = [&](const std::vector<HttpResp>& pages) {
        std::vector<HttpResp> responses{DrivePage(root), DrivePage(DriveEntry("account", "42", "cloud")),
            DrivePage(DriveEntry("app", "2147484000", "account")), DrivePage(DriveEntry("blobs", "blobs", "app"))};
        responses.insert(responses.end(), pages.begin(), pages.end());
        return responses;
    };
    const auto trashed = [](const std::string& id) {
        return HttpResp{200, "{\"id\":\"" + id + "\",\"trashed\":true}"};
    };
    {
        const auto state = DrivePage(DriveEntry("state", "state.cloudredirect", "app", false));
        const HttpResp current{200, "ok"};
        DriveTestProvider drive(script({
            DrivePage(version + ',' + DriveEntry("alias", ".stm-shortcut-cloud", "blobs") + ',' +
                      DriveEntry("newer", "v82", "blobs")),
            DrivePage(slot + ',' + DriveEntry("uid", "42", "alias")),
            DrivePage(leaf + ',' + DriveEntry("game", "2147484000", "uid"), "more"),
            DrivePage(DriveEntry("backup", "x.dat.bak", "slot", false) + ',' + DriveEntry("other", "notes", "slot") + ',' +
                      DriveEntry("active", std::string(40, 'b'), "slot", false)),
            DrivePage(DriveEntry("v", "v81", "game")), DrivePage(DriveEntry("x", "x.dat", "v")),
            DrivePage(DriveEntry("old-legacy", sha, "x", false)),
            state, current, trashed("alias"), state, current, trashed("old")}));
        drive.Transport().allowTrash = true;
        const auto authorized = [&] {
            std::vector<uint8_t> bytes;
            return drive.ReadAppState("42/2147484000/state.cloudredirect", bytes) == ICloudProvider::StateRead::Downloaded;
        };
        const auto& urls = drive.Urls();
        CHECK(drive.RetireShortcutBlobs(42, app, {compact, legacy}, authorized) && urls.size() == 17 &&
              urls[0].find(HttpUtil::UrlEncode("'root' in parents")) != std::string::npos &&
              urls[0].find(HttpUtil::UrlEncode("name='CloudRedirect'")) != std::string::npos &&
              urls[1].find(HttpUtil::UrlEncode("'cloud' in parents")) != std::string::npos &&
              urls[7].find("pageToken=more") != std::string::npos &&
              urls[13] == "/drive/v3/files/alias?fields=id,trashed" && urls[16] == "/drive/v3/files/old?fields=id,trashed",
              "recheck state before each PATCH; collapse the verified legacy tree but keep unknown siblings on page two");
        for (const auto& url : urls) {
            if (!url.starts_with("/drive/v3/files?q=")) continue;
            CHECK(url.find(HttpUtil::UrlEncode("trashed=false")) != url.npos &&
                  url.find(HttpUtil::UrlEncode("mimeType=")) == url.npos &&
                  url.find(HttpUtil::UrlEncode("'newer' in parents")) == url.npos,
                  "look for all live child types without descending into unrelated versions");
        }
    }
    {
        auto responses = script({DrivePage(version), DrivePage(slot), DrivePage(leaf)});

        const auto retry = script({DrivePage(version + ',' + slot), trashed("version")});
        const auto absent = script({DrivePage("")});
        responses.insert(responses.end(), retry.begin(), retry.end());
        responses.insert(responses.end(), absent.begin(), absent.end());
        DriveTestProvider drive(std::move(responses));
        std::vector<File> files;
        CHECK(drive.ListCheckedPaths(prefix, {compact.path}, files) && files.size() == 1, "warm the old path IDs");
        drive.Transport().allowTrash = true;
        CHECK(drive.RetireShortcutBlobs(42, app, {compact}, [] { return true; }) &&
              drive.Urls().back() == "/drive/v3/files/version?fields=id,trashed",
              "a missing leaf still permits retiring its verified empty ancestors, never blobs itself");
        CHECK(drive.RetireShortcutBlobs(42, app, {compact}, [] { return false; }) &&
              drive.Urls().back().find(HttpUtil::UrlEncode("'version' in parents")) == std::string::npos,
              "a verified absent path succeeds without a mutation or stale prefetch");
    }
    {
        // A rotating save tree: six live versions and 17 retired versions with
        // three CAS leaves each. The second batch crosses the 32-parent limit.
        std::vector<File> old;
        std::string versions, slots, first, second;
        const auto append = [](std::string& page, const std::string& entry) {
            if (!page.empty()) page += ',';
            page += entry;
        };
        for (int i = 1; i <= 23; ++i) {
            const auto v = "v" + std::to_string(i);
            append(versions, DriveEntry(v, v, "profile"));
            if (i > 17) continue;
            for (const auto name : {"0", "1", "manifest"}) {
                const auto id = v + '-' + name;
                append(slots, DriveEntry(id, name, v));
                append(old.size() < 32 ? first : second, DriveEntry("blob-" + id, sha, id, false));
                old.push_back({prefix + "profile/" + v + '/' + name + '/' + sha, 3});
            }
        }
        auto responses = script({DrivePage(DriveEntry("profile", "profile", "blobs")), DrivePage(versions),
                                 DrivePage(slots), DrivePage(first), DrivePage(second)});
        for (int i = 1; i <= 17; ++i) responses.push_back(trashed("v" + std::to_string(i)));
        DriveTestProvider drive(std::move(responses));
        drive.Transport().allowTrash = true;
        int checks = 0;
        CHECK(drive.RetireShortcutBlobs(42, app, old, [&] { ++checks; return true; }) && checks == 17,
              "move exactly 17 verified old versions to trash, not the shared profile or its six live versions");
    }
    const auto reject = [&](std::vector<HttpResp> responses, const std::vector<File>& keys) {
        const auto count = responses.size();
        DriveTestProvider drive(std::move(responses));
        bool checked = false;
        CHECK(!drive.RetireShortcutBlobs(42, app, keys, [&] { checked = true; return true; }) &&
              !checked && drive.Urls().size() == count, "reject uncertain retirement before any mutation or repair");
    };
    reject({}, {compact, {prefix + "v81/", 3}});
    reject({}, {{prefix + "x.dat/" + std::string(40, 'A'), 3}});
    reject({}, {compact, compact});
    reject({}, {{"42/2147484001/blobs/x.dat/" + sha, 3}});
    reject({HttpResp{404}}, {direct});
    reject({DrivePage(root, "next"), DrivePage(DriveEntry("dup", "CloudRedirect", "my-drive"))}, {direct});
    reject({DrivePage(DriveEntry("cloud", "CloudRedirect", "cloud"))}, {direct});
    reject({DrivePage(DriveEntry("cloud", "CloudRedirect", "bad/id"))}, {direct});
    reject({DrivePage(R"({"id":"cloud","name":"CloudRedirect","mimeType":"application/vnd.google-apps.folder"})")}, {direct});
    reject({DrivePage(root), DrivePage(DriveEntry("account", "42", "detached"))}, {direct});
    reject({DrivePage(root), DrivePage(DriveEntry("my-drive", "42", "cloud"))}, {direct});
    reject(script({DrivePage(top), DrivePage(leaf, "next"), DrivePage(DriveEntry("dup", sha, "slot", false))}), {direct});
    reject(script({twoSlots, twoLeaves}), {direct, {prefix + "y.dat/" + sha, 4}});
    reject(script({DrivePage(top), DrivePage(DriveEntry("bad", sha, "detached", false))}), {direct});
    reject(script({DrivePage(top), DrivePage(DriveEntry("app", sha, "slot", false))}), {direct});
    reject(script({DrivePage(R"({"id":"s","name":"x.dat","parents":["blobs"],"mimeType":"application/vnd.google-apps.shortcut"})")}), {direct});
    reject(script({DrivePage(top), DrivePage(leaf, "more"), HttpResp{200, R"({"files":[],"incompleteSearch":true})"}}), {direct});
    reject({DrivePage("", "a"), DrivePage("", "b"), DrivePage("", "a")}, {direct});
    {
        DriveTestProvider drive(script({twoSlots, twoLeaves, trashed("slot")}));
        drive.Transport().allowTrash = true;
        int checks = 0;
        CHECK(!drive.RetireShortcutBlobs(42, app, {direct, {prefix + "y.dat/" + sha, 3}}, [&] { return ++checks == 1; }) &&
              checks == 2 && drive.Urls().size() == 7, "revoked authorization stops the next independent PATCH");
    }
    for (const auto& failure : {HttpResp{0}, trashed("wrong-id")}) {
        DriveTestProvider drive(script({DrivePage(top), DrivePage(leaf), failure}));
        drive.Transport().allowTrash = true;
        CHECK(!drive.RetireShortcutBlobs(42, app, {direct}, [] { return true; }) && drive.Urls().size() == 7,
              "never replay or accept an unconfirmed trash operation");
    }
}

static void TestColdShortcutUpload() {
    const std::string prefix = "77/4026531841/blobs/profiles/";
    const std::string sha(40, 'a');
    const HttpResp quota{403, R"({"error":{"errors":[{"reason":"rateLimitExceeded"}]}})"};
    auto folder = [](const std::string& id) { return HttpResp{200, "{\"files\":[{\"id\":\"" + id + "\"}]}"}; };
    const HttpResp empty{200, R"({"files":[]})"};
    for (int workers : {1, 10}) {
        DriveTestProvider drive({});
        std::atomic<int> appReads{0}, childReads{0}, creates{0}, puts{0}, successes{0};
        std::mutex timing;
        std::condition_variable siblingStarted;
        int slotCreates = 0;
        bool siblingsOverlapped = false;
        auto previous = std::chrono::steady_clock::time_point::min();
        int bursts = 0;
        const auto query = [](const std::string& path, const std::string& q) {
            return path.find(HttpUtil::UrlEncode(q)) != path.npos;
        };
        drive.Transport().handle = [&](const char* method, const std::string& path, const std::string& body) -> HttpResp {
            {
                std::lock_guard lock(timing);
                const auto now = std::chrono::steady_clock::now();
                if (previous != std::chrono::steady_clock::time_point::min() &&
                    now - previous < std::chrono::milliseconds(150)) {
                    ++bursts;
                    return quota;
                }
                previous = now;
            }
            if (std::strcmp(method, "GET") == 0 && path.starts_with("/drive/v3/files?q=")) {
                if (query(path, "name='CloudRedirect'")) return folder("root");
                if (query(path, "'root' in parents")) return folder("account");
                if (query(path, "'account' in parents")) {
                    if (++appReads > 1) return quota;
                    // Keep the folder absent while other Steam PUTs reach the cold path.
                    if (workers > 1) std::this_thread::sleep_for(std::chrono::milliseconds(300));
                    return empty;
                }
                ++childReads;
                return workers == 1 ? quota : empty;
            }
            if (std::strcmp(method, "POST") == 0 && path == "/drive/v3/files?fields=id") {
                if (body.find("application/vnd.google-apps.folder") == body.npos) return HttpResp{400};
                if (Json::Parse(body)["name"].str().starts_with("slot")) {
                    std::unique_lock lock(timing);
                    // Hold the first sibling POST open: a provider-wide lock would stall every other slot.
                    if (++slotCreates == 1 && workers > 1) {
                        siblingsOverlapped = siblingStarted.wait_for(lock, std::chrono::seconds(5),
                                                                    [&] { return slotCreates > 1; });
                    } else if (slotCreates == 2) {
                        siblingStarted.notify_one();
                    }
                }
                return HttpResp{201, "{\"id\":\"created-" + std::to_string(++creates) + "\"}"};
            }
            if (std::strcmp(method, "POST") == 0 && path.starts_with("/upload/drive/v3/files?")) {
                if (body.find(sha) == body.npos) return HttpResp{400};
                ++puts;
                return HttpResp{201, R"({"id":"blob"})"};
            }
            return HttpResp{500};
        };
        std::latch start(workers);
        std::vector<std::thread> pending;
        for (int i = 0; i < workers; ++i) {
            pending.emplace_back([&, i] {
                start.arrive_and_wait();
                if (drive.UploadBatch({{prefix + "slot" + std::to_string(i) + "/" + sha, {1, 2, 3}}})) ++successes;
            });
        }
        for (auto& thread : pending) thread.join();
        CHECK(successes == workers && puts == workers, "first upload can recreate a deleted app folder");
        CHECK(bursts == 0, "parallel Steam PUTs pace the mixed metadata GETs and upload POSTs below the simulated limit");
        CHECK(appReads == 1 && slotCreates == workers && creates == 3 + workers,
              "parallel PUTs share a cold lookup and create only app, blobs and exact save folders");
        CHECK(workers == 1 || siblingsOverlapped, "independent Drive subfolders can be created concurrently");
        if (workers == 1) CHECK(childReads == 0, "do not spend quota on GETs under a folder just created by this PUT");
    }
}

static void TestResumableQuota() {
    DriveTestProvider drive({});
    HttpResp session{200};
    session.location = "https://example.invalid/session";
    int requests = 0, mediaRequests = 0;
    drive.Transport().handle = [&](const char* method, const std::string& path, const std::string&) {
        ++requests;
        if (std::strcmp(method, "POST") == 0 && path.starts_with("/upload/drive/v3/files?uploadType=resumable"))
            return session;
        if (std::strcmp(method, "GET") == 0 && path.find("and%20mimeType%21%3D") != path.npos)
            return HttpResp{200, R"({"files":[]})"};
        return HttpResp{200, "{\"files\":[{\"id\":\"folder" + std::to_string(requests) + "\"}]}"};
    };
    drive.Transport().handleUrl = [&](const char* method, const std::string& url, const std::string& data) {
        ++mediaRequests;
        CHECK(std::strcmp(method, "PUT") == 0 && url == session.location && !data.empty(), "resumable media request");
        return HttpResp{403, R"({"error":{"errors":[{"reason":"userRateLimitExceeded"}]}})"};
    };
    const std::string path = "77/4026531841/blobs/a.sav/" + std::string(40, 'a');
    std::vector<uint8_t> bytes(5 * 1024 * 1024 + 1);
    CHECK(!drive.UploadBatch({{path, bytes}}) && mediaRequests == 1,
          "resumable PUT stops on a quota response instead of retrying immediately");
    const auto before = requests;
    CHECK(drive.CheckExists(path) == ICloudProvider::ExistsStatus::Error && requests == before,
          "a quota response on a resumable PUT also blocks metadata calls");
}

int main() {
    char temp[] = "/tmp/cloudredirect-app-list-XXXXXX";
    if (!mkdtemp(temp)) {
        std::perror("mkdtemp");
        return 1;
    }
    const std::string cacheRoot = temp;
    const auto home = fs::path(cacheRoot) / "home";
    const auto profile = home / ".local/share/CloudRedirect/gdrive-desktop-oauth.json";
    if (setenv("HOME", home.c_str(), 1) != 0) return 1;
    fs::create_directories(profile.parent_path());
    TestOAuthClientBinding(profile);
    const auto cacheFile = fs::path(cacheRoot) / "77.json";
    const HttpResp root{200, R"({"files":[{"id":"root-a"},{"id":"root-b"}]})"};
    const HttpResp account{200, R"({"files":[{"id":"account-a"}]})"};
    const HttpResp pageOne{200, R"({"files":[
        {"id":"game","name":"3321460","mimeType":"application/vnd.google-apps.folder"},
        {"id":"global","name":"0","mimeType":"application/vnd.google-apps.folder"},
        {"id":"notes","name":"not-an-app","mimeType":"application/vnd.google-apps.folder"}
    ],"nextPageToken":"more"})"};
    const HttpResp pageTwo{200, R"({"files":[
        {"id":"game2","name":"367520","mimeType":"application/vnd.google-apps.folder"}
    ]})"};
    const HttpResp quota403{403, R"({"error":{"errors":[{"reason":"rateLimitExceeded"}]}})"};
    const HttpResp quota429{429};
    const std::vector<std::string> expected{"3321460", "367520"};
    std::vector<std::string> ids;
    bool stale = true;

    {
        DriveTestProvider drive({root, account, pageOne, pageTwo});
        CHECK(drive.ListAppIdsCached(77, cacheRoot, ids, stale) && !stale && ids == expected,
              "a complete read-only paginated list becomes the snapshot");
        CHECK(drive.Urls().size() == 4 && drive.Urls().back().find("pageToken=more") != std::string::npos,
              "listing visits every page without repairing duplicate folders");
    }
    CHECK(fs::is_regular_file(cacheFile), "the snapshot is persisted per Steam account");
    {
        DriveTestProvider drive({});
        CHECK(drive.ListAppIdsCached(77, cacheRoot, ids, stale) && !stale && ids == expected && drive.Urls().empty(),
              "a fresh snapshot is reusable by a new provider without network calls");
    }

    std::error_code ec;
    fs::last_write_time(cacheFile, fs::file_time_type::clock::now() - std::chrono::minutes(2), ec);
    CHECK(!ec, "age the snapshot for refresh tests");
    const auto originalTime = fs::last_write_time(cacheFile, ec);
    for (auto responses : std::vector<std::vector<HttpResp>>{
             {quota403}, {root, quota429}, {root, account, pageOne, quota429},
             {root, account, HttpResp{404}},
             {root, account, HttpResp{200, R"({"incompleteSearch":true,"files":[]})"}},
             {HttpResp{200, R"({"files":[],"nextPageToken":"more"})"}},
             {HttpResp{200, R"({"kind":"drive#fileList"})"}}
         }) {
        const auto expectedCalls = responses.size();
        DriveTestProvider drive(std::move(responses));
        CHECK(drive.ListAppIdsCached(77, cacheRoot, ids, stale) && stale && ids == expected,
              "quota or incomplete listing keeps the prior snapshot and marks it stale");
        CHECK(drive.Urls().size() == expectedCalls, "failed reads do not retry the catalog inline");
        CHECK(fs::last_write_time(cacheFile, ec) == originalTime && !ec,
              "uncertain results do not replace or renew the snapshot");
    }
    {
        DriveTestProvider drive({quota429});
        CHECK(!drive.ListAppIdsCached(78, cacheRoot, ids, stale) && !stale && ids.empty(),
              "quota without a matching Steam account snapshot is an error, not empty success");
        CHECK(!fs::exists(fs::path(cacheRoot) / "78.json"), "failed requests do not create snapshots");
    }
    {
        DriveTestProvider drive({quota403}, "different-login");
        CHECK(!drive.ListAppIdsCached(77, cacheRoot, ids, stale) && !stale && ids.empty(),
              "a different OAuth login cannot fall back to the old login's list");
    }
    {
        DriveTestProvider drive({root, HttpResp{200, R"({"files":[]})"}});
        CHECK(drive.ListAppIdsCached(77, cacheRoot, ids, stale) && !stale && ids.empty(),
              "a confirmed missing account folder replaces the snapshot with an empty list");
    }
    {
        DriveTestProvider drive({});
        CHECK(drive.ListAppIdsCached(77, cacheRoot, ids, stale) && !stale && ids.empty() && drive.Urls().empty(),
              "a confirmed empty snapshot is distinguishable from a cache miss");
    }
    TestStateReads();
    TestShortcutBlobs();
    TestShortcutCandidateListing();
    TestShortcutRetirement();
    TestColdShortcutUpload();
    TestResumableQuota();
    fs::remove_all(cacheRoot, ec);
    if (failures == 0) std::puts("google_drive_app_list_tests: ALL PASS");
    return failures == 0 ? 0 : 1;
}
