#include "app_state.h"
#include "batch_tracker.h"
#include "cloud_provider_base.h"
#include "cloud_storage.h"
#include "cloud_work_queue.h"
#include "file_util.h"
#include "s3_provider.h"
#include "shortcut_access.h"
#include "shortcut_save_key.h"

#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>

using namespace std::chrono_literals;
using namespace CloudStorage;

static void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static void check_transport(const char* host) {
    auto transport = CreateHttpTransport("[Test]");
    check(transport->Init(), "initialize transport");
    TransportOptions opts;
    opts.allowInsecureHttp = true;
    transport->SetOptions(opts);

    const auto redirected = transport->AuthenticatedGetWithRedirect(host, "/transport/auth", "Authorization: Bearer fixture-only");
    check(redirected.status == 200 && redirected.body == "redirected", "follow redirects without Authorization");
    const auto noFollow = transport->Request("GET", host, "/transport/redirect", {}, {});
    check(noFollow.status == 302 && noFollow.location.ends_with("/transport/data"), "restore redirect and header capture options");

    // The fake endpoint only replies once both requests are outstanding.
    HttpUtil::HttpResp a, b;
    {
        std::jthread first([&] { a = transport->Request("GET", host, "/transport/a", {}, {}); });
        std::jthread second([&] { b = transport->Request("GET", host, "/transport/b", {}, {}); });
    }
    check(a.status == 200 && a.body == "/transport/a" && b.status == 200 && b.body == "/transport/b",
          "parallel requests on one transport must have independent handles and buffers");
}

static void roundtrip(S3Provider& provider) {
    constexpr uint32_t account = 77, app = 0xf0000001u;
    const ShortcutAccess::Grant grant{1, account, app};
    ShortcutAccess::Scope scope(grant, [](const ShortcutAccess::Grant&) noexcept { return true; });
    const auto base = FetchCloudStateForServe(account, app);
    check(base.status == StateFetchStatus::NotFound, "expected an empty bucket");

    const auto name = ShortcutSaveKey::Alias(account, app) + "/slot 1.sav";
    std::vector<uint8_t> bytes{0, 'S', '3', 0xff};
    const auto sha = FileUtil::SHA1(bytes.data(), bytes.size());
    const CloudIntercept::ShortcutFile file{1, grant, {sha, bytes.size(), 123}};
    check(UploadShortcutBlob(file, name, bytes), "upload shortcut blob");
    CloudAppState state;
    state.cn = 1;
    state.files[name] = {sha, file.expected.timestamp, bytes.size()};
    const auto old = std::to_string(account) + '/' + std::to_string(app) + "/blobs/old/slot 1.sav/" + ShaToHex(sha);
    check(provider.Upload(old, bytes.data(), bytes.size()), "seed a retired key with identical bytes");
    const std::vector<ICloudProvider::FileInfo> obsolete{{old, bytes.size()}};
    check(!provider.RetireShortcutBlobs(account, app, obsolete, [] { return false; }), "respect revoked grant");
    check(provider.RetireShortcutBlobs(account, app, obsolete, [] { return true; }), "retire exact S3 key");
    check(PublishCloudState(account, app, state, false, &base), "verify blob and publish state");
    CloudWorkQueue::DrainQueue();

    static unsigned pulses = 0;
    {
        ProviderDeadline accountReads(+[]() noexcept { ++pulses; });
        check(ProviderDeadline::Limit(30s) == 30s, "account reads alone must not impose a network deadline");
    }
    // The server stalls the first GET after compatibility mirrors are ready. The same budget
    // must cover curl, S3 retry backoff (at least 1 s) and the fallback HEAD.
    {
        const auto start = std::chrono::steady_clock::now();
        ProviderDeadline deadline(250ms);
        ProviderDeadline accountReads(+[]() noexcept { ++pulses; });
        const auto slow = FetchCloudStateForServe(account, app);
        check(pulses > 1, "the owner services account reads throughout a delayed manifest request");
        const auto elapsed = std::chrono::steady_clock::now() - start;
        std::printf("metadata GET: %lld ms (250 ms budget)\n",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
        check(slow.status == StateFetchStatus::FetchFailed, "delayed read must fail, not report missing state");
        check(elapsed >= 200ms && elapsed < 900ms, "metadata read did not respect the shared deadline");
    }
    check(!ProviderDeadline::HasWaitPump(), "account wait pump leaked out of scope");
    check(ProviderDeadline::Limit(30s) == 30s, "deadline leaked out of scope");
    const auto restored = FetchCloudStateForServe(account, app);
    check(restored.status == StateFetchStatus::Ok && restored.state == state, "read state after timeout");
    bool found = false;
    const auto digest = ShaToHex(restored.state.files.at(name).sha);
    check(RetrieveBlob(account, app, name, &found, digest) == bytes && found, "download exact SHA-1 blob");
}

int main(int argc, char** argv) {
    if (argc != 3) return 1;
    try {
        check_transport(argv[2]);
        auto provider = std::make_unique<S3Provider>();
        check(provider->Init(std::string(argv[1]) + "/s3.json"), "initialize S3 provider");
        auto* active = provider.get();
        CloudStorage::Init(argv[1], std::move(provider));
        roundtrip(*active);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        CloudStorage::Shutdown();
        return 1;
    }
    CloudStorage::Shutdown();
    return 0;
}
