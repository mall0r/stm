#pragma once
#include <cstdint>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#ifdef __linux__
#include "shortcut_access.h"
#include <memory>
namespace CloudStorage { struct StateFetchResult; }
#endif

namespace CloudIntercept {

uint64_t MakeAppAccountKey(uint32_t accountId, uint32_t appId);

// SHA/size/timestamp captured from the exact bytes received at CommitFileUpload,
// so CompleteBatch publishes what was uploaded rather than re-stat'ing disk.
struct UploadFileMeta {
    std::vector<uint8_t> sha;   // SHA-1 over the uploaded bytes
    uint64_t size = 0;
    uint64_t timestamp = 0;
};

struct UploadBatchState {
    uint64_t batchId = 0;
    uint64_t assignedCN = 0;   // CN assigned by BeginAppUploadBatch (= currentCN + 1)
    uint64_t appBuildId = 0;
    int declaredUploads = 0;   // count Steam declared in BeginBatch
    int declaredDeletes = 0;   // count Steam declared in BeginBatch
    std::unordered_set<std::string> uploads;
    std::unordered_set<std::string> deletes;
    std::unordered_map<std::string, uint32_t> filePlatforms; // filename -> platforms_to_sync
    std::unordered_map<std::string, UploadFileMeta> uploadMeta; // filename -> uploaded sha/size/ts
#ifdef __linux__
    ShortcutAccess::Grant grant{};
    std::shared_ptr<const CloudStorage::StateFetchResult> shortcutBase;
    std::unordered_map<std::string, UploadFileMeta> expectedUploads;
    std::unordered_set<std::string> expectedDeletes;
    std::unordered_map<std::string, std::vector<uint8_t>> pendingPuts;
#endif
};

// Allocate the next unique batch ID (monotonic per process).
uint64_t BatchTracker_NextId();

// Return the active batch ID for this (account, app), or 0 if none.
uint64_t BatchTracker_ActiveId(uint32_t accountId, uint32_t appId);

// Create a new batch for this (account, app) with the given batch ID.
void BatchTracker_Begin(uint32_t accountId, uint32_t appId, uint64_t batchId, uint64_t assignedCN, uint64_t appBuildId,
                        int declaredUploads = 0, int declaredDeletes = 0);

#ifdef __linux__
void BatchTracker_BeginShortcut(UploadBatchState batch);
bool BatchTracker_UsesShortcutSlot(uint32_t accountId, uint32_t cloudApp);

// Snapshot a declared operation without copying the whole batch. For a PUT,
// require the URL's batchId and an announced SHA, then validate the grant outside the lock.
struct ShortcutFile {
    uint64_t batchId = 0;
    ShortcutAccess::Grant grant{};
    UploadFileMeta expected;
};
ShortcutFile BatchTracker_ShortcutFile(uint32_t accountId, uint32_t appId,
                                       const std::string& filename, bool deleting = false);
bool BatchTracker_Put(const ShortcutFile& file, const std::string& filename, std::vector<uint8_t> bytes);
bool BatchTracker_TakePut(const ShortcutFile& file, const std::string& filename, std::vector<uint8_t>& bytes);
bool BatchTracker_ExpectUpload(const ShortcutFile& file, const std::string& filename,
                               UploadFileMeta meta, uint32_t platforms);
#endif

// Record a file upload in the active batch with the uploaded bytes' SHA/size/ts.
// No-op if no active batch.
void BatchTracker_RecordUpload(uint32_t accountId, uint32_t appId,
                               const std::string& filename,
                               const std::vector<uint8_t>& sha,
                               uint64_t size, uint64_t timestamp);
// Record a file delete in the active batch.  No-op if no active batch.
void BatchTracker_RecordDelete(uint32_t accountId, uint32_t appId,
                               const std::string& filename);

// Record platforms_to_sync for a file in the active batch.  No-op if no active batch.
void BatchTracker_RecordFilePlatforms(uint32_t accountId, uint32_t appId,
                                      const std::string& filename, uint32_t platformsToSync);

// Return the active batch state (caller owns the copy).
UploadBatchState BatchTracker_Get(uint32_t accountId, uint32_t appId,
                                  uint64_t requestedBatchId);

// Remove the active batch, only if batchId matches.
void BatchTracker_Clear(uint32_t accountId, uint32_t appId, uint64_t batchId);

} // namespace CloudIntercept
