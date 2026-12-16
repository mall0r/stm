#include "batch_tracker.h"
#include "cloud_metadata_paths.h"
#ifdef __linux__
#include "cloud_storage.h"
#endif
#include "log.h"

namespace CloudIntercept {
namespace {

static std::atomic<uint64_t> g_nextBatchId{1};
static std::mutex g_uploadBatchMutex;
static std::unordered_map<uint64_t, UploadBatchState> g_activeUploadBatches;

} // namespace

uint64_t BatchTracker_NextId() {
    return g_nextBatchId.fetch_add(1);
}

uint64_t BatchTracker_ActiveId(uint32_t accountId, uint32_t appId) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lock(g_uploadBatchMutex);
    auto it = g_activeUploadBatches.find(key);
    return it == g_activeUploadBatches.end() ? 0 : it->second.batchId;
}

void BatchTracker_Begin(uint32_t accountId, uint32_t appId, uint64_t batchId, uint64_t assignedCN, uint64_t appBuildId,
                        int declaredUploads, int declaredDeletes) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lock(g_uploadBatchMutex);
    if (g_activeUploadBatches.find(key) != g_activeUploadBatches.end()) {
        LOG("[BatchTracker] BeginBatch: replacing stale batch %llu with %llu for account %u app %u",
            (unsigned long long)g_activeUploadBatches[key].batchId, (unsigned long long)batchId,
            accountId, appId);
        g_activeUploadBatches.erase(key);
    }
    UploadBatchState state;
    state.batchId = batchId;
    state.assignedCN = assignedCN;
    state.appBuildId = appBuildId;
    state.declaredUploads = declaredUploads;
    state.declaredDeletes = declaredDeletes;
    g_activeUploadBatches[key] = std::move(state);
}

#ifdef __linux__
bool BatchTracker_UsesShortcutSlot(uint32_t accountId, uint32_t cloudApp) {
    std::lock_guard lock(g_uploadBatchMutex);
    for (const auto& [key, batch] : g_activeUploadBatches) {
        if (batch.grant.account == accountId && batch.grant.CloudApp() == cloudApp) return true;
    }
    return false;
}

void BatchTracker_BeginShortcut(UploadBatchState batch) {
    const auto key = MakeAppAccountKey(batch.grant.account, batch.grant.app);
    std::lock_guard lock(g_uploadBatchMutex);
    g_activeUploadBatches.insert_or_assign(key, std::move(batch));
}

ShortcutFile BatchTracker_ShortcutFile(uint32_t accountId, uint32_t appId,
                                       const std::string& filename, bool deleting) {
    std::lock_guard lock(g_uploadBatchMutex);
    const auto it = g_activeUploadBatches.find(MakeAppAccountKey(accountId, appId));
    if (it == g_activeUploadBatches.end()) return {};
    const auto& batch = it->second;
    if (deleting) {
        if (!batch.expectedDeletes.contains(filename)) return {};
        return {batch.batchId, batch.grant, {}};
    }
    const auto file = batch.expectedUploads.find(filename);
    if (file == batch.expectedUploads.end() || batch.uploads.contains(filename)) return {};
    return {batch.batchId, batch.grant, file->second};
}

// Loopback bytes belong to one declaration, not the per-app disk cache. A
// replacement batch destroys unconsumed bytes, including zero-length files.
static UploadBatchState* FindPutLocked(const ShortcutFile& file, const std::string& filename) {
    auto it = g_activeUploadBatches.find(MakeAppAccountKey(file.grant.account, file.grant.app));
    if (it == g_activeUploadBatches.end()) return nullptr;
    auto& batch = it->second;
    const auto expected = batch.expectedUploads.find(filename);
    if (batch.batchId != file.batchId || batch.grant != file.grant || batch.uploads.contains(filename) ||
        expected == batch.expectedUploads.end() || expected->second.sha != file.expected.sha ||
        expected->second.size != file.expected.size) return nullptr;
    return &batch;
}

bool BatchTracker_Put(const ShortcutFile& file, const std::string& filename, std::vector<uint8_t> bytes) {
    {
        std::lock_guard lock(g_uploadBatchMutex);
        if (!FindPutLocked(file, filename)) return false;
    }
    // Keep network I/O off the engine and outside the tracker lock. A batch
    // may have been replaced or sealed while this PUT was in flight.
    if (!CloudStorage::UploadShortcutBlob(file, filename, bytes)) return false;
    std::lock_guard lock(g_uploadBatchMutex);
    auto* batch = FindPutLocked(file, filename);
    if (!batch) return false;
    batch->pendingPuts.insert_or_assign(filename, std::move(bytes));
    return true;
}

bool BatchTracker_TakePut(const ShortcutFile& file, const std::string& filename, std::vector<uint8_t>& bytes) {
    std::lock_guard lock(g_uploadBatchMutex);
    auto* batch = FindPutLocked(file, filename);
    if (!batch) return false;
    auto node = batch->pendingPuts.extract(filename);
    if (node.empty()) return false;
    bytes = std::move(node.mapped());
    return true;
}

bool BatchTracker_ExpectUpload(const ShortcutFile& file, const std::string& filename,
                               UploadFileMeta meta, uint32_t platforms) {
    std::lock_guard lock(g_uploadBatchMutex);
    auto it = g_activeUploadBatches.find(MakeAppAccountKey(file.grant.account, file.grant.app));
    if (it == g_activeUploadBatches.end() || it->second.batchId != file.batchId) return false;
    auto& batch = it->second;
    auto expected = batch.expectedUploads.find(filename);
    if (expected == batch.expectedUploads.end() || batch.uploads.contains(filename)) return false;
    const auto& old = expected->second;
    if (!old.sha.empty() && (old.sha != meta.sha || old.size != meta.size)) return false;
    expected->second = std::move(meta);
    batch.filePlatforms[filename] = platforms;
    return true;
}
#endif

void BatchTracker_RecordUpload(uint32_t accountId, uint32_t appId,
                               const std::string& filename,
                               const std::vector<uint8_t>& sha,
                               uint64_t size, uint64_t timestamp) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lock(g_uploadBatchMutex);
    auto it = g_activeUploadBatches.find(key);
    if (it == g_activeUploadBatches.end()) return;
    it->second.deletes.erase(filename);
    it->second.uploads.insert(filename);
    it->second.uploadMeta[filename] = { sha, size, timestamp };
}

void BatchTracker_RecordDelete(uint32_t accountId, uint32_t appId,
                               const std::string& filename) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lock(g_uploadBatchMutex);
    auto it = g_activeUploadBatches.find(key);
    if (it == g_activeUploadBatches.end()) return;
    it->second.uploads.erase(filename);
    it->second.deletes.insert(filename);
}

UploadBatchState BatchTracker_Get(uint32_t accountId, uint32_t appId,
                                  uint64_t requestedBatchId) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lock(g_uploadBatchMutex);
    auto it = g_activeUploadBatches.find(key);
    if (it == g_activeUploadBatches.end()) return {};
    if (requestedBatchId != 0 && it->second.batchId != requestedBatchId) {
        LOG("[NS] CompleteBatch app=%u requested batch %llu but active batch is %llu; rejecting mismatch",
            appId, (unsigned long long)requestedBatchId,
            (unsigned long long)it->second.batchId);
        return {};
    }
    return it->second;
}

void BatchTracker_RecordFilePlatforms(uint32_t accountId, uint32_t appId,
                                      const std::string& filename, uint32_t platformsToSync) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lock(g_uploadBatchMutex);
    auto it = g_activeUploadBatches.find(key);
    if (it == g_activeUploadBatches.end()) return;
    it->second.filePlatforms[filename] = platformsToSync;
}

void BatchTracker_Clear(uint32_t accountId, uint32_t appId,
                        uint64_t batchId) {
    uint64_t key = MakeAppAccountKey(accountId, appId);
    std::lock_guard<std::mutex> lock(g_uploadBatchMutex);
    auto it = g_activeUploadBatches.find(key);
    if (it != g_activeUploadBatches.end() && it->second.batchId == batchId) {
        g_activeUploadBatches.erase(it);
    }
}

} // namespace CloudIntercept
