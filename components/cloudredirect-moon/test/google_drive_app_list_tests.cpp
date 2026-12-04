#include "google_drive_provider.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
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
                     const std::string&, const std::vector<std::string>&) override {
        CHECK(std::strcmp(method, "GET") == 0, "catalog requests must be read-only");
        CHECK(path.find("/drive/v3/files?") == 0, "catalog only lists Drive folders");
        size_t next = urls.size();
        urls.push_back(path);
        CHECK(next < m_responses.size(), "unexpected network request");
        return next < m_responses.size() ? m_responses[next] : HttpResp{500};
    }

    HttpResp RequestUrl(const char*, const std::string&, const std::string&,
                        const std::vector<std::string>&) override {
        CHECK(false, "unexpected direct URL request");
        return HttpResp{500};
    }

    HttpResp AuthenticatedGetWithRedirect(const std::string&, const std::string&,
                                         const std::string&) override {
        CHECK(false, "unexpected blob download");
        return HttpResp{500};
    }

    std::vector<std::string> urls;

private:
    std::vector<HttpResp> m_responses;
};

class DriveTestProvider final : public GoogleDriveProvider {
public:
    explicit DriveTestProvider(std::vector<HttpResp> responses, const char* refresh = "test-login") {
        m_transport = std::make_unique<ScriptedTransport>(std::move(responses));
        m_tok.access = "test-access";
        m_tok.refresh = refresh;
        m_tok.expiresAt = (std::numeric_limits<int64_t>::max)();
    }

    const auto& Urls() const { return static_cast<ScriptedTransport&>(*m_transport).urls; }
};

int main() {
    char temp[] = "/tmp/cloudredirect-app-list-XXXXXX";
    if (!mkdtemp(temp)) {
        std::perror("mkdtemp");
        return 1;
    }
    const std::string cacheRoot = temp;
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
    fs::remove_all(cacheRoot, ec);
    if (failures == 0) std::puts("google_drive_app_list_tests: ALL PASS");
    return failures == 0 ? 0 : 1;
}
