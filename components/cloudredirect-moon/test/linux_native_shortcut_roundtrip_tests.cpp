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
#include "shortcut_identity.h"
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
    std::atomic<int> retireCalls{0}, failRetireThrough{0};
    std::function<void()> beforeRetire;
    bool RetireShortcutBlobs(uint32_t accountId, uint32_t appId, const std::vector<FileInfo>& obsolete,
                             const std::function<bool()>& stillCurrent) override {
        if (++retireCalls <= failRetireThrough) return false;
        if (beforeRetire) beforeRetire();
        return LocalDiskProvider::RetireShortcutBlobs(accountId, appId, obsolete, stillCurrent);
    }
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
    const auto begin = [&](const std::string& name, bool deleting = false, const std::string& old = {}) -> uint64_t {
        PB::Writer request;
        request.WriteVarint(1, app);
        request.WriteString(deleting ? 4 : 3, wireName(name));
        if (!old.empty()) request.WriteString(4, wireName(old));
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
    const auto stage = [&](const std::string& name, const std::string& old = {}) {
        const auto id = begin(name, false, old);
        if (!old.empty()) {
            PB::Writer erase;
            erase.WriteString(2, wireName(old));
            check(HandleDeleteFile(app, parse(erase)).eresult == kEResultOK, "stage old name in a rename");
        }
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
    check(HandleGetChangelist(app, {}).eresult == kEResultOK && ShortcutDownloadMatches(account, app, key, digest),
          "old download is advertised before deletion");
    CloudWorkQueue::DrainQueue();
    const auto deletion = begin(key, true);
    PB::Writer erase;
    erase.WriteString(2, wireName(key));
    check(HandleDeleteFile(app, parse(erase)).eresult == kEResultOK && HasLocalBlob(account, app, key),
          "delete remains staged before completion");
    check(complete(deletion) == kEResultOK && FetchCloudState(account, app).state.files.empty() &&
          !HasLocalBlob(account, app, key) && HandleFileDownload(app, parse(download)).eresult == kEResultFail &&
          !ShortcutDownloadMatches(account, app, key, digest), "explicit delete commits and revokes stale GETs");
    CloudWorkQueue::DrainQueue();
    check(!fs::exists(blockingFile / "profiles") && !fs::exists(providerRoot / legacyKey) &&
          content(blockingFile / "other.sav" / digest) == bytes,
          "empty inventory retires both exact CAS layouts, but not an interrupted PUT with the same hash");

    const auto v1 = alias + "/v1/slot.dat", v2 = alias + "/v2/slot.dat";
    const auto oldPath = blockingFile / "v1/slot.dat" / digest;
    const auto newPath = blockingFile / "v2/slot.dat" / digest;
    check(complete(stage(v1)) == kEResultOK, "commit initial version");
    CloudWorkQueue::DrainQueue();
    remote->failState = true;
    check(complete(stage(v2, v1)) == kEResultFail, "rename with failed publication");
    CloudWorkQueue::DrainQueue();
    check(content(oldPath) == bytes && HasLocalBlob(account, app, v1), "failed rename retains the old save");
    remote->failState = false;
    const auto backup = blockingFile / "v1/manual.backup";
    std::ofstream(backup) << "unmanaged";
    remote->beforeRetire = [] { authorized = false; };
    check(complete(stage(v2, v1)) == kEResultOK, "commit same-hash rename");
    CloudWorkQueue::DrainQueue();
    check(!authorized && content(oldPath) == bytes, "revocation prevents delayed deletion");
    authorized = true;
    remote->beforeRetire = {};
    auto current = FetchCloudState(account, app).state;
    check(current.files.size() == 1 && current.files.contains(v2), "only the new name is active");
    remote->incomplete = true;
    check(!CleanupShortcutHistory(account, app, current.cn) && content(oldPath) == bytes,
          "incomplete CAS listing forbids cleanup");
    remote->incomplete = false;
    auto changedState = current;
    ++changedState.cn;
    remote->beforeRetire = [&] { check(PublishCloudState(account, app, changedState, true), "seed newer CN"); };
    check(!CleanupShortcutHistory(account, app, current.cn) && content(oldPath) == bytes,
          "recheck live state immediately before mutation");
    remote->beforeRetire = {};
    check(complete(stage(v2)) == kEResultOK, "later batch can retry previous cleanup");
    CloudWorkQueue::DrainQueue();
    check(!fs::exists(oldPath.parent_path()) && content(newPath) == bytes && fs::exists(backup),
          "history catches up old version, preserving unknown siblings and renamed data");
    fs::remove(backup);
    check(CleanupShortcutHistory(account, app, LocalStorage::GetChangeNumber(account, app)) &&
          !fs::exists(blockingFile / "v1"), "retry removes empty remnants without deleting blobs root");
    auto inactive = Json::Parse(text(kStateFilename));
    inactive.objVal["files"].objVal["v2/slot.dat"].objVal["ps"] = Json::Number(2);
    check(putState(inactive), "seed deleted record");
    const auto deletedView = HandleGetChangelist(app, {});
    check(deletedView.eresult == kEResultOK && !PB::FindField(parse(deletedView.body), 2) &&
          !ShortcutDownloadMatches(account, app, v2, digest), "inactive saves are not offered for download");
    CloudWorkQueue::DrainQueue();
    inactive.objVal["files"].objVal["v2/slot.dat"].objVal.erase("ps");
    check(putState(inactive), "restore active save");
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
    CloudWorkQueue::DrainQueue();

    // A game can rename a whole subtree while Steam announces only the upload.
    const auto saves = home / ".local/share" / steamPath.directory;
    fs::create_directories(saves / "v2");
    fs::copy_file(newPath, saves / "v2/slot.dat");
    std::ofstream(saves / "steam_autocloud.vdf") << "fixture";
    std::ofstream(config / "app-sync.json") << "{\"shortcuts\":{\"" << account << "\":{\"" << app
        << "\":{\"enabled\":true,\"path\":\"" << saves.string() << "\"}}}}";
    PB::Writer play;
    play.WriteVarint(2, 200);
    check(HandleLaunchIntent(app, parse(play)).eresult == kEResultOK, "observe verified game root at launch");
    fs::rename(saves / "v2", saves / "v3");
    const auto v3 = alias + "/v3/slot.dat";
    check(complete(stage(v3)) == kEResultOK, "upload version without native deletion");
    CloudWorkQueue::DrainQueue();
    const auto renamed = FetchCloudState(account, app).state;
    check(renamed.files.size() == 1 && renamed.files.contains(v3) && content(newPath) == bytes,
          "confirmed rename removes unreported old path from inventory, but session protects the remote copy");
    const auto beforeRelease = remote->retireCalls.load();
    remote->failRetireThrough = beforeRelease + 1;
    HandleShortcutExitSync(account, app, parse(exit));
    CloudWorkQueue::DrainQueue();
    check(remote->retireCalls == beforeRelease + 2 && !fs::exists(blockingFile / "v2") &&
          content(blockingFile / "v3/slot.dat" / digest) == bytes && content(saves / "v3/slot.dat") == bytes,
          "session release retries a transient cleanup failure, preserving the current folder and game bytes");

    check(HandleLaunchIntent(app, parse(play)).eresult == kEResultOK, "observe root before an unsafe scan");
    fs::rename(saves / "v3", saves / "v4");
    fs::create_directory_symlink(fixture.root, saves / "link");
    check(complete(stage(alias + "/v4/slot.dat")) == kEResultOK && FetchCloudState(account, app).state.files.contains(v3),
          "an unexpected symlink disables inference, not the declared upload");
    HandleShortcutExitSync(account, app, parse(exit));
    CloudWorkQueue::DrainQueue();
    fs::remove(saves / "link");
    check(HandleLaunchIntent(app, parse(play)).eresult == kEResultOK, "launch on an incomplete client");
    fs::rename(saves / "v4", saves / "v5");
    check(complete(stage(alias + "/v5/slot.dat")) == kEResultOK && FetchCloudState(account, app).state.files.size() == 3,
          "a partial launch inventory cannot retire saves from another PC");
    HandleShortcutExitSync(account, app, parse(exit));
    CloudWorkQueue::DrainQueue();
    const auto oldInventory = SerializeState(CloudAppState{});
    std::ofstream(manifest, std::ios::binary | std::ios::trunc) << oldInventory;
    check(HandleGetChangelist(app, {}).eresult == kEResultFail, "legacy state returns an RPC error, not an empty inventory");
    check(content(manifest) == std::vector<uint8_t>(oldInventory.begin(), oldInventory.end()), "legacy state remains untouched");

    // Cross-PC portable shortcut identity: two different local Steam AppIDs
    // converge on the same deterministic cloudAppId, with fail-closed collision protection.
    {
        constexpr uint32_t localPcA = 0xf0000010u;
        constexpr uint32_t localPcB = 0xf0000020u;
        constexpr uint32_t localPcC = 0xf0000030u;
        const std::string normKey = ShortcutIdentity::NormalizeKey("Hollow Knight");
        const uint32_t portableCloud = ShortcutIdentity::DeriveCloudId(normKey);
        const auto portableAlias = ShortcutSaveKey::Alias(account, portableCloud);
        const std::string relFile = "saves/slot1.dat";
        const std::string logicalKey = portableAlias + "/" + relFile;
        const std::vector<uint8_t> pcABytes{'h', 'k', '-', 's', 'a', 'v', 'e', '1'};
        const auto pcASha = FileUtil::SHA1(pcABytes.data(), pcABytes.size());
        const auto pcADigest = ShaToHex(pcASha);

        LocalStorage::InitApp(account, portableCloud);
        LocalMetadataStore::InitApp(account, portableCloud);

        // PC A uploads from its own local Steam directory and localAppId.
        constexpr ShortcutSaveKey::SteamPath pathPcA{ShortcutSaveKey::NativeToken, "Games/PC-A/HollowKnight"};
        const ShortcutAccess::Grant grantA{(2ull << 32) | account, account, localPcA, 1, portableCloud};
        {
            ShortcutAccess::Scope scopeA(grantA, checkAuthorized, pathPcA, normKey, "Hollow Knight");
            const std::string wireA = std::string(pathPcA.token) + std::string(pathPcA.directory) + "/" + relFile;

            PB::Writer begReq;
            begReq.WriteVarint(1, localPcA);
            begReq.WriteString(3, wireA);
            const auto begRes = HandleBeginBatch(localPcA, parse(begReq));
            const auto begFields = parse(begRes.body);
            const auto* batchIdField = PB::FindField(begFields, 1);
            check(begRes.eresult == kEResultOK && batchIdField && batchIdField->varintVal,
                  "PC A portable BeginBatch succeeds");
            const uint64_t batchId = batchIdField ? batchIdField->varintVal : 0;

            PB::Writer upReq;
            upReq.WriteVarint(1, localPcA);
            upReq.WriteVarint(2, pcABytes.size());
            upReq.WriteVarint(3, pcABytes.size());
            upReq.WriteBytes(4, pcASha.data(), pcASha.size());
            upReq.WriteVarint(5, 1700001000);
            upReq.WriteString(6, wireA);
            const auto upRes = HandleBeginFileUpload(localPcA, parse(upReq));
            const auto putFile = BatchTracker_ShortcutFile(account, localPcA, logicalKey);
            check(upRes.eresult == kEResultOK && putFile.batchId == batchId &&
                  BatchTracker_Put(putFile, logicalKey, pcABytes),
                  "PC A portable PUT uploads blob under portable cloudAppId");

            PB::Writer commitReq;
            commitReq.WriteVarint(1, 1);
            commitReq.WriteVarint(2, localPcA);
            commitReq.WriteBytes(3, pcASha.data(), pcASha.size());
            commitReq.WriteString(4, wireA);
            check(HandleCommitFileUpload(localPcA, parse(commitReq)).eresult == kEResultOK,
                  "PC A portable CommitFileUpload succeeds");

            PB::Writer doneReq;
            doneReq.WriteVarint(1, localPcA);
            doneReq.WriteVarint(2, batchId);
            doneReq.WriteVarint(3, 1);
            check(HandleCompleteBatch(localPcA, parse(doneReq)).eresult == kEResultOK,
                  "PC A portable CompleteBatch publishes state under portable cloudAppId");
        }
        CloudWorkQueue::DrainQueue();

        const fs::path portableStatePath = providerRoot / CloudMetadataPath(account, portableCloud, kStateFilename);
        const fs::path portableBlobPath = providerRoot / (std::to_string(account) + "/" +
            std::to_string(portableCloud) + "/blobs/" + relFile + "/" + pcADigest);
        check(fs::is_regular_file(portableStatePath) && content(portableBlobPath) == pcABytes,
              "portable state and blob live under cloudAppId, not localPcA");
        check(!fs::exists(providerRoot / std::to_string(account) / std::to_string(localPcA)),
              "nothing written to localPcA provider folder");
        {
            std::ifstream f(portableStatePath, std::ios::binary);
            std::string raw((std::istreambuf_iterator<char>(f)), {});
            Json::Value st;
            check(Json::ParseStrict(raw, st) &&
                  st["shortcut_alias"].str() == portableAlias &&
                  st["shortcut_key"].str() == "hollow knight" &&
                  st["shortcut_name"].str() == "Hollow Knight",
                  "published portable state records alias, shortcut_key, and shortcut_name");
        }

        // Wipe local cache to simulate a clean PC B with a different localAppId and save directory.
        std::error_code rmEc;
        fs::remove_all(storage / std::to_string(account) / std::to_string(portableCloud), rmEc);
        LocalStorage::InitApp(account, portableCloud);
        LocalMetadataStore::InitApp(account, portableCloud);

        constexpr ShortcutSaveKey::SteamPath pathPcB{ShortcutSaveKey::DataToken, "PC-B/Hollow_Knight_Saves"};
        const ShortcutAccess::Grant grantB{(3ull << 32) | account, account, localPcB, 1, portableCloud};
        {
            ShortcutAccess::Scope scopeB(grantB, checkAuthorized, pathPcB, normKey, "Hollow Knight");
            const auto clRes = HandleGetChangelist(localPcB, {});
            const auto clFields = parse(clRes.body);
            const auto* cnField = PB::FindField(clFields, 1);
            const auto* prefixField = PB::FindField(clFields, 4);
            check(clRes.eresult == kEResultOK && cnField && cnField->varintVal == 1 &&
                  prefixField && std::string(reinterpret_cast<const char*>(prefixField->data), prefixField->dataLen) ==
                      "%LinuxXdgDataHome%PC-B/Hollow_Knight_Saves/saves/",
                  "PC B with different localAppId receives PC A changelist mapped to PC B path");

            const std::string wireB = std::string(pathPcB.token) + std::string(pathPcB.directory) + "/" + relFile;
            PB::Writer dlReq;
            dlReq.WriteVarint(1, localPcB);
            dlReq.WriteString(2, wireB);
            const auto dlRes = HandleFileDownload(localPcB, parse(dlReq));
            const auto dlFields = parse(dlRes.body);
            const auto* dlApp = PB::FindField(dlFields, 1);
            const auto* dlPath = PB::FindField(dlFields, 8);
            const std::string urlPath = dlPath
                ? std::string(reinterpret_cast<const char*>(dlPath->data), dlPath->dataLen) : "";
            check(dlRes.eresult == kEResultOK && dlApp && dlApp->varintVal == localPcB &&
                  urlPath.find("/download/" + std::to_string(account) + "/" + std::to_string(localPcB) + "/") == 0 &&
                  urlPath.find("&cloud=" + std::to_string(portableCloud)) != std::string::npos,
                  "PC B FileDownload returns localPcB wire appid and cloud query tag");

            bool dlFound = false;
            check(RetrieveBlob(account, localPcB, logicalKey, &dlFound, pcADigest) == pcABytes && dlFound,
                  "PC B RetrieveBlob fetches PC A bytes from portable cloudAppId");
        }

        // PC C with a mismatched shortcut_key pointing to the same cloudAppId must fail closed.
        const ShortcutAccess::Grant grantC{(4ull << 32) | account, account, localPcC, 1, portableCloud};
        {
            ShortcutAccess::Scope scopeC(grantC, checkAuthorized, pathPcB, "different game", "Different Game");
            check(HandleGetChangelist(localPcC, {}).eresult == kEResultFail,
                  "mismatched shortcut_key fails closed instead of mixing saves");
        }

        {
            ShortcutAccess::Scope scopeB(grantB, checkAuthorized, pathPcB, normKey, "Hollow Knight");
            const auto wire = std::string(pathPcB.token) + std::string(pathPcB.directory) + '/' + relFile;
            PB::Writer req;
            req.WriteString(4, wire);
            const auto start = HandleBeginBatch(localPcB, parse(req));
            const auto begun = parse(start.body);
            const auto* id = PB::FindField(begun, 1);
            PB::Writer del, done;
            del.WriteString(2, wire);
            done.WriteVarint(2, id ? id->varintVal : 0);
            done.WriteVarint(3, kEResultOK);
            const auto beforeDelete = remote->retireCalls.load();
            remote->failRetireThrough = beforeDelete + 3;
            check(start.eresult == kEResultOK && id && HandleDeleteFile(localPcB, parse(del)).eresult == kEResultOK &&
                  HandleCompleteBatch(localPcB, parse(done)).eresult == kEResultOK, "PC B commits deletion in portable slot");
            CloudWorkQueue::DrainQueue();
            check(remote->retireCalls == beforeDelete + 2 && content(portableBlobPath) == pcABytes &&
                  FetchCloudState(account, localPcB).state.files.empty(),
                  "a persistent cleanup failure stops after one retry without undoing the commit");
            remote->failRetireThrough = 0;
        }
        {
            auto reconnected = grantB;
            reconnected.token += 1ull << 32;
            ShortcutAccess::Scope scopeB(reconnected, checkAuthorized, pathPcB, normKey, "Hollow Knight");
            const auto beforeRead = remote->retireCalls.load();
            const auto stateBefore = content(portableStatePath);
            check(HandleGetChangelist(localPcB, {}).eresult == kEResultOK, "reconnect reads the unlocked portable slot");
            CloudWorkQueue::DrainQueue();
            check(!fs::exists(portableBlobPath.parent_path().parent_path()) && content(portableStatePath) == stateBefore,
                  "a fresh read resumes cleanup from the confirmed portable base without another commit");
            check(HandleGetChangelist(localPcB, {}).eresult == kEResultOK, "repeat the same changelist");
            CloudWorkQueue::DrainQueue();
            check(remote->retireCalls == beforeRead + 1, "repeated reads do not rescan history for the same grant and CN");
        }

        // Explicit legacy link (empty cloudKey) on PC D reads a pre-existing legacy slot without shortcut_key.
        constexpr uint32_t legacyCloud = 0xf0000099u;
        constexpr uint32_t localPcD = 0xf0000040u;
        const auto legacyAlias = ShortcutSaveKey::Alias(account, legacyCloud);
        const std::string legacyLogical = legacyAlias + "/legacy.sav";
        {
            Json::Value st = Json::Object();
            st.objVal["shortcut_alias"] = Json::String(legacyAlias);
            st.objVal["shortcut_relative_paths"].type = Json::Type::Bool;
            st.objVal["shortcut_relative_paths"].boolVal = true;
            st.objVal["v"] = Json::Number(2);
            st.objVal["cn"] = Json::Number(4);
            st.objVal["build_id"] = Json::Number(0);
            Json::Value fe = Json::Object();
            fe.objVal["sha"] = Json::String(pcADigest);
            fe.objVal["ts"] = Json::Number(1700002000);
            fe.objVal["size"] = Json::Number(pcABytes.size());
            Json::Value legFiles = Json::Object();
            legFiles.objVal["legacy.sav"] = std::move(fe);
            st.objVal["files"] = std::move(legFiles);
            const std::string stJson = Json::Stringify(st);
            check(remote->Upload(CloudMetadataPath(account, legacyCloud, kStateFilename),
                                 reinterpret_cast<const uint8_t*>(stJson.data()), stJson.size()) &&
                  remote->Upload(std::to_string(account) + "/" + std::to_string(legacyCloud) +
                                     "/blobs/legacy.sav/" + pcADigest,
                                 pcABytes.data(), pcABytes.size()),
                  "seed pre-existing legacy shortcut slot without shortcut_key");
        }
        LocalStorage::InitApp(account, legacyCloud);
        LocalMetadataStore::InitApp(account, legacyCloud);
        const ShortcutAccess::Grant grantD{(5ull << 32) | account, account, localPcD, 1, legacyCloud};
        {
            ShortcutAccess::Scope scopeD(grantD, checkAuthorized, pathPcB, "", "");
            const auto clLegacy = HandleGetChangelist(localPcD, {});
            const auto clFields = parse(clLegacy.body);
            const auto* cnField = PB::FindField(clFields, 1);
            bool legFound = false;
            check(clLegacy.eresult == kEResultOK && cnField && cnField->varintVal == 4 &&
                  RetrieveBlob(account, localPcD, legacyLogical, &legFound, pcADigest) == pcABytes && legFound,
                  "explicit legacy cloud_id link restores pre-existing legacy slot");
        }
        // Conversely, a name-derived portable scope with non-empty cloudKey must NOT adopt an unmarked legacy slot.
        const ShortcutAccess::Grant grantCollide{(6ull << 32) | account, account, localPcC, 1, legacyCloud};
        {
            ShortcutAccess::Scope scopeCollide(grantCollide, checkAuthorized, pathPcB, "some key", "Some Key");
            check(HandleGetChangelist(localPcC, {}).eresult == kEResultFail,
                  "portable scope with cloudKey refuses to adopt unmarked legacy slot");
        }
    }

    if (!failures) std::puts("native shortcut RPC and folder-provider round trip: PASS");
    return failures ? 1 : 0;
}
