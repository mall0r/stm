#include "app_state.h"
#include "backup_import.h"
#include "cloud_metadata_paths.h"
#include "cloud_provider.h"
#include "cloud_storage.h"
#include "file_util.h"
#include "json.h"
#include "local_metadata_store.h"
#include "local_storage.h"
#include "manifest_store.h"
#include "miniz.h"
#include "pending_ops_journal.h"
#include "shortcut_identity.h"
#include "shortcut_save_key.h"
#include "token_store.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Require(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FATAL REQUIRE FAILED: " << msg << "\n";
        std::exit(2);
    }
}

void Expect(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_failures;
    } else {
        std::cout << "ok    " << msg << "\n";
    }
}

void DumpErrors(const char* label, const BackupImport::ImportResult& res) {
    for (const auto& e : res.errors) {
        std::cerr << "  [" << label << " error] code=" << e.code
                  << " acct=" << e.accountId << " app=" << e.appId
                  << " file=" << e.filename << " msg=" << e.message << "\n";
    }
}

std::string Sha1Hex(const std::string& data) {
    const uint8_t dummy = 0;
    const uint8_t* ptr = data.empty() ? &dummy : reinterpret_cast<const uint8_t*>(data.data());
    return CloudStorage::ShaToHex(FileUtil::SHA1(ptr, data.size()));
}

std::vector<uint8_t> Sha1Bytes(const std::string& data) {
    const uint8_t dummy = 0;
    const uint8_t* ptr = data.empty() ? &dummy : reinterpret_cast<const uint8_t*>(data.data());
    return FileUtil::SHA1(ptr, data.size());
}

struct ZipWriterBuf {
    std::vector<uint8_t> bytes;
};

size_t ZipWriteCb(void* opaque, mz_uint64 offset, const void* buf, size_t n) {
    auto* z = static_cast<ZipWriterBuf*>(opaque);
    if (offset + n > z->bytes.size()) z->bytes.resize(static_cast<size_t>(offset + n));
    std::memcpy(z->bytes.data() + offset, buf, n);
    return n;
}

void WriteZipFile(const fs::path& path, const std::vector<std::pair<std::string, std::string>>& entries) {
    ZipWriterBuf buf;
    mz_zip_archive zip{};
    mz_zip_zero_struct(&zip);
    zip.m_pWrite = ZipWriteCb;
    zip.m_pIO_opaque = &buf;
    Require(mz_zip_writer_init(&zip, 0) == MZ_TRUE, "mz_zip_writer_init");
    for (const auto& [name, content] : entries) {
        const char empty = 0;
        const void* ptr = content.empty() ? &empty : content.data();
        Require(mz_zip_writer_add_mem(&zip, name.c_str(), ptr, content.size(), MZ_DEFAULT_COMPRESSION) == MZ_TRUE,
                "mz_zip_writer_add_mem");
    }
    Require(mz_zip_writer_finalize_archive(&zip) == MZ_TRUE, "mz_zip_writer_finalize_archive");
    Require(mz_zip_writer_end(&zip) == MZ_TRUE, "mz_zip_writer_end");

    std::ofstream out(path, std::ios::binary);
    Require(out.good(), "open zip output file");
    out.write(reinterpret_cast<const char*>(buf.bytes.data()), static_cast<std::streamsize>(buf.bytes.size()));
    out.close();
    Require(out.good() && !buf.bytes.empty(), "write zip bytes");
}

// In-memory mock ICloudProvider that records CAS UploadBatch and Upload calls.
class MockCloudProvider : public ICloudProvider {
public:
    struct Counters {
        int uploadCalls = 0;
        int uploadBatchCalls = 0;
        int uploadBatchItems = 0;
        int casSkipped = 0;
    };

    std::shared_ptr<std::mutex> mtx = std::make_shared<std::mutex>();
    std::shared_ptr<std::map<std::string, std::vector<uint8_t>>> store =
        std::make_shared<std::map<std::string, std::vector<uint8_t>>>();
    std::shared_ptr<Counters> counters = std::make_shared<Counters>();
    bool failUploads = false;
    bool failReads = false;
    std::function<void()> onReadFail;

    const char* Name() const override { return "mock"; }
    bool Init(const std::string&) override { return true; }
    void Shutdown() override {}
    bool IsAuthenticated() const override { return true; }

    StateRead ReadAppState(const std::string& path, std::vector<uint8_t>& outData) override {
        if (failReads) {
            if (onReadFail) onReadFail();
            return StateRead::Error;
        }
        return ICloudProvider::ReadAppState(path, outData);
    }

    bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
        if (failUploads) return false;
        std::lock_guard<std::mutex> lk(*mtx);
        counters->uploadCalls++;
        (*store)[path] = std::vector<uint8_t>(data, data + len);
        return true;
    }

    bool UploadBatch(const std::vector<UploadItem>& items) override {
        if (failUploads) return false;
        std::lock_guard<std::mutex> lk(*mtx);
        counters->uploadBatchCalls++;
        for (const auto& item : items) {
            if (store->count(item.path)) {
                counters->casSkipped++;
                continue;
            }
            counters->uploadBatchItems++;
            (*store)[item.path] = item.data;
        }
        return true;
    }

    bool Download(const std::string& path, std::vector<uint8_t>& outData) override {
        std::lock_guard<std::mutex> lk(*mtx);
        auto it = store->find(path);
        if (it == store->end()) return false;
        outData = it->second;
        return true;
    }

    bool Remove(const std::string& path) override {
        std::lock_guard<std::mutex> lk(*mtx);
        store->erase(path);
        return true;
    }

    ExistsStatus CheckExists(const std::string& path) override {
        std::lock_guard<std::mutex> lk(*mtx);
        return store->count(path) ? ExistsStatus::Exists : ExistsStatus::Missing;
    }

    std::vector<FileInfo> List(const std::string& prefix) override {
        std::vector<FileInfo> out;
        ListChecked(prefix, out);
        return out;
    }

    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& outFiles,
                     bool* outComplete = nullptr) override {
        std::lock_guard<std::mutex> lk(*mtx);
        outFiles.clear();
        for (const auto& [k, v] : *store) {
            if (k.rfind(prefix, 0) == 0) {
                FileInfo fi;
                fi.path = k;
                fi.size = v.size();
                fi.modifiedTime = 1700000000;
                outFiles.push_back(std::move(fi));
            }
        }
        if (outComplete) *outComplete = true;
        return true;
    }
};

struct TempWorkspace {
    fs::path root;
    std::string cloudRoot;
    std::string storageRoot;

    explicit TempWorkspace(const std::string& tag) {
        root = fs::temp_directory_path() / ("cr_backup_import_test_" + tag + "_" + std::to_string(rand()));
        fs::remove_all(root);
        fs::create_directories(root / "cloud" / "storage");
        cloudRoot = (root / "cloud").string() + "/";
        storageRoot = (root / "cloud" / "storage").string() + "/";
    }

    ~TempWorkspace() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

std::string MakeStateJson(uint64_t cn,
                          const std::vector<std::tuple<std::string, std::string, uint64_t, uint64_t>>& files,
                          const std::string& shortcutAlias = "") {
    Json::Value root = Json::Object();
    root.objVal["v"] = Json::Number(2);
    root.objVal["cn"] = Json::Number(static_cast<double>(cn));
    if (!shortcutAlias.empty()) {
        root.objVal["shortcut_alias"] = Json::String(shortcutAlias);
        Json::Value rel;
        rel.type = Json::Type::Bool;
        rel.boolVal = true;
        root.objVal["shortcut_relative_paths"] = rel;
    }
    Json::Value fobj = Json::Object();
    for (const auto& [name, sha, ts, size] : files) {
        Json::Value e = Json::Object();
        e.objVal["sha"] = Json::String(sha);
        e.objVal["ts"] = Json::Number(static_cast<double>(ts));
        e.objVal["size"] = Json::Number(static_cast<double>(size));
        fobj.objVal[name] = std::move(e);
    }
    root.objVal["files"] = std::move(fobj);
    return Json::Stringify(root);
}

void InitSubsystems(const TempWorkspace& ws, std::unique_ptr<ICloudProvider> prov) {
    LocalStorage::Init(ws.storageRoot);
    LocalMetadataStore::Init(ws.storageRoot);
    PendingOpsJournal::Init(ws.storageRoot);
    CloudStorage::Init(ws.cloudRoot, std::move(prov));
}

void TestBothStructuresAndReuseAndIdempotency() {
    TempWorkspace ws("both_structures");
    auto prov = std::make_unique<MockCloudProvider>();
    auto store = prov->store;
    auto counters = prov->counters;
    InitSubsystems(ws, std::move(prov));

    const std::string save1 = "hello world save 1";
    const std::string sha1 = Sha1Hex(save1);
    const std::string save2 = "second save nested payload";
    const std::string sha2 = Sha1Hex(save2);

    // Structure 1: CloudRedirect/<SteamID>/<AppID>/... (including appId 0 stats to ignore)
    fs::path zip1 = ws.root / "with_prefix.zip";
    WriteZipFile(zip1, {
        {"CloudRedirect/1001/0/stats.json", "{\"200\":{}}"},
        {"CloudRedirect/1001/200/state.cloudredirect",
         MakeStateJson(4, {{"slot1.sav", sha1, 1700000100, save1.size()}})},
        {"CloudRedirect/1001/200/blobs/slot1.sav/" + sha1, save1},
        {"CloudRedirect/1001/200/root_token.cloudredirect", "%WinAppDataLocal%\n"},
        {"CloudRedirect/1001/200/file_tokens.cloudredirect", "slot1.sav\t%WinAppDataLocal%\n"},
    });

    std::vector<std::string> events;
    auto res1 = BackupImport::ImportBackupZip(zip1.string(), "mock",
        [&](const std::string& line) { events.push_back(line); });
    if (!res1.success) DumpErrors("res1", res1);

    Expect(res1.success, "CloudRedirect/ layout import succeeds");
    Expect(res1.layout == "cloudredirect_root", "detected cloudredirect_root layout");
    Expect(res1.appsTotal == 1 && res1.appsImported == 1, "imported 1 app (ignored appId 0)");
    Expect(res1.filesImported == 1 && res1.filesValidated == 1, "validated and imported 1 file");
    Expect(counters->uploadBatchCalls >= 1 && counters->uploadBatchItems == 1,
           "reused CloudProvider UploadBatch for CAS blob upload");
    Expect(store->count("1001/200/blobs/slot1.sav/" + sha1) == 1,
           "blob stored at canonical CAS path");
    Expect(store->count("1001/200/state.cloudredirect") == 1,
           "state.cloudredirect published via PublishCloudState");
    Expect(store->count("1001/200/cn.cloudredirect") == 1,
           "cn.cloudredirect published");
    Expect(LocalStorage::GetChangeNumber(1001, 200) == 1, "local CN advanced to match cloud CN=1");
    Expect(LocalMetadataStore::LoadRootTokens(1001, 200).count("%WinAppDataLocal%") == 1,
           "root_token merged locally");
    Expect(LocalMetadataStore::LoadFileTokens(1001, 200)["slot1.sav"] == "%WinAppDataLocal%",
           "file_tokens merged locally");
    Expect(store->count("1001/200/root_token.cloudredirect") == 1,
           "root_token published to cloud");

    bool sawStart = false, sawValidating = false, sawImporting = false, sawPublishing = false, sawComplete = false;
    for (const auto& ev : events) {
        Json::Value j;
        Require(Json::ParseStrict(ev, j), "NDJSON event parses strictly");
        std::string type = j["type"].str();
        if (type == "start") sawStart = true;
        if (type == "progress" && j["phase"].str() == "validating") sawValidating = true;
        if (type == "progress" && j["phase"].str() == "importing") sawImporting = true;
        if (type == "progress" && j["phase"].str() == "publishing") sawPublishing = true;
        if (type == "complete") sawComplete = true;
    }
    Expect(sawStart && sawValidating && sawImporting && sawPublishing && sawComplete,
           "NDJSON stream emits start, validating, importing, publishing, and complete events");

    // Re-importing the exact same ZIP skips identical files with zero uploads/publishes!
    int uploadsBefore = counters->uploadCalls;
    int batchBefore = counters->uploadBatchCalls;
    auto resRepeat = BackupImport::ImportBackupZip(zip1.string(), "mock");
    Expect(resRepeat.success, "idempotent re-import succeeds");
    Expect(resRepeat.filesImported == 0 && resRepeat.filesSkippedIdentical == 1,
           "identical file skipped on repeat import");
    Expect(counters->uploadCalls == uploadsBefore && counters->uploadBatchCalls == batchBefore,
           "repeat identical import performs zero uploads or metadata publishes");
    Expect(LocalStorage::GetChangeNumber(1001, 200) == 1, "CN unchanged on identical import");

    // Structure 2: <SteamID>/<AppID>/... (direct root, nested save path, SteamID64 normalization)
    fs::path zip2 = ws.root / "direct_root.zip";
    const std::string steamId64 = std::to_string(76561197960265728ULL + 1001ULL);
    WriteZipFile(zip2, {
        {steamId64 + "/300/state.cloudredirect",
         MakeStateJson(2, {{"sub/slot2.sav", sha2, 1700000200, save2.size()}})},
        {steamId64 + "/300/blobs/sub/slot2.sav/" + sha2, save2},
    });
    auto res2 = BackupImport::ImportBackupZip(zip2.string(), "mock");
    Expect(res2.success, "direct <SteamID>/<AppID>/ layout succeeds");
    Expect(res2.layout == "direct_root", "detected direct_root layout");
    Expect(res2.filesImported == 1, "imported nested save file");
    Expect(store->count("1001/300/blobs/sub/slot2.sav/" + sha2) == 1,
           "SteamID64 normalized to 32-bit accountId and stored at canonical CAS path");

    CloudStorage::Shutdown();
}

void TestSha1IntegrityValidation() {
    TempWorkspace ws("sha1_validation");
    auto prov = std::make_unique<MockCloudProvider>();
    auto store = prov->store;
    InitSubsystems(ws, std::move(prov));

    const std::string goodData = "valid save content";
    const std::string goodSha = Sha1Hex(goodData);
    const std::string tamperedData = "CORRUPTED save !!!"; // same length (18 bytes), wrong SHA-1!

    // App 400 has 1 good file + 1 tampered file (SHA mismatch) -> whole app 400 rejected atomically!
    // App 401 has 1 good file -> still imported cleanly!
    const std::string app401Data = "healthy game save";
    const std::string app401Sha = Sha1Hex(app401Data);

    fs::path zipBad = ws.root / "bad_sha.zip";
    WriteZipFile(zipBad, {
        {"CloudRedirect/2001/400/state.cloudredirect",
         MakeStateJson(1, {
             {"good.sav", goodSha, 1700000100, goodData.size()},
             {"bad.sav", goodSha, 1700000100, goodData.size()},
         })},
        {"CloudRedirect/2001/400/blobs/good.sav/" + goodSha, goodData},
        {"CloudRedirect/2001/400/blobs/bad.sav/" + goodSha, tamperedData},
        {"CloudRedirect/2001/401/state.cloudredirect",
         MakeStateJson(1, {{"ok.sav", app401Sha, 1700000100, app401Data.size()}})},
        {"CloudRedirect/2001/401/blobs/ok.sav/" + app401Sha, app401Data},
    });

    auto res = BackupImport::ImportBackupZip(zipBad.string(), "mock");
    Expect(!res.success, "corrupt SHA-1 marks overall import as failed");
    Expect(res.appsFailed == 1 && res.appsImported == 1,
           "corrupt app rejected atomically while healthy sibling app still imports");
    Expect(res.filesInvalid == 1 && res.filesImported == 1,
           "reports 1 invalid file and 1 imported file");
    Expect(store->count("2001/400/state.cloudredirect") == 0,
           "no metadata published for corrupt app 400");
    Expect(store->count("2001/400/blobs/good.sav/" + goodSha) == 0,
           "even sibling good blob of corrupt app 400 is not uploaded");
    Expect(store->count("2001/401/state.cloudredirect") == 1,
           "healthy app 401 still published cleanly");
    bool sawShaMismatch = false;
    for (const auto& e : res.errors) {
        if (e.code == "sha1_mismatch" && e.appId == 400 && e.filename == "bad.sav") sawShaMismatch = true;
    }
    Expect(sawShaMismatch, "error record identifies sha1_mismatch for bad.sav");

    // Missing blob test
    fs::path zipMissing = ws.root / "missing_blob.zip";
    WriteZipFile(zipMissing, {
        {"2001/402/state.cloudredirect",
         MakeStateJson(1, {{"ghost.sav", goodSha, 1700000100, goodData.size()}})},
    });
    auto resMissing = BackupImport::ImportBackupZip(zipMissing.string(), "mock");
    Expect(!resMissing.success && resMissing.filesInvalid == 1 &&
           !resMissing.errors.empty() && resMissing.errors[0].code == "missing_blob",
           "missing blob fails validation with missing_blob");

    // Path traversal test
    fs::path zipTraversal = ws.root / "traversal.zip";
    WriteZipFile(zipTraversal, {
        {"CloudRedirect/2001/../evil/state.cloudredirect", "{}"},
    });
    auto resTrav = BackupImport::ImportBackupZip(zipTraversal.string(), "mock");
    Expect(!resTrav.success && !resTrav.errors.empty() && resTrav.errors[0].code == "unsafe_path",
           "path traversal inside ZIP is rejected with unsafe_path");

    // Invalid structure test
    fs::path zipWrong = ws.root / "wrong_structure.zip";
    WriteZipFile(zipWrong, {
        {"random/folder/save.sav", "abc"},
    });
    auto resWrong = BackupImport::ImportBackupZip(zipWrong.string(), "mock");
    Expect(!resWrong.success && !resWrong.errors.empty() &&
           resWrong.errors[0].code == "invalid_backup_structure",
           "unrelated ZIP structure fails with invalid_backup_structure");

    CloudStorage::Shutdown();
}

void TestRecencyPreservationAndInconclusiveConflicts() {
    TempWorkspace ws("recency_conflicts");
    auto prov = std::make_unique<MockCloudProvider>();
    auto store = prov->store;
    InitSubsystems(ws, std::move(prov));

    // Seed existing cloud state for (3001, 500) at CN=5 with 5 files:
    //  - keep_newer.sav  (existing ts=2000, backup ts=1000 -> preserve existing!)
    //  - take_newer.sav  (existing ts=1000, backup ts=2000 -> import backup!)
    //  - identical.sav   (same SHA -> skip identical!)
    //  - eq_ts.sav       (diff SHA, same ts=1500 -> inconclusive conflict!)
    //  - no_ts.sav       (diff SHA, backup ts=0 -> inconclusive conflict!)
    //  - cloud_only.sav  (absent from backup -> must remain preserved!)
    const std::string exKeep = "existing newer save";
    const std::string bkOlder = "older backup save";
    const std::string exOld = "existing older save";
    const std::string bkNewer = "newer backup save!!";
    const std::string sameData = "identical save bytes";
    const std::string exEq = "existing equal ts";
    const std::string bkEq = "backup equal ts!!";
    const std::string exNoTs = "existing with ts";
    const std::string bkNoTs = "backup missing ts";
    const std::string cloudOnly = "only in cloud";
    const std::string brandNew = "brand new from backup";

    auto putExistingBlob = [&](const std::string& name, const std::string& data) {
        std::string sha = Sha1Hex(data);
        (*store)["3001/500/blobs/" + name + "/" + sha] =
            std::vector<uint8_t>(data.begin(), data.end());
    };
    putExistingBlob("keep_newer.sav", exKeep);
    putExistingBlob("take_newer.sav", exOld);
    putExistingBlob("identical.sav", sameData);
    putExistingBlob("eq_ts.sav", exEq);
    putExistingBlob("no_ts.sav", exNoTs);
    putExistingBlob("cloud_only.sav", cloudOnly);

    std::string initState = MakeStateJson(5, {
        {"keep_newer.sav", Sha1Hex(exKeep), 2000, exKeep.size()},
        {"take_newer.sav", Sha1Hex(exOld), 1000, exOld.size()},
        {"identical.sav", Sha1Hex(sameData), 1200, sameData.size()},
        {"eq_ts.sav", Sha1Hex(exEq), 1500, exEq.size()},
        {"no_ts.sav", Sha1Hex(exNoTs), 1600, exNoTs.size()},
        {"cloud_only.sav", Sha1Hex(cloudOnly), 1800, cloudOnly.size()},
    });
    (*store)["3001/500/state.cloudredirect"] = std::vector<uint8_t>(initState.begin(), initState.end());

    fs::path zipMix = ws.root / "mixed.zip";
    WriteZipFile(zipMix, {
        {"CloudRedirect/3001/500/state.cloudredirect",
         MakeStateJson(99, {
             {"keep_newer.sav", Sha1Hex(bkOlder), 1000, bkOlder.size()},
             {"take_newer.sav", Sha1Hex(bkNewer), 2000, bkNewer.size()},
             {"identical.sav", Sha1Hex(sameData), 900, sameData.size()},
             {"eq_ts.sav", Sha1Hex(bkEq), 1500, bkEq.size()},
             {"no_ts.sav", Sha1Hex(bkNoTs), 0, bkNoTs.size()},
             {"brand_new.sav", Sha1Hex(brandNew), 1700, brandNew.size()},
         })},
        {"CloudRedirect/3001/500/blobs/keep_newer.sav/" + Sha1Hex(bkOlder), bkOlder},
        {"CloudRedirect/3001/500/blobs/take_newer.sav/" + Sha1Hex(bkNewer), bkNewer},
        {"CloudRedirect/3001/500/blobs/identical.sav/" + Sha1Hex(sameData), sameData},
        {"CloudRedirect/3001/500/blobs/eq_ts.sav/" + Sha1Hex(bkEq), bkEq},
        {"CloudRedirect/3001/500/blobs/no_ts.sav/" + Sha1Hex(bkNoTs), bkNoTs},
        {"CloudRedirect/3001/500/blobs/brand_new.sav/" + Sha1Hex(brandNew), brandNew},
    });

    auto res = BackupImport::ImportBackupZip(zipMix.string(), "mock");
    if (!res.success) DumpErrors("mixed", res);
    Expect(res.success, "mixed recency/conflict import succeeds without fatal errors");
    Expect(res.filesImported == 2, "imported take_newer.sav and brand_new.sav (2 files)");
    Expect(res.filesSkippedIdentical == 1, "skipped identical.sav (1 file)");
    Expect(res.filesPreservedNewer == 1, "preserved newer keep_newer.sav (1 file)");
    Expect(res.filesConflict == 2 && res.conflicts.size() == 2,
           "flagged 2 inconclusive conflicts (eq_ts.sav + no_ts.sav)");

    bool foundEqTs = false, foundMissingTs = false;
    for (const auto& c : res.conflicts) {
        if (c.filename == "eq_ts.sav" && c.reason == "equal_timestamp") foundEqTs = true;
        if (c.filename == "no_ts.sav" && c.reason == "missing_timestamp") foundMissingTs = true;
    }
    Expect(foundEqTs && foundMissingTs, "conflict reasons distinguish equal_timestamp and missing_timestamp");

    // Verify published cloud state!
    auto fetched = CloudStorage::FetchCloudState(3001, 500);
    Expect(fetched.status == CloudStorage::StateFetchStatus::Ok, "fetched published cloud state");
    Expect(fetched.state.cn == 6, "CN incremented monotonically from 5 -> 6 (ignored backup CN 99)");
    auto hasSha = [&](const std::string& name, const std::string& data) {
        auto it = fetched.state.files.find(name);
        return it != fetched.state.files.end() && it->second.sha == Sha1Bytes(data);
    };
    Expect(hasSha("keep_newer.sav", exKeep),
           "keep_newer.sav preserved existing newer SHA");
    Expect(hasSha("take_newer.sav", bkNewer),
           "take_newer.sav updated to newer backup SHA");
    Expect(hasSha("identical.sav", sameData) &&
           fetched.state.files.at("identical.sav").timestamp == 1200,
           "identical.sav left untouched with original timestamp");
    Expect(hasSha("eq_ts.sav", exEq),
           "eq_ts.sav preserved existing save on inconclusive conflict");
    Expect(hasSha("no_ts.sav", exNoTs),
           "no_ts.sav preserved existing save on missing timestamp conflict");
    Expect(hasSha("cloud_only.sav", cloudOnly),
           "cloud_only.sav absent from backup remained intact");
    Expect(hasSha("brand_new.sav", brandNew),
           "brand_new.sav added to cloud state");
    // Because cloud_only.sav wasn't cached locally, localCN must stay < cloudCN so Steam syncs it.
    Expect(LocalStorage::GetChangeNumber(3001, 500) < 6,
           "local CN stayed below cloud CN because cloud_only.sav is not yet cached locally");

    CloudStorage::Shutdown();
}

void TestLocalCloudDivergedConflict() {
    TempWorkspace ws("local_cloud_diverged");
    auto prov = std::make_unique<MockCloudProvider>();
    auto store = prov->store;
    InitSubsystems(ws, std::move(prov));

    // Seed cloud with version A (ts=1000) and local with unsynced version B (ts=1200).
    // Backup has version C (ts=3000): even though backup ts is newer, local & cloud
    // have diverged with different SHA-1s -> must be flagged as local_cloud_diverged!
    const std::string cloudVer = "cloud version A";
    const std::string localVer = "local unsynced version B";
    const std::string backupVer = "backup version C newer ts";

    (*store)["6001/700/blobs/diverged.sav/" + Sha1Hex(cloudVer)] =
        std::vector<uint8_t>(cloudVer.begin(), cloudVer.end());
    std::string initState = MakeStateJson(3, {
        {"diverged.sav", Sha1Hex(cloudVer), 1000, cloudVer.size()},
    });
    (*store)["6001/700/state.cloudredirect"] =
        std::vector<uint8_t>(initState.begin(), initState.end());

    LocalStorage::InitApp(6001, 700);
    Require(LocalStorage::WriteFileNoIncrement(6001, 700, "diverged.sav",
            reinterpret_cast<const uint8_t*>(localVer.data()), localVer.size()),
            "seed local diverged save");
    LocalStorage::SetFileTimestamp(6001, 700, "diverged.sav", 1200);
    LocalStorage::SetChangeNumber(6001, 700, 3);

    fs::path zipDiv = ws.root / "diverged.zip";
    WriteZipFile(zipDiv, {
        {"CloudRedirect/6001/700/state.cloudredirect",
         MakeStateJson(4, {{"diverged.sav", Sha1Hex(backupVer), 3000, backupVer.size()}})},
        {"CloudRedirect/6001/700/blobs/diverged.sav/" + Sha1Hex(backupVer), backupVer},
    });

    auto res = BackupImport::ImportBackupZip(zipDiv.string(), "mock");
    if (!res.success) DumpErrors("diverged", res);
    Expect(res.success, "diverged conflict import finishes without fatal errors");
    Expect(res.filesImported == 0 && res.filesConflict == 1 && res.conflicts.size() == 1,
           "diverged file is not overwritten and yields 1 conflict");
    Expect(!res.conflicts.empty() && res.conflicts[0].reason == "local_cloud_diverged",
           "conflict reason is local_cloud_diverged");

    auto localBytes = LocalStorage::ReadFile(6001, 700, "diverged.sav");
    Expect(std::string(localBytes.begin(), localBytes.end()) == localVer,
           "local diverged bytes preserved untouched");
    auto fetched = CloudStorage::FetchCloudState(6001, 700);
    Expect(fetched.status == CloudStorage::StateFetchStatus::Ok &&
           fetched.state.cn == 3 &&
           fetched.state.files.at("diverged.sav").sha == Sha1Bytes(cloudVer),
           "cloud diverged state preserved untouched (CN=3)");

    CloudStorage::Shutdown();
}

void TestShortcutAppBackup() {
    TempWorkspace ws("shortcut_app");
    auto prov = std::make_unique<MockCloudProvider>();
    auto store = prov->store;
    InitSubsystems(ws, std::move(prov));

    const uint32_t account = 4001;
    const uint32_t shortcutApp = 0x80001234u;
    const std::string alias = ShortcutSaveKey::Alias(account, shortcutApp);
    const std::string data = "non-steam shortcut save";
    const std::string sha = Sha1Hex(data);

    fs::path zipShortcut = ws.root / "shortcut.zip";
    WriteZipFile(zipShortcut, {
        {"CloudRedirect/" + std::to_string(account) + "/" + std::to_string(shortcutApp) + "/state.cloudredirect",
         MakeStateJson(3, {{"profile/save.dat", sha, 1700005000, data.size()}}, alias)},
        {"CloudRedirect/" + std::to_string(account) + "/" + std::to_string(shortcutApp) +
         "/blobs/profile/save.dat/" + sha, data},
    });

    auto res = BackupImport::ImportBackupZip(zipShortcut.string(), "mock");
    Expect(res.success && res.filesImported == 1, "shortcut backup imports cleanly");
    Expect(store->count(std::to_string(account) + "/" + std::to_string(shortcutApp) +
                        "/blobs/profile/save.dat/" + sha) == 1,
           "shortcut CAS blob uploaded to relative path");
    auto fetched = CloudStorage::FetchCloudState(account, shortcutApp);
    Expect(fetched.status == CloudStorage::StateFetchStatus::Ok &&
           fetched.state.files.count(alias + "/profile/save.dat") == 1,
           "shortcut state.cloudredirect round-trips via DeserializeShortcutState");

    // Portable shortcut backup preserves shortcut_key and shortcut_name.
    const std::string pKey = ShortcutIdentity::NormalizeKey("Hollow Knight");
    const uint32_t pApp = ShortcutIdentity::DeriveCloudId(pKey);
    const std::string pAlias = ShortcutSaveKey::Alias(account, pApp);
    Json::Value pState = Json::Parse(MakeStateJson(2, {{"slot.sav", sha, 1700006000, data.size()}}, pAlias));
    pState.objVal["shortcut_key"] = Json::String(pKey);
    pState.objVal["shortcut_name"] = Json::String("Hollow Knight");
    fs::path zipPortable = ws.root / "shortcut_portable.zip";
    WriteZipFile(zipPortable, {
        {"CloudRedirect/" + std::to_string(account) + "/" + std::to_string(pApp) + "/state.cloudredirect",
         Json::Stringify(pState)},
        {"CloudRedirect/" + std::to_string(account) + "/" + std::to_string(pApp) +
         "/blobs/slot.sav/" + sha, data},
    });
    auto resPortable = BackupImport::ImportBackupZip(zipPortable.string(), "mock");
    Expect(resPortable.success && resPortable.filesImported == 1,
           "portable shortcut backup imports cleanly");
    auto fetchedP = CloudStorage::FetchCloudState(account, pApp);
    Expect(fetchedP.status == CloudStorage::StateFetchStatus::Ok &&
           fetchedP.state.shortcutKey == pKey &&
           fetchedP.state.shortcutName == "Hollow Knight",
           "portable shortcut_key and shortcut_name preserved after ZIP import");

    CloudStorage::Shutdown();
}

void TestLocalOnlyMode() {
    TempWorkspace ws("local_only");
    InitSubsystems(ws, nullptr);

    // Pre-populate a newer local save for (5001, 600)
    LocalStorage::InitApp(5001, 600);
    const std::string existingNewer = "local newer progress";
    const std::string existingSha = Sha1Hex(existingNewer);
    Require(LocalStorage::WriteFileNoIncrement(5001, 600, "slot1.sav",
            reinterpret_cast<const uint8_t*>(existingNewer.data()), existingNewer.size()),
            "seed local slot1.sav");
    LocalStorage::SetFileTimestamp(5001, 600, "slot1.sav", 2500);
    LocalStorage::SetChangeNumber(5001, 600, 2);
    CloudStorage::Manifest m;
    m["slot1.sav"] = {Sha1Bytes(existingNewer), 2500, existingNewer.size()};
    CloudStorage::SaveManifestLocal(5001, 600, m);

    const std::string backupOlder = "older backup progress";
    const std::string backupNewFile = "new local slot 2";
    fs::path zipLocal = ws.root / "local.zip";
    WriteZipFile(zipLocal, {
        {"5001/600/state.cloudredirect",
         MakeStateJson(1, {
             {"slot1.sav", Sha1Hex(backupOlder), 1500, backupOlder.size()},
             {"slot2.sav", Sha1Hex(backupNewFile), 1600, backupNewFile.size()},
         })},
        {"5001/600/blobs/slot1.sav/" + Sha1Hex(backupOlder), backupOlder},
        {"5001/600/blobs/slot2.sav/" + Sha1Hex(backupNewFile), backupNewFile},
    });

    auto res = BackupImport::ImportBackupZip(zipLocal.string(), "local");
    Expect(res.success, "local-only backup import succeeds");
    Expect(res.filesImported == 1 && res.filesPreservedNewer == 1,
           "local-only preserves newer local slot1.sav and imports new slot2.sav");
    auto slot1Bytes = LocalStorage::ReadFile(5001, 600, "slot1.sav");
    Expect(std::string(slot1Bytes.begin(), slot1Bytes.end()) == existingNewer,
           "local-only slot1.sav bytes preserved untouched");
    auto slot2Bytes = LocalStorage::ReadFile(5001, 600, "slot2.sav");
    Expect(std::string(slot2Bytes.begin(), slot2Bytes.end()) == backupNewFile,
           "local-only slot2.sav written to local storage");
    Expect(LocalStorage::GetChangeNumber(5001, 600) == 3, "local-only CN incremented 2 -> 3");

    // Re-running import skips slot2.sav (identical) and preserves slot1.sav (newer) -> 0 writes!
    auto res2 = BackupImport::ImportBackupZip(zipLocal.string(), "local");
    Expect(res2.success && res2.filesImported == 0 &&
           res2.filesSkippedIdentical == 1 && res2.filesPreservedNewer == 1,
           "local-only second import is a no-op");
    Expect(LocalStorage::GetChangeNumber(5001, 600) == 3, "local-only CN unchanged on repeat");

    CloudStorage::Shutdown();
}

void TestGoogleDriveBlobExtensions() {
    TempWorkspace ws("gdrive_blob_ext");
    auto prov = std::make_unique<MockCloudProvider>();
    auto store = prov->store;
    InitSubsystems(ws, std::move(prov));

    // Real Google Drive ZIP behavior: Drive appends MIME-sniffed extensions (e.g. ".xml")
    // to extensionless CAS SHA-1 blob leaves like Celeste's XML saves.
    const std::string celesteXml = "<?xml version=\"1.0\"?><SaveData><Deaths>42</Deaths></SaveData>";
    const std::string celesteSha = Sha1Hex(celesteXml);
    const std::string settingsXml = "<?xml version=\"1.0\"?><Settings><Fullscreen>true</Fullscreen></Settings>";
    const std::string settingsSha = Sha1Hex(settingsXml);

    fs::path zipDrive = ws.root / "gdrive_ext.zip";
    WriteZipFile(zipDrive, {
        {"CloudRedirect/7001/504230/state.cloudredirect",
         MakeStateJson(2, {
             {"Saves/0.celeste", celesteSha, 1700010000, celesteXml.size()},
             {"Saves/settings.celeste", settingsSha, 1700010000, settingsXml.size()},
         })},
        {"CloudRedirect/7001/504230/blobs/Saves/0.celeste/" + celesteSha + ".xml", celesteXml},
        {"CloudRedirect/7001/504230/blobs/Saves/settings.celeste/" + settingsSha + ".xml", settingsXml},
    });

    auto res = BackupImport::ImportBackupZip(zipDrive.string(), "mock");
    if (!res.success) DumpErrors("gdrive_ext", res);
    Expect(res.success && res.filesImported == 2 && res.filesInvalid == 0,
           "Google Drive .xml-suffixed CAS blobs validate SHA-1 and import cleanly");
    Expect(store->count("7001/504230/blobs/Saves/0.celeste/" + celesteSha) == 1 &&
           store->count("7001/504230/blobs/Saves/settings.celeste/" + settingsSha) == 1,
           "imported .xml-suffixed blobs are published to canonical extensionless CAS paths");
    Expect(store->count("7001/504230/blobs/Saves/0.celeste/" + celesteSha + ".xml") == 0,
           "spurious .xml suffix is NOT propagated to cloud CAS paths");

    // Exact un-suffixed leaf takes priority over a suffixed sibling even if suffixed appears first.
    const std::string exactData = "{\"ok\":true}";
    const std::string exactSha = Sha1Hex(exactData);
    const std::string badSuffixed = "{\"ok\":NOPE}";
    fs::path zipPriority = ws.root / "gdrive_ext_priority.zip";
    WriteZipFile(zipPriority, {
        {"CloudRedirect/7001/504231/state.cloudredirect",
         MakeStateJson(1, {{"cfg.json", exactSha, 1700010100, exactData.size()}})},
        {"CloudRedirect/7001/504231/blobs/cfg.json/" + exactSha + ".json", badSuffixed},
        {"CloudRedirect/7001/504231/blobs/cfg.json/" + exactSha, exactData},
    });
    auto resPrio = BackupImport::ImportBackupZip(zipPriority.string(), "mock");
    if (!resPrio.success) DumpErrors("gdrive_ext_priority", resPrio);
    Expect(resPrio.success && resPrio.filesImported == 1,
           "exact 40-hex CAS leaf takes priority over extension-suffixed entry");

    // Tampered .xml-suffixed blob must still fail strict SHA-1 validation.
    const std::string tamperedXml = "<?xml version=\"1.0\"?><SaveData><Deaths>99</Deaths></SaveData>";
    fs::path zipTampered = ws.root / "gdrive_ext_tampered.zip";
    WriteZipFile(zipTampered, {
        {"CloudRedirect/7001/504232/state.cloudredirect",
         MakeStateJson(1, {{"Saves/0.celeste", celesteSha, 1700010200, celesteXml.size()}})},
        {"CloudRedirect/7001/504232/blobs/Saves/0.celeste/" + celesteSha + ".xml", tamperedXml},
    });
    auto resTamp = BackupImport::ImportBackupZip(zipTampered.string(), "mock");
    Expect(!resTamp.success && resTamp.filesInvalid == 1 &&
           !resTamp.errors.empty() && resTamp.errors[0].code == "sha1_mismatch",
           "tampered .xml-suffixed blob is rejected with sha1_mismatch");

    CloudStorage::Shutdown();
}

void TestAuthFailureFastFailAndNoEmptyDirs() {
    TempWorkspace ws("auth_fast_fail");
    bool authFailed = false;
    auto prov = std::make_unique<MockCloudProvider>();
    prov->failReads = true;
    prov->onReadFail = [&authFailed]() { authFailed = true; };
    InitSubsystems(ws, std::move(prov));

    const std::string d1 = "save one";
    const std::string d2 = "save two";
    fs::path zipTwo = ws.root / "two_apps.zip";
    WriteZipFile(zipTwo, {
        {"CloudRedirect/8001/901/state.cloudredirect",
         MakeStateJson(1, {{"a.sav", Sha1Hex(d1), 1700020000, d1.size()}})},
        {"CloudRedirect/8001/901/blobs/a.sav/" + Sha1Hex(d1), d1},
        {"CloudRedirect/8001/902/state.cloudredirect",
         MakeStateJson(1, {{"b.sav", Sha1Hex(d2), 1700020000, d2.size()}})},
        {"CloudRedirect/8001/902/blobs/b.sav/" + Sha1Hex(d2), d2},
    });

    auto res = BackupImport::ImportBackupZip(zipTwo.string(), "gdrive", nullptr,
                                             [&authFailed]() { return authFailed; });
    Expect(!res.success, "auth failure marks import as failed");
    Expect(res.errors.size() == 1 && res.errors[0].code == "not_authenticated",
           "auth failure aborts immediately with a single not_authenticated error");
    Expect(res.appsFailed == 1, "does not continue failing remaining apps after auth failure");
    Expect(!fs::exists(LocalStorage::GetAppPath(8001, 901)) &&
           !fs::exists(LocalStorage::GetAppPath(8001, 902)),
           "auth failure leaves zero empty local app directories behind");

    CloudStorage::Shutdown();
}

} // namespace

int main() {
    TestBothStructuresAndReuseAndIdempotency();
    TestSha1IntegrityValidation();
    TestRecencyPreservationAndInconclusiveConflicts();
    TestLocalCloudDivergedConflict();
    TestGoogleDriveBlobExtensions();
    TestAuthFailureFastFailAndNoEmptyDirs();
    TestShortcutAppBackup();
    TestLocalOnlyMode();

    if (g_failures > 0) {
        std::cerr << "\n" << g_failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "\nbackup_import_tests: ALL PASS\n";
    return 0;
}
