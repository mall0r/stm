#pragma once
// Backup ZIP importer for CloudRedirect saves.
//
// Accepts both CloudRedirect/<SteamID>/<AppID>/... and <SteamID>/<AppID>/...
// archive structures, verifies SHA-1 integrity before any write/upload, skips
// identical files, preserves newer saves, flags inconclusive conflicts, reuses
// CloudStorage CAS uploads and PublishCloudState metadata publication, and
// streams real-time NDJSON progress events.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace BackupImport {

struct ConflictRecord {
    uint32_t accountId = 0;
    uint32_t appId = 0;
    std::string filename;
    std::string reason; // "equal_timestamp", "missing_timestamp", "missing_existing_sha", "local_cloud_diverged"
    std::string backupSha;
    std::string existingSha;
    uint64_t backupTimestamp = 0;
    uint64_t existingTimestamp = 0;
    uint64_t backupSize = 0;
    uint64_t existingSize = 0;
};

struct ErrorRecord {
    std::string code;
    uint32_t accountId = 0;
    uint32_t appId = 0;
    std::string filename;
    std::string message;
};

struct AppReport {
    uint32_t accountId = 0;
    uint32_t appId = 0;
    std::string status; // "imported", "unchanged", "conflict", "failed"
    int64_t imported = 0;
    int64_t skippedIdentical = 0;
    int64_t preservedNewer = 0;
    int64_t conflicts = 0;
    int64_t invalid = 0;
    bool published = false;
    uint64_t cn = 0;
};

struct ImportResult {
    bool success = false;
    std::string provider;
    std::string layout; // "cloudredirect_root", "direct_root", "mixed", ""
    int64_t appsTotal = 0;
    int64_t appsImported = 0;
    int64_t appsUnchanged = 0;
    int64_t appsFailed = 0;
    int64_t filesTotal = 0;
    int64_t filesValidated = 0;
    int64_t filesImported = 0;
    int64_t filesSkippedIdentical = 0;
    int64_t filesPreservedNewer = 0;
    int64_t filesConflict = 0;
    int64_t filesInvalid = 0;
    int64_t filesFailed = 0;
    uint64_t bytesImported = 0;
    std::vector<ConflictRecord> conflicts;
    std::vector<ErrorRecord> errors;
    std::vector<AppReport> apps;
};

using EventCallback = std::function<void(const std::string& jsonLine)>;
using AuthFailedCheck = std::function<bool()>;

// Imports a CloudRedirect ZIP backup into already-initialized LocalStorage,
// LocalMetadataStore, and CloudStorage (cloud provider or local-only).
// Emits NDJSON events via onEvent (including the final "complete" summary).
// If isAuthFailed is provided and returns true after a cloud fetch/upload
// failure, the import aborts immediately with a single "not_authenticated" error.
ImportResult ImportBackupZip(const std::string& zipPath,
                             const std::string& providerName,
                             const EventCallback& onEvent = nullptr,
                             const AuthFailedCheck& isAuthFailed = nullptr);

// Serialize an ImportResult as the final NDJSON "complete" object.
std::string SerializeCompleteEvent(const ImportResult& result);

} // namespace BackupImport
