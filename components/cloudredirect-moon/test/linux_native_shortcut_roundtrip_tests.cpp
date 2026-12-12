#include "app_state.h"
#include "batch_tracker.h"
#include "cloud_intercept.h"
#include "cloud_provider_base.h"
#include "cloud_storage.h"
#include "cloud_work_queue.h"
#include "file_util.h"
#include "json.h"
#include "local_disk_provider.h"
#include "local_metadata_store.h"
#include "local_storage.h"
#include "pending_ops_journal.h"
#include "rpc_handlers.h"
#include "shortcut_access.h"
#include "shortcut_save_key.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace CloudStorage;
using namespace CloudIntercept;

static std::atomic<bool> authorized{true};

struct TestProvider final : LocalDiskProvider {
    const std::thread::id rpcThread = std::this_thread::get_id();
    std::atomic<bool> failState{false}, failBlob{false}, revokeAfterUpload{false}, incomplete{false};
    std::atomic<int> uploadCalls{0}, stateOrBlobUploads{0};
    bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
        const bool isState = path.ends_with(kStateFilename);
        if (isState || path.find("/blobs/") != std::string::npos) ++stateOrBlobUploads;
        if (isState && failState) return false;
        constexpr auto requiredBudget = std::chrono::seconds(12);
        if (std::this_thread::get_id() == rpcThread && path.ends_with(kFileTokensFilename) &&
            ProviderDeadline::Limit(requiredBudget) < requiredBudget) return false;
        return LocalDiskProvider::Upload(path, data, len);
    }
    bool UploadBatch(const std::vector<UploadItem>& items) override {
        ++uploadCalls;
        if (failBlob) return false;
        const bool result = LocalDiskProvider::UploadBatch(items);
        if (revokeAfterUpload) authorized = false;
        return result;
    }
    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& files, bool* complete) override {
        const bool result = LocalDiskProvider::ListChecked(prefix, files, complete);
        if (incomplete && complete) *complete = false;
        return result;
    }
};

struct Fixture {
    fs::path root;
    bool storageInitialized = false;
    ~Fixture() {
        if (storageInitialized) CloudStorage::Shutdown();
        std::error_code error;
        fs::remove_all(root, error);
    }
};

int main() {
    char tmp[] = "/tmp/stm-shortcut-roundtrip-XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    Fixture fixture{fs::canonical(tmp)};
    const auto home = fixture.root / "home";
    const auto providerRoot = fixture.root / "provider";
    const auto config = home / ".config/CloudRedirect";
    const auto storage = config / "storage";
    const auto steam = home / "fixture-steam";
    fs::create_directories(steam);
    fs::create_directories(storage);
    setenv("HOME", home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", config.parent_path().c_str(), 1);
    setenv("XDG_DATA_HOME", (home / ".local/share").c_str(), 1);
    setenv("XDG_STATE_HOME", (home / ".local/state").c_str(), 1);

    constexpr uint32_t account = 77, app = 0xf0000001u;
    constexpr uint64_t change = 1;
    constexpr ShortcutSaveKey::SteamPath steamPath{ShortcutSaveKey::DataToken, "Steam/Example Game/Saves"};
    const auto grantFor = [](uint64_t generation, uint64_t revision = 0) {
        return ShortcutAccess::Grant{(generation << 32) | account, account, app, revision};
    };
    const auto checkAuthorized = [](const ShortcutAccess::Grant&) noexcept { return authorized.load(); };
    ShortcutAccess::Scope scope(grantFor(1), checkAuthorized, steamPath);
    const auto alias = ShortcutSaveKey::Alias(account, app);
    const std::string save = "profiles/save slot/profile 1.sav";
    const auto key = alias + '/' + save;
    const auto wireName = [&](std::string_view logical) {
        std::string wire(steamPath.token);
        wire.append(steamPath.directory);
        wire += '/';
        wire.append(ShortcutSaveKey::Relative(account, app, logical));
        return wire;
    };
    const auto relativeApp = std::to_string(account) + "/" + std::to_string(app);
    const std::vector<uint8_t> bytes{0, 0x58, 0x59, 0x5a, 0xff};
    const auto sha = FileUtil::SHA1(bytes.data(), bytes.size());
    const auto digest = ShaToHex(sha);

    auto provider = std::make_unique<TestProvider>();
    auto* remote = provider.get();
    if (!provider->Init(providerRoot.string())) return 1;
    CloudStorage::Init(config.string() + '/', std::move(provider));
    fixture.storageInitialized = true;
    LocalStorage::Init(storage.string());
    LocalMetadataStore::Init(storage.string());
    PendingOpsJournal::Init(storage.string());
    SetSteamPath(steam.string());
    SetAccountId(account);
    LocalStorage::InitApp(account, app);
    LocalMetadataStore::InitApp(account, app);

    int failures = 0;
    const auto check = [&](bool value, const char* description) {
        if (!value) {
            std::fprintf(stderr, "FAIL: %s\n", description);
            ++failures;
        }
    };
    const auto content = [](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), {});
    };

    const auto parse = [](const PB::Writer& body) { return PB::Parse(body.Data().data(), body.Size()); };
    const auto begin = [&](const std::string& name, bool deleting = false) -> uint64_t {
        PB::Writer request;
        request.WriteVarint(1, app);
        request.WriteString(deleting ? 4 : 3, wireName(name));
        const auto reply = HandleBeginBatch(app, parse(request));
        const auto result = parse(reply.body);
        const auto* id = PB::FindField(result, 1);
        check(reply.eresult == kEResultOK && id && id->varintVal, "begin batch");
        return id ? id->varintVal : 0;
    };
    const auto complete = [&](uint64_t id, uint32_t result = 1) {
        PB::Writer request;
        request.WriteVarint(1, app);
        request.WriteVarint(2, id);
        request.WriteVarint(3, result);
        return HandleCompleteBatch(app, parse(request)).eresult;
    };
    const auto stage = [&](const std::string& name) {
        const auto id = begin(name);
        PB::Writer request;
        request.WriteVarint(1, app);
        request.WriteVarint(2, bytes.size());
        request.WriteVarint(3, bytes.size());
        request.WriteBytes(4, sha.data(), sha.size());
        request.WriteVarint(5, 100);
        request.WriteString(6, wireName(name));
        const auto reply = HandleBeginFileUpload(app, parse(request));
        const auto file = BatchTracker_ShortcutFile(account, app, name);
        check(reply.eresult == kEResultOK && file.batchId == id && file.expected.sha == sha &&
              file.expected.size == bytes.size() && ShortcutAccess::Valid(file.grant), "announce exact PUT");
        PB::Writer commit;
        commit.WriteVarint(1, 1);
        commit.WriteVarint(2, app);
        commit.WriteBytes(3, sha.data(), sha.size());
        commit.WriteString(4, wireName(name));
        check(!BatchTracker_Put(file, name, {1, 2}) && HandleCommitFileUpload(app, parse(commit)).eresult == kEResultFail,
              "wrong or missing PUT cannot reuse cached bytes");
        const auto calls = remote->uploadCalls.load();
        const bool stored = BatchTracker_Put(file, name, bytes);
        check(remote->uploadCalls == calls + 1, "provider transfer happens during PUT");
        if (remote->failBlob || remote->revokeAfterUpload) {
            check(!stored && HandleCommitFileUpload(app, parse(commit)).eresult == kEResultFail,
                  "failed or revoked PUT cannot authorize a commit");
        } else {
            check(stored && HandleCommitFileUpload(app, parse(commit)).eresult == kEResultOK &&
                  !BatchTracker_Put(file, name, bytes) && remote->uploadCalls == calls + 1,
                  "only the authorized PUT can be consumed, once");
        }
        return id;
    };
    const auto blockingFile = providerRoot / relativeApp / "blobs";
    fs::create_directories(blockingFile.parent_path());
    std::ofstream(blockingFile) << "old";
    check(!remote->Upload(relativeApp + "/blobs/" + key + '/' + digest, bytes.data(), bytes.size()) &&
          fs::is_regular_file(blockingFile) && content(blockingFile) == std::vector<uint8_t>{'o','l','d'},
          "folder provider must not remove older files to make room for shortcut CAS");
    fs::remove(blockingFile);
    const auto first = begin(key);
    check(complete(0) == kEResultFail && complete(first + 1) == kEResultFail &&
          BatchTracker_ActiveId(account, app) == first, "bad batch IDs cannot consume the active batch");
    check(complete(first) == kEResultFail && PendingOpsJournal::HasPendingUpload(account, app),
          "missing declared upload fails and stays pending");
    check(complete(stage(key), 2) == kEResultFail, "Steam transfer failure is not success");
    const auto previous = stage(key);
    {
        ShortcutAccess::Scope reconnect(grantFor(2), checkAuthorized);
        check(complete(previous) == kEResultFail, "same account cannot inherit a previous generation's batch");
    }
    {
        ShortcutAccess::Scope toggled(grantFor(1, 2), checkAuthorized);
        check(complete(previous) == kEResultFail, "disabling then re-enabling invalidates the previous grant");
    }
    const std::vector<uint8_t> wrong{0x42};
    const auto changed = stage(key);
    check(LocalStorage::WriteFileNoIncrement(account, app, key, wrong.data(), wrong.size()) &&
          complete(changed) == kEResultFail, "staged bytes cannot change under the announced SHA");
    remote->failBlob = true;
    check(complete(stage(key)) == kEResultFail, "provider PUT failure never publishes a manifest");
    remote->failBlob = false;
    remote->revokeAfterUpload = true;
    check(complete(stage(key)) == kEResultFail, "revoked during provider upload");
    remote->revokeAfterUpload = false;
    authorized = true;
    remote->incomplete = true;
    check(complete(stage(key)) == kEResultFail, "incomplete provider listing cannot commit");
    remote->incomplete = false;
    remote->failState = true;
    check(complete(stage(key)) == kEResultFail && PendingOpsJournal::HasPendingUpload(account, app),
          "failed state write is reported synchronously");
    remote->failState = false;
    check(LocalStorage::GetChangeNumber(account, app) == 0 && LoadLocalManifest(account, app).empty() &&
          !ManifestSnapshotExists(account, app, change) && FetchCloudState(account, app).status == StateFetchStatus::NotFound,
          "failed commits never publish or advance local state");
    const auto batch = stage(key);
    const auto callsBeforeCommit = remote->uploadCalls.load();
    // Reproduce a file_tokens upload that cannot fit in CompleteBatch's RPC budget without waiting.
    const auto commitResult = [&] {
        ProviderDeadline deadline(std::chrono::seconds(10));
        return complete(batch);
    }();
    check(commitResult == kEResultOK && complete(batch) == kEResultFail &&
          LocalStorage::GetChangeNumber(account, app) == change && !PendingOpsJournal::HasPendingUpload(account, app),
          "one synchronous committed batch, no duplicate completion");

    const auto remoteBlob = providerRoot / relativeApp / "blobs" / save / digest;
    check(content(remoteBlob) == bytes && !fs::exists(providerRoot / relativeApp / "blobs" / ".stm-shortcut-cloud"),
          "provider stores the original bytes at the exact save-relative path and SHA-1");
    const auto text = [&](std::string_view name) {
        const auto data = content(providerRoot / relativeApp / name);
        return std::string(data.begin(), data.end());
    };
    const auto committedState = text(kStateFilename);
    const auto published = Json::Parse(committedState);
    check(published["cn"].integer() == static_cast<int64_t>(change) && published["files"][save]["sha"].str() == digest,
          "CompleteBatch synchronously publishes the exact save and CN");
    const auto mirrorsMatch = [&] {
        return text(kCNFilename) == std::to_string(change) && text(kRootTokenFilename) == "%LinuxXdgDataHome%\n" &&
               text(kFileTokensFilename) == save + "\t%LinuxXdgDataHome%\n";
    };
    CloudWorkQueue::DrainQueue();
    check(mirrorsMatch(), "all three mirrors match the commit despite the short RPC budget");
    check(remote->uploadCalls.load() == callsBeforeCommit, "completion and mirroring do not repeat the PUT");
    const auto changelist = HandleGetChangelist(app, {});
    const auto fields = PB::Parse(changelist.body.Data().data(), changelist.body.Size());
    const auto* changeNumber = PB::FindField(fields, 1);
    const auto* file = PB::FindField(fields, 2);
    check(changelist.eresult == kEResultOK && changeNumber && changeNumber->varintVal == change &&
          PB::GetString(fields, 4) == "%LinuxXdgDataHome%Steam/Example Game/Saves/profiles/save slot/",
          "native response uses the real XDG directory and exact save subfolders");
    if (file) {
        const auto metadata = PB::Parse(file->data, file->dataLen);
        const auto* reportedSha = PB::FindField(metadata, 2);
        check(PB::GetString(metadata, 1) == "profile 1.sav" && reportedSha && reportedSha->dataLen == sha.size() &&
              std::equal(sha.begin(), sha.end(), reportedSha->data), "native response identifies the exact save and SHA");
    } else {
        check(false, "native response includes the file");
    }

    PB::Writer download;
    download.WriteString(2, wireName(key));
    const auto link = HandleFileDownload(app, parse(download));
    check(link.eresult == kEResultOK && PB::GetString(parse(link.body), 8).find("Example%20Game") == std::string::npos,
          "serve the announced version within this session without exposing the physical path to the blob listener");
    for (const auto& other : {"%LinuxHome%" + key, "%LinuxXdgDataHome%Steam/Example Game/Saves Copy/" + save,
                              "%LinuxHome%Steam/Example Game/Saves/" + save}) {
        PB::Writer wrongName;
        wrongName.WriteString(2, other);
        check(HandleFileDownload(app, parse(wrongName)).eresult == kEResultFail,
              "the previous alias, a neighboring path or a different root do not authorize a download");
    }
    {
        ShortcutAccess::Scope reconnect(grantFor(2), checkAuthorized);
        check(HandleFileDownload(app, parse(download)).eresult == kEResultFail,
              "a reconnect cannot inherit the previous session's download inventory");
    }

    // Finish any work triggered by the first changelist before seeding a stale mirror.
    CloudWorkQueue::DrainQueue();
    const auto callsBeforeRepair = remote->uploadCalls.load();
    const auto uploadsBeforeRepair = remote->stateOrBlobUploads.load();
    const std::string staleFileTokens = "profiles/old.sav\t%LinuxXdgDataHome%\n";
    std::ofstream(providerRoot / relativeApp / kFileTokensFilename, std::ios::binary | std::ios::trunc) << staleFileTokens;
    check(text(kFileTokensFilename) == staleFileTokens, "overwrite only the fixture's published file-token mirror");
    {
        ShortcutAccess::Scope reconnect(grantFor(3), checkAuthorized, steamPath);
        const auto refreshed = HandleGetChangelist(app, {});
        const auto refreshedFields = parse(refreshed.body);
        const auto* refreshedCN = PB::FindField(refreshedFields, 1);
        check(refreshed.eresult == kEResultOK && refreshedCN && refreshedCN->varintVal == change,
              "new generation reads the canonical changelist despite a stale mirror");
    }
    CloudWorkQueue::DrainQueue();
    check(mirrorsMatch(), "a valid changelist repairs the stale file-token mirror from canonical state");
    check(text(kStateFilename) == committedState && content(remoteBlob) == bytes &&
          remote->uploadCalls.load() == callsBeforeRepair && remote->stateOrBlobUploads.load() == uploadsBeforeRepair,
          "mirror repair does not republish canonical state or resend save blobs");

    // A different local cache or corrupt provider copy must never be substituted
    // for the SHA Steam received. No Steam process is needed to test this.
    check(LocalStorage::WriteFileNoIncrement(account, app, key, wrong.data(), wrong.size()), "install an unrelated cache copy");
    bool found = false;
    check(RetrieveBlob(account, app, key, &found, digest) == bytes && found, "restore the exact provider data, not the wrong cache copy");
    const auto legacyKey = relativeApp + "/blobs/" + key + '/' + digest;
    check(remote->Upload(legacyKey, bytes.data(), bytes.size()) && fs::remove(remoteBlob),
          "create a fixture with only the previous nested blob");
    auto legacyState = published;
    legacyState.objVal.erase("shortcut_relative_paths");
    auto& legacyFiles = legacyState.objVal.at("files").objVal;
    legacyFiles.emplace(key, legacyFiles.at(save));
    legacyFiles.erase(save);
    const auto stateKey = CloudMetadataPath(account, app, kStateFilename);
    const auto putState = [&](const Json::Value& state) {
        const auto body = Json::Stringify(state);
        return remote->Upload(stateKey, reinterpret_cast<const uint8_t*>(body.data()), body.size());
    };
    check(putState(legacyState) && FetchCloudState(account, app).state.files.contains(key) &&
          RetrieveBlob(account, app, key, &found, digest) == bytes && found,
          "previous native manifest and blob are restored without copying or deleting them");
    check(putState(published) && remote->Upload(relativeApp + "/blobs/" + save + '/' + digest, wrong.data(), wrong.size()),
          "simulate a corrupt new key coexisting with an older valid copy");
    check(RetrieveBlob(account, app, key, &found, digest).empty() && !found,
          "do not mask a corrupted current provider blob with a legacy copy");

    const auto manifest = providerRoot / CloudMetadataPath(account, app, "state.cloudredirect");
    const auto original = content(manifest);
    const auto second = alias + "/other.sav";
    check(complete(stage(second)) == kEResultFail && content(manifest) == original,
          "another name with the same SHA cannot hide a truncated CAS blob");
    check(remote->Upload(relativeApp + "/blobs/" + save + '/' + digest, bytes.data(), bytes.size()), "restore provider copy");
    const auto stale = stage(second);
    auto concurrent = FetchCloudState(account, app).state;
    concurrent.cn = change + 1;
    check(PublishCloudState(account, app, concurrent, true) && complete(stale) == kEResultFail &&
          LocalStorage::GetChangeNumber(account, app) == change, "equal target CN from another writer is not our commit");
    const auto deletion = begin(key, true);
    PB::Writer erase;
    erase.WriteString(2, wireName(key));
    check(HandleDeleteFile(app, parse(erase)).eresult == kEResultOK && HasLocalBlob(account, app, key),
          "delete remains staged before completion");
    check(complete(deletion) == kEResultOK && FetchCloudState(account, app).state.files.empty() &&
          !HasLocalBlob(account, app, key) && content(remoteBlob) == bytes, "explicit delete commits, no shortcut GC");
    CloudWorkQueue::DrainQueue();
    auto foreign = FetchCloudState(account, app).state;
    foreign.session = {100, "other machine", 12345, "active"};
    check(PublishCloudState(account, app, foreign, true), "seed foreign session");
    PB::Writer launch;
    launch.WriteVarint(2, 200);
    const auto conflict = HandleLaunchIntent(app, parse(launch));
    check(conflict.eresult == kEResultDisabled && PB::FindField(parse(conflict.body), 1) &&
          FetchCloudState(account, app).state.session.clientId == 100, "preserve Steam's pending-operation conflict");
    launch.WriteVarint(4, 1);
    remote->failState = true;
    check(HandleLaunchIntent(app, parse(launch)).eresult == kEResultFail, "failure overriding a lock is not success");
    remote->failState = false;
    check(HandleLaunchIntent(app, parse(launch)).eresult == kEResultOK, "explicit play-anyway acquires the lock");
    ReleaseCloudSession(account, app, 0);
    std::thread unscoped([&] { ReleaseCloudSession(account, app, 200); });
    unscoped.join();
    authorized = false;
    ReleaseCloudSession(account, app, 200);
    check(HandleGetChangelist(app, {}).eresult == kEResultFail, "disabled access cannot serve an inventory");
    authorized = true;
    check(FetchCloudState(account, app).state.session.clientId == 200, "unscoped, zero ID or revoked release rejected");
    PB::Writer exit;
    exit.WriteVarint(2, 200);
    exit.WriteVarint(3, 1);
    exit.WriteVarint(4, 1);
    HandleShortcutExitSync(account, app, parse(exit));
    check(!FetchCloudState(account, app).state.hasActiveSession(), "authorized inline ExitSync releases the lock");
    const auto oldInventory = SerializeState(CloudAppState{});
    std::ofstream(manifest, std::ios::binary | std::ios::trunc) << oldInventory;
    check(HandleGetChangelist(app, {}).eresult == kEResultFail, "legacy state returns an RPC error, not an empty inventory");
    check(content(manifest) == std::vector<uint8_t>(oldInventory.begin(), oldInventory.end()), "legacy state remains untouched");
    if (!failures) std::puts("native shortcut RPC and folder-provider round trip: PASS");
    return failures ? 1 : 0;
}
