#include "backup_import.h"

#include "app_state.h"
#include "autocloud_util.h"
#include "cloud_metadata_paths.h"
#include "cloud_storage.h"
#include "cloud_work_queue.h"
#include "file_util.h"
#include "json.h"
#include "local_metadata_store.h"
#include "local_storage.h"
#include "log.h"
#include "manifest_store.h"
#include "miniz.h"
#include "shortcut_save_key.h"
#include "token_store.h"

#ifndef _WIN32
#include "xdg.h"
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace BackupImport {
namespace {

constexpr uint64_t kSteamId64Base = 76561197960265728ULL;
constexpr uint32_t kMaxArchiveEntries = 100000;
constexpr size_t kMaxMetadataBytes = 16 * 1024 * 1024;      // 16 MB
constexpr uint64_t kMaxSingleBlobBytes = 512ULL * 1024 * 1024; // 512 MB
constexpr uint64_t kMaxTotalExtractedBytes = 4ULL * 1024 * 1024 * 1024; // 4 GB
constexpr size_t kUploadBatchMaxFiles = 16;
constexpr size_t kUploadBatchMaxBytes = 24 * 1024 * 1024;   // 24 MB
constexpr size_t kMaxSerializedDetails = 200;

struct ZipFileReader {
    FILE* file = nullptr;
    uint64_t size = 0;
};

size_t ZipReadCallback(void* opaque, mz_uint64 offset, void* buf, size_t n) {
    auto* reader = static_cast<ZipFileReader*>(opaque);
    if (!reader || !reader->file || offset > reader->size) return 0;
#ifdef _WIN32
    if (_fseeki64(reader->file, static_cast<__int64>(offset), SEEK_SET) != 0) return 0;
#else
    if (fseeko(reader->file, static_cast<off_t>(offset), SEEK_SET) != 0) return 0;
#endif
    return fread(buf, 1, n, reader->file);
}

struct ZipArchiveGuard {
    mz_zip_archive zip{};
    bool active = false;
    FILE* file = nullptr;

    ~ZipArchiveGuard() {
        if (active) mz_zip_reader_end(&zip);
        if (file) fclose(file);
    }
};

Json::Value JsonBoolVal(bool b) {
    Json::Value v;
    v.type = Json::Type::Bool;
    v.boolVal = b;
    return v;
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool IsStrictHexSha1(const std::string& hex, std::string& outLower, std::vector<uint8_t>& outBytes) {
    if (hex.size() != 40) return false;
    outLower.resize(40);
    outBytes.clear();
    outBytes.reserve(20);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < 40; i += 2) {
        int hi = nibble(hex[i]);
        int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        outLower[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(hex[i])));
        outLower[i + 1] = static_cast<char>(std::tolower(static_cast<unsigned char>(hex[i + 1])));
        outBytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

bool IsLowerHexSha1(std::string_view s) {
    if (s.size() != 40) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

// Match either an exact 40-char hex SHA-1 leaf or a Google Drive ZIP-exported
// CAS leaf where Drive appended a MIME-sniffed extension (e.g. "<40-hex>.xml").
bool ExtractCasShaLeaf(const std::string& leaf, std::string& outShaLower, bool& outHasExtension) {
    std::vector<uint8_t> tmp;
    if (IsStrictHexSha1(leaf, outShaLower, tmp)) {
        outHasExtension = false;
        return true;
    }
    if (leaf.size() < 42 || leaf.size() > 56 || leaf[40] != '.') return false;
    if (leaf.back() == '.' || leaf.find("..", 40) != std::string::npos) return false;
    for (size_t i = 41; i < leaf.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(leaf[i]);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    if (!IsStrictHexSha1(leaf.substr(0, 40), outShaLower, tmp)) return false;
    outHasExtension = true;
    return true;
}

bool IsSafeNonNegativeInt(const Json::Value& v, uint64_t& out) {
    if (v.type != Json::Type::Number) return false;
    double n = v.number();
    if (!std::isfinite(n) || n < 0.0 || n > 9007199254740991.0 || std::trunc(n) != n)
        return false;
    out = static_cast<uint64_t>(n);
    return true;
}

bool ParseSteamAccountId(const std::string& seg, uint32_t& outAccountId) {
    if (seg.empty() || seg.size() > 20) return false;
    for (char c : seg) {
        if (c < '0' || c > '9') return false;
    }
    uint64_t v = 0;
    for (char c : seg) {
        uint64_t digit = static_cast<uint64_t>(c - '0');
        if (v > (std::numeric_limits<uint64_t>::max() - digit) / 10ULL) return false;
        v = v * 10ULL + digit;
    }
    if (v >= 1 && v <= std::numeric_limits<uint32_t>::max()) {
        outAccountId = static_cast<uint32_t>(v);
        return true;
    }
    if (v > kSteamId64Base && v <= kSteamId64Base + std::numeric_limits<uint32_t>::max()) {
        outAccountId = static_cast<uint32_t>(v - kSteamId64Base);
        return true;
    }
    return false;
}

bool ParseAppId(const std::string& seg, uint32_t& outAppId) {
    if (seg.empty() || seg.size() > 10) return false;
    for (char c : seg) {
        if (c < '0' || c > '9') return false;
    }
    uint64_t v = 0;
    for (char c : seg) {
        v = v * 10ULL + static_cast<uint64_t>(c - '0');
        if (v > std::numeric_limits<uint32_t>::max()) return false;
    }
    outAppId = static_cast<uint32_t>(v);
    return true;
}

bool IsIgnoredOsJunkBasename(const std::string& name) {
    return name == ".DS_Store" || name == "Thumbs.db" || name == "desktop.ini";
}

bool NormalizeAndSplitZipPath(const std::string& raw,
                              std::vector<std::string>& segments,
                              bool& isDirMarker) {
    segments.clear();
    isDirMarker = false;
    if (raw.empty()) return false;
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7F) return false;
    }
    if (raw.front() == '/' || raw.front() == '\\') return false;

    std::string norm = raw;
    for (char& c : norm) {
        if (c == '\\') c = '/';
    }

    while (norm.rfind("./", 0) == 0) {
        norm.erase(0, 2);
    }
    if (norm.empty() || norm == ".") {
        isDirMarker = true;
        return true;
    }
    if (norm.back() == '/') {
        isDirMarker = true;
        while (!norm.empty() && norm.back() == '/') norm.pop_back();
        if (norm.empty()) return true;
    }

    size_t start = 0;
    while (start <= norm.size()) {
        size_t slash = norm.find('/', start);
        std::string seg = (slash == std::string::npos)
            ? norm.substr(start)
            : norm.substr(start, slash - start);
        if (seg.empty() || seg == "." || seg == "..") return false;
        if (segments.empty() && seg.find(':') != std::string::npos) return false;
        segments.push_back(std::move(seg));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return !segments.empty();
}

bool ExtractZipEntry(mz_zip_archive& zip,
                     mz_uint index,
                     uint64_t maxBytes,
                     uint64_t& totalExtractedBytes,
                     std::vector<uint8_t>& outData,
                     std::string& outErr) {
    outData.clear();
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&zip, index, &st)) {
        outErr = "Failed to read ZIP entry header";
        return false;
    }
    if (st.m_is_encrypted) {
        outErr = "Encrypted ZIP entries are not supported";
        return false;
    }
    if (st.m_uncomp_size > maxBytes) {
        outErr = "ZIP entry exceeds maximum allowed size";
        return false;
    }
    if (totalExtractedBytes > kMaxTotalExtractedBytes ||
        st.m_uncomp_size > kMaxTotalExtractedBytes - totalExtractedBytes) {
        outErr = "Total extracted backup size exceeds safety limit";
        return false;
    }

    auto* iter = mz_zip_reader_extract_iter_new(&zip, index, 0);
    if (!iter) {
        outErr = "Failed to initialize ZIP entry decompression";
        return false;
    }

    outData.reserve(static_cast<size_t>(std::min<uint64_t>(st.m_uncomp_size, 16ULL * 1024 * 1024)));
    uint8_t chunk[65536];
    bool ok = true;
    for (;;) {
        size_t n = mz_zip_reader_extract_iter_read(iter, chunk, sizeof(chunk));
        if (n == 0) break;
        if (outData.size() + n > maxBytes) {
            outErr = "Decompressed ZIP entry exceeds maximum allowed size";
            ok = false;
            break;
        }
        if (totalExtractedBytes + n > kMaxTotalExtractedBytes) {
            outErr = "Total extracted backup size exceeds safety limit";
            ok = false;
            break;
        }
        outData.insert(outData.end(), chunk, chunk + n);
        totalExtractedBytes += n;
    }

    const bool finished = mz_zip_reader_extract_iter_free(iter) == MZ_TRUE;
    if (!ok) {
        outData.clear();
        return false;
    }
    if (!finished || outData.size() != st.m_uncomp_size) {
        outData.clear();
        outErr = "ZIP entry failed decompression or CRC-32 check";
        return false;
    }
    return true;
}

std::vector<uint8_t> ComputeSha1Safe(const std::vector<uint8_t>& bytes) {
    const uint8_t dummy = 0;
    return FileUtil::SHA1(bytes.empty() ? &dummy : bytes.data(), bytes.size());
}

struct AppKey {
    uint32_t accountId = 0;
    uint32_t appId = 0;
    bool operator<(const AppKey& o) const {
        return accountId != o.accountId ? accountId < o.accountId : appId < o.appId;
    }
};

struct ZipBlobEntry {
    mz_uint zipIndex = 0;
    std::string relUnderBlobs;
    std::string shaLeafLower; // non-empty if path ends with a 40-hex SHA leaf (or <sha>.<ext>)
    bool hasExtensionSuffix = false;
};

struct IndexedApp {
    int stateIdx = -1;
    int manifestIdx = -1;
    int legacyManifestIdx = -1;
    int cnIdx = -1;
    int legacyCnIdx = -1;
    int rootTokenIdx = -1;
    int legacyRootTokenIdx = -1;
    int fileTokensIdx = -1;
    int legacyFileTokensIdx = -1;

    std::unordered_map<std::string, ZipBlobEntry> blobsByPath; // relUnderBlobs -> entry
    std::unordered_map<std::string, std::vector<ZipBlobEntry>> blobsBySha; // lower sha -> entries
};

bool ParseStateFromBackup(uint32_t accountId,
                          uint32_t appId,
                          const std::string& jsonText,
                          CloudStorage::CloudAppState& outState,
                          std::vector<std::string>& outActiveFiles,
                          std::string& outErrCode,
                          std::string& outErrMsg) {
    outState = {};
    outActiveFiles.clear();

    Json::Value root;
    if (!Json::ParseStrict(jsonText, root) || root.type != Json::Type::Object) {
        outErrCode = "invalid_metadata";
        outErrMsg = "state.cloudredirect is not valid JSON";
        return false;
    }
    if (root.has("files") && root["files"].type != Json::Type::Object) {
        outErrCode = "invalid_metadata";
        outErrMsg = "state.cloudredirect has invalid files map";
        return false;
    }

    if (!CloudStorage::DeserializeStateForApp(accountId, appId, jsonText, outState)) {
        outErrCode = "invalid_metadata";
        outErrMsg = "Failed to parse state.cloudredirect";
        return false;
    }

    const bool shortcut = ShortcutSaveKey::IsShortcut(appId);
    const bool relativePaths = shortcut && root["shortcut_relative_paths"].boolean();
    const std::string shortcutPrefix = shortcut ? (ShortcutSaveKey::Alias(accountId, appId) + "/") : "";

    if (root.has("files")) {
        for (const auto& [rawName, val] : root["files"].objVal) {
            if (val.type != Json::Type::Object) {
                outErrCode = "invalid_metadata";
                outErrMsg = "Invalid file entry in state.cloudredirect: " + rawName;
                return false;
            }
            uint64_t ps = 0;
            if (val.has("ps")) {
                if (!IsSafeNonNegativeInt(val["ps"], ps)) {
                    outErrCode = "invalid_metadata";
                    outErrMsg = "Invalid persistState in state.cloudredirect for " + rawName;
                    return false;
                }
            }
            if (ps != 0) {
                // Non-persisted tombstones/forgotten entries are not active save files.
                continue;
            }

            std::string logicalName = relativePaths ? (shortcutPrefix + rawName) : rawName;
            if (logicalName.empty() || !AutoCloudUtil::IsSafeRelativePath(logicalName)) {
                outErrCode = "unsafe_path";
                outErrMsg = "Unsafe filename in state.cloudredirect: " + rawName;
                return false;
            }
            if (shortcut) {
                auto rel = ShortcutSaveKey::Relative(accountId, appId, logicalName);
                if (rel.empty() || CloudIntercept::IsReservedBlobFilename(rel)) {
                    outErrCode = "unsafe_path";
                    outErrMsg = "Invalid shortcut filename in state.cloudredirect: " + rawName;
                    return false;
                }
            } else if (CloudIntercept::IsReservedBlobFilename(logicalName)) {
                outErrCode = "unsafe_path";
                outErrMsg = "Reserved filename in state.cloudredirect: " + rawName;
                return false;
            }

            if (!val.has("sha") || val["sha"].type != Json::Type::String) {
                outErrCode = "invalid_sha";
                outErrMsg = "Missing SHA-1 hash for " + rawName;
                return false;
            }
            std::string shaLower;
            std::vector<uint8_t> shaBytes;
            if (!IsStrictHexSha1(val["sha"].str(), shaLower, shaBytes)) {
                outErrCode = "invalid_sha";
                outErrMsg = "Invalid SHA-1 hash for " + rawName;
                return false;
            }

            uint64_t size = 0;
            if (!val.has("size") || !IsSafeNonNegativeInt(val["size"], size)) {
                outErrCode = "invalid_metadata";
                outErrMsg = "Missing or invalid file size for " + rawName;
                return false;
            }
            uint64_t ts = 0;
            if (val.has("ts") && !IsSafeNonNegativeInt(val["ts"], ts)) {
                outErrCode = "invalid_metadata";
                outErrMsg = "Invalid timestamp for " + rawName;
                return false;
            }

            auto it = outState.files.find(logicalName);
            if (it == outState.files.end()) {
                outErrCode = "invalid_metadata";
                outErrMsg = "Internal state mismatch for " + rawName;
                return false;
            }
            it->second.sha = std::move(shaBytes);
            it->second.size = size;
            it->second.timestamp = ts;
            it->second.persistState = 0;
            outActiveFiles.push_back(logicalName);
        }
    }

    std::sort(outActiveFiles.begin(), outActiveFiles.end());
    return true;
}

bool ParseLegacyManifestFromBackup(uint32_t appId,
                                   const std::string& manifestJson,
                                   const std::string& cnText,
                                   CloudStorage::CloudAppState& outState,
                                   std::vector<std::string>& outActiveFiles,
                                   std::string& outErrCode,
                                   std::string& outErrMsg) {
    outState = {};
    outActiveFiles.clear();

    if (ShortcutSaveKey::IsShortcut(appId)) {
        outErrCode = "missing_metadata";
        outErrMsg = "Shortcut backups require canonical state.cloudredirect";
        return false;
    }

    Json::Value root;
    if (!Json::ParseStrict(manifestJson, root) || root.type != Json::Type::Object) {
        outErrCode = "invalid_metadata";
        outErrMsg = "Legacy manifest is not valid JSON";
        return false;
    }

    if (!cnText.empty()) {
        std::string trimmed = cnText;
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
        size_t lead = 0;
        while (lead < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[lead]))) ++lead;
        trimmed.erase(0, lead);
        if (!trimmed.empty()) {
            try { outState.cn = std::stoull(trimmed); } catch (...) {}
        }
    }

    for (const auto& [name, val] : root.objVal) {
        if (val.type != Json::Type::Object) {
            outErrCode = "invalid_metadata";
            outErrMsg = "Invalid manifest entry for " + name;
            return false;
        }
        if (name.empty() || !AutoCloudUtil::IsSafeRelativePath(name) ||
            CloudIntercept::IsReservedBlobFilename(name)) {
            outErrCode = "unsafe_path";
            outErrMsg = "Unsafe or reserved filename in manifest: " + name;
            return false;
        }
        if (!val.has("sha") || val["sha"].type != Json::Type::String) {
            outErrCode = "invalid_sha";
            outErrMsg = "Missing SHA-1 hash in manifest for " + name;
            return false;
        }
        std::string shaLower;
        std::vector<uint8_t> shaBytes;
        if (!IsStrictHexSha1(val["sha"].str(), shaLower, shaBytes)) {
            outErrCode = "invalid_sha";
            outErrMsg = "Invalid SHA-1 hash in manifest for " + name;
            return false;
        }
        uint64_t size = 0;
        if (!val.has("size") || !IsSafeNonNegativeInt(val["size"], size)) {
            outErrCode = "invalid_metadata";
            outErrMsg = "Missing or invalid size in manifest for " + name;
            return false;
        }
        uint64_t ts = 0;
        if (val.has("ts") && !IsSafeNonNegativeInt(val["ts"], ts)) {
            outErrCode = "invalid_metadata";
            outErrMsg = "Invalid timestamp in manifest for " + name;
            return false;
        }
        CloudStorage::FileEntry fe;
        fe.sha = std::move(shaBytes);
        fe.size = size;
        fe.timestamp = ts;
        fe.persistState = 0;
        outState.files[name] = std::move(fe);
        outActiveFiles.push_back(name);
    }

    std::sort(outActiveFiles.begin(), outActiveFiles.end());
    return true;
}

const ZipBlobEntry* LocateBackupBlob(const IndexedApp& app,
                                     uint32_t accountId,
                                     uint32_t appId,
                                     const std::string& logicalFilename,
                                     const std::string& expectedShaHex) {
    const bool shortcut = ShortcutSaveKey::IsShortcut(appId);
    if (shortcut) {
        auto rel = ShortcutSaveKey::Relative(accountId, appId, logicalFilename);
        if (!rel.empty()) {
            std::string key = std::string(rel) + "/" + expectedShaHex;
            auto it = app.blobsByPath.find(key);
            if (it != app.blobsByPath.end()) return &it->second;
        }
        {
            std::string key = logicalFilename + "/" + expectedShaHex;
            auto it = app.blobsByPath.find(key);
            if (it != app.blobsByPath.end()) return &it->second;
        }
        auto shaIt = app.blobsBySha.find(expectedShaHex);
        if (shaIt != app.blobsBySha.end() && !shaIt->second.empty()) {
            return &shaIt->second.front();
        }
        return nullptr;
    }

    // 1) Canonical CAS: blobs/<filename>/<sha>
    {
        std::string key = logicalFilename + "/" + expectedShaHex;
        auto it = app.blobsByPath.find(key);
        if (it != app.blobsByPath.end()) return &it->second;
    }
    // 2) Legacy CAS: blobs/<sha>
    {
        auto it = app.blobsByPath.find(expectedShaHex);
        if (it != app.blobsByPath.end()) return &it->second;
    }
    // 3) Deduplicated content-addressed blob under another filename with same SHA
    {
        auto shaIt = app.blobsBySha.find(expectedShaHex);
        if (shaIt != app.blobsBySha.end() && !shaIt->second.empty()) {
            return &shaIt->second.front();
        }
    }
    // 4) Legacy flat blob: blobs/<filename>
    {
        auto it = app.blobsByPath.find(logicalFilename);
        if (it != app.blobsByPath.end()) return &it->second;
    }
    return nullptr;
}

void ParseRootTokensText(const std::string& text, std::unordered_set<std::string>& out) {
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (!line.empty()) out.insert(line);
    }
}

void ParseFileTokensText(const std::string& text,
                         std::unordered_map<std::string, std::string>& out) {
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty()) continue;
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string name = line.substr(0, tab);
        std::string token = line.substr(tab + 1);
        if (!name.empty()) out[name] = token;
    }
}

uint32_t RemapMachineIndex(const std::vector<std::string>& srcMachines,
                           uint32_t srcIndex,
                           std::vector<std::string>& dstMachines) {
    if (srcIndex >= srcMachines.size()) return 0;
    const std::string& name = srcMachines[srcIndex];
    for (size_t i = 0; i < dstMachines.size(); ++i) {
        if (dstMachines[i] == name) return static_cast<uint32_t>(i);
    }
    dstMachines.push_back(name);
    return static_cast<uint32_t>(dstMachines.size() - 1);
}

void InvalidateGoogleDriveAppListCache(uint32_t accountId) {
#ifndef _WIN32
    std::string cachePath = XdgStateHome() + "/CloudRedirect/remote-apps/gdrive/" +
                            std::to_string(accountId) + ".json";
    std::error_code ec;
    std::filesystem::remove(FileUtil::Utf8ToPath(cachePath), ec);
#else
    (void)accountId;
#endif
}

struct LocalSnapshotEntry {
    std::vector<uint8_t> sha;
    uint64_t timestamp = 0;
    uint64_t size = 0;
};

Json::Value ConflictToJson(const ConflictRecord& c) {
    Json::Value obj = Json::Object();
    obj.objVal["account_id"] = Json::String(std::to_string(c.accountId));
    obj.objVal["app_id"] = Json::String(std::to_string(c.appId));
    obj.objVal["file"] = Json::String(c.filename);
    obj.objVal["reason"] = Json::String(c.reason);
    obj.objVal["backup_sha"] = Json::String(c.backupSha);
    obj.objVal["existing_sha"] = Json::String(c.existingSha);
    obj.objVal["backup_ts"] = Json::Number(static_cast<double>(c.backupTimestamp));
    obj.objVal["existing_ts"] = Json::Number(static_cast<double>(c.existingTimestamp));
    obj.objVal["backup_size"] = Json::Number(static_cast<double>(c.backupSize));
    obj.objVal["existing_size"] = Json::Number(static_cast<double>(c.existingSize));
    return obj;
}

Json::Value ErrorToJson(const ErrorRecord& e) {
    Json::Value obj = Json::Object();
    obj.objVal["code"] = Json::String(e.code);
    if (e.accountId != 0) obj.objVal["account_id"] = Json::String(std::to_string(e.accountId));
    if (e.appId != 0) obj.objVal["app_id"] = Json::String(std::to_string(e.appId));
    if (!e.filename.empty()) obj.objVal["file"] = Json::String(e.filename);
    obj.objVal["message"] = Json::String(e.message);
    return obj;
}

Json::Value AppReportToJson(const AppReport& a) {
    Json::Value obj = Json::Object();
    obj.objVal["account_id"] = Json::String(std::to_string(a.accountId));
    obj.objVal["app_id"] = Json::String(std::to_string(a.appId));
    obj.objVal["status"] = Json::String(a.status);
    obj.objVal["imported"] = Json::Number(static_cast<double>(a.imported));
    obj.objVal["skipped_identical"] = Json::Number(static_cast<double>(a.skippedIdentical));
    obj.objVal["preserved_newer"] = Json::Number(static_cast<double>(a.preservedNewer));
    obj.objVal["conflicts"] = Json::Number(static_cast<double>(a.conflicts));
    obj.objVal["invalid"] = Json::Number(static_cast<double>(a.invalid));
    obj.objVal["published"] = JsonBoolVal(a.published);
    obj.objVal["cn"] = Json::Number(static_cast<double>(a.cn));
    return obj;
}

} // namespace

std::string SerializeCompleteEvent(const ImportResult& result) {
    Json::Value obj = Json::Object();
    obj.objVal["type"] = Json::String("complete");
    obj.objVal["success"] = JsonBoolVal(result.success);
    obj.objVal["provider"] = Json::String(result.provider);
    if (!result.layout.empty()) obj.objVal["layout"] = Json::String(result.layout);
    obj.objVal["apps_total"] = Json::Number(static_cast<double>(result.appsTotal));
    obj.objVal["apps_imported"] = Json::Number(static_cast<double>(result.appsImported));
    obj.objVal["apps_unchanged"] = Json::Number(static_cast<double>(result.appsUnchanged));
    obj.objVal["apps_failed"] = Json::Number(static_cast<double>(result.appsFailed));
    obj.objVal["files_total"] = Json::Number(static_cast<double>(result.filesTotal));
    obj.objVal["files_validated"] = Json::Number(static_cast<double>(result.filesValidated));
    obj.objVal["files_imported"] = Json::Number(static_cast<double>(result.filesImported));
    obj.objVal["files_skipped_identical"] = Json::Number(static_cast<double>(result.filesSkippedIdentical));
    obj.objVal["files_preserved_newer"] = Json::Number(static_cast<double>(result.filesPreservedNewer));
    obj.objVal["files_conflict"] = Json::Number(static_cast<double>(result.filesConflict));
    obj.objVal["files_invalid"] = Json::Number(static_cast<double>(result.filesInvalid));
    obj.objVal["files_failed"] = Json::Number(static_cast<double>(result.filesFailed));
    obj.objVal["bytes_imported"] = Json::Number(static_cast<double>(result.bytesImported));

    Json::Value conflictsArr = Json::Array();
    const size_t conflictLimit = std::min(result.conflicts.size(), kMaxSerializedDetails);
    for (size_t i = 0; i < conflictLimit; ++i) {
        conflictsArr.arrVal.push_back(ConflictToJson(result.conflicts[i]));
    }
    obj.objVal["conflicts"] = std::move(conflictsArr);

    Json::Value errorsArr = Json::Array();
    const size_t errorLimit = std::min(result.errors.size(), kMaxSerializedDetails);
    for (size_t i = 0; i < errorLimit; ++i) {
        errorsArr.arrVal.push_back(ErrorToJson(result.errors[i]));
    }
    obj.objVal["errors"] = std::move(errorsArr);

    Json::Value appsArr = Json::Array();
    for (const auto& app : result.apps) {
        appsArr.arrVal.push_back(AppReportToJson(app));
    }
    obj.objVal["apps"] = std::move(appsArr);

    return Json::Stringify(obj);
}

ImportResult ImportBackupZip(const std::string& zipPath,
                             const std::string& providerName,
                             const EventCallback& onEvent,
                             const AuthFailedCheck& isAuthFailed) {
    ImportResult result;
    result.provider = providerName;
    LOG("[BackupImport] Starting ZIP backup import: provider=%s zip=%s",
        providerName.c_str(), zipPath.c_str());

    auto emit = [&](const Json::Value& v) {
        if (onEvent) onEvent(Json::Stringify(v));
    };

    auto emitStatus = [&](const std::string& phase, const std::string& message) {
        Json::Value obj = Json::Object();
        obj.objVal["type"] = Json::String("status");
        obj.objVal["phase"] = Json::String(phase);
        obj.objVal["message"] = Json::String(message);
        emit(obj);
    };

    auto recordError = [&](const std::string& code,
                           uint32_t accountId,
                           uint32_t appId,
                           const std::string& filename,
                           const std::string& message) {
        ErrorRecord rec{code, accountId, appId, filename, message};
        result.errors.push_back(rec);
        Json::Value obj = ErrorToJson(rec);
        obj.objVal["type"] = Json::String("error");
        emit(obj);
    };

    auto recordConflict = [&](const ConflictRecord& rec) {
        result.conflicts.push_back(rec);
        result.filesConflict++;
        Json::Value obj = ConflictToJson(rec);
        obj.objVal["type"] = Json::String("conflict");
        emit(obj);
    };

    auto emitProgress = [&](const std::string& phase,
                            uint32_t accountId,
                            uint32_t appId,
                            const std::string& file,
                            int64_t done,
                            int64_t appsDone) {
        Json::Value obj = Json::Object();
        obj.objVal["type"] = Json::String("progress");
        obj.objVal["phase"] = Json::String(phase);
        if (accountId != 0) obj.objVal["account_id"] = Json::String(std::to_string(accountId));
        if (appId != 0) obj.objVal["app_id"] = Json::String(std::to_string(appId));
        if (!file.empty()) obj.objVal["file"] = Json::String(file);
        obj.objVal["done"] = Json::Number(static_cast<double>(done));
        obj.objVal["total"] = Json::Number(static_cast<double>(result.filesTotal));
        obj.objVal["apps_done"] = Json::Number(static_cast<double>(appsDone));
        obj.objVal["apps_total"] = Json::Number(static_cast<double>(result.appsTotal));
        obj.objVal["files_validated"] = Json::Number(static_cast<double>(result.filesValidated));
        obj.objVal["files_imported"] = Json::Number(static_cast<double>(result.filesImported));
        obj.objVal["files_skipped_identical"] = Json::Number(static_cast<double>(result.filesSkippedIdentical));
        obj.objVal["files_preserved_newer"] = Json::Number(static_cast<double>(result.filesPreservedNewer));
        obj.objVal["files_conflict"] = Json::Number(static_cast<double>(result.filesConflict));
        obj.objVal["files_invalid"] = Json::Number(static_cast<double>(result.filesInvalid));
        obj.objVal["bytes_imported"] = Json::Number(static_cast<double>(result.bytesImported));
        emit(obj);
    };

    auto finish = [&]() -> ImportResult {
        result.success = (result.appsFailed == 0 &&
                          result.filesInvalid == 0 &&
                          result.filesFailed == 0 &&
                          result.errors.empty());
        LOG("[BackupImport] Finished: success=%d provider=%s layout=%s apps=%lld/%lld failed_apps=%lld "
            "imported=%lld skipped=%lld preserved=%lld conflicts=%lld invalid=%lld failed_files=%lld errors=%zu",
            result.success ? 1 : 0, result.provider.c_str(), result.layout.c_str(),
            static_cast<long long>(result.appsImported), static_cast<long long>(result.appsTotal),
            static_cast<long long>(result.appsFailed), static_cast<long long>(result.filesImported),
            static_cast<long long>(result.filesSkippedIdentical),
            static_cast<long long>(result.filesPreservedNewer),
            static_cast<long long>(result.filesConflict),
            static_cast<long long>(result.filesInvalid),
            static_cast<long long>(result.filesFailed),
            result.errors.size());
        if (onEvent) onEvent(SerializeCompleteEvent(result));
        return result;
    };

    emitStatus("scanning", "Scanning ZIP backup...");

    // 1) Open ZIP archive via streaming FILE* callback (works with MINIZ_NO_STDIO).
    ZipArchiveGuard guard;
    std::error_code fsEc;
    auto fsPath = FileUtil::Utf8ToPath(zipPath);
    if (!std::filesystem::is_regular_file(fsPath, fsEc) || fsEc) {
        recordError("invalid_zip", 0, 0, {}, "Backup ZIP file could not be opened");
        return finish();
    }
    uint64_t zipFileSize = std::filesystem::file_size(fsPath, fsEc);
    if (fsEc || zipFileSize == 0) {
        recordError("invalid_zip", 0, 0, {}, "Backup ZIP file is empty or unreadable");
        return finish();
    }

    guard.file = fopen(zipPath.c_str(), "rb");
    if (!guard.file) {
        recordError("invalid_zip", 0, 0, {}, "Failed to open backup ZIP file");
        return finish();
    }

    ZipFileReader reader{guard.file, zipFileSize};
    mz_zip_zero_struct(&guard.zip);
    guard.zip.m_pRead = ZipReadCallback;
    guard.zip.m_pIO_opaque = &reader;

    if (!mz_zip_reader_init(&guard.zip, zipFileSize, 0)) {
        recordError("invalid_zip", 0, 0, {}, "Invalid or corrupted ZIP archive");
        return finish();
    }
    guard.active = true;

    const mz_uint numEntries = mz_zip_reader_get_num_files(&guard.zip);
    if (numEntries == 0) {
        recordError("invalid_backup_structure", 0, 0, {}, "ZIP archive is empty");
        return finish();
    }
    if (numEntries > kMaxArchiveEntries) {
        recordError("invalid_zip", 0, 0, {}, "ZIP archive contains too many entries");
        return finish();
    }

    // 2) Scan central directory and index both supported structures:
    //    - CloudRedirect/<SteamID>/<AppID>/...
    //    - <SteamID>/<AppID>/...
    std::map<AppKey, IndexedApp> apps;
    bool sawCloudRedirectRoot = false;
    bool sawDirectRoot = false;
    std::unordered_set<std::string> seenCanonicalPaths;

    for (mz_uint i = 0; i < numEntries; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&guard.zip, i, &st)) {
            recordError("invalid_zip", 0, 0, {}, "Failed to inspect ZIP entry #" + std::to_string(i));
            return finish();
        }
        if (st.m_is_encrypted) {
            recordError("encrypted_zip", 0, 0, st.m_filename, "Encrypted ZIP backups are not supported");
            return finish();
        }

        // Reject Unix symlinks inside ZIP archives.
        const uint32_t unixMode = (st.m_external_attr >> 16) & 0170000u;
        if (unixMode == 0120000u) {
            recordError("unsafe_path", 0, 0, st.m_filename, "ZIP archive contains a symbolic link");
            return finish();
        }

        std::string rawName(st.m_filename);
        std::vector<std::string> segs;
        bool isDirMarker = false;
        if (!NormalizeAndSplitZipPath(rawName, segs, isDirMarker)) {
            recordError("unsafe_path", 0, 0, rawName, "Unsafe path in ZIP archive: " + rawName);
            return finish();
        }
        if (isDirMarker || mz_zip_reader_is_file_a_directory(&guard.zip, i)) continue;
        if (segs.empty()) continue;

        // Ignore macOS archive resource metadata and OS desktop junk outside blobs/.
        if (segs[0] == "__MACOSX") continue;
        if (segs.size() == 1 && IsIgnoredOsJunkBasename(segs[0])) continue;

        size_t offset = 0;
        bool underCloudRedirect = false;
        if (segs[0] == "CloudRedirect") {
            underCloudRedirect = true;
            offset = 1;
            if (segs.size() == 2 && IsIgnoredOsJunkBasename(segs[1])) continue;
        }

        if (segs.size() < offset + 3) {
            // Allow OS junk directly under <SteamID>/ too.
            if (segs.size() == offset + 2 && IsIgnoredOsJunkBasename(segs[offset + 1])) continue;
            recordError("invalid_backup_structure", 0, 0, rawName,
                        "Unexpected file outside <SteamID>/<AppID>/ structure: " + rawName);
            return finish();
        }

        uint32_t accountId = 0;
        if (!ParseSteamAccountId(segs[offset], accountId)) {
            recordError("invalid_backup_structure", 0, 0, rawName,
                        "Invalid SteamID folder in backup ZIP: " + segs[offset]);
            return finish();
        }

        uint32_t appId = 0;
        if (!ParseAppId(segs[offset + 1], appId)) {
            recordError("invalid_backup_structure", 0, 0, rawName,
                        "Invalid AppID folder in backup ZIP: " + segs[offset + 1]);
            return finish();
        }

        if (underCloudRedirect) sawCloudRedirectRoot = true;
        else sawDirectRoot = true;

        // Account-scope folder (appId 0, e.g. stats.json) is skipped gracefully.
        if (appId == CloudIntercept::kAccountScopeAppId) continue;

        std::string subpath;
        for (size_t s = offset + 2; s < segs.size(); ++s) {
            if (s > offset + 2) subpath += '/';
            subpath += segs[s];
        }
        std::string canonicalKey = std::to_string(accountId) + "/" + std::to_string(appId) + "/" + subpath;
        if (!seenCanonicalPaths.insert(canonicalKey).second) {
            recordError("invalid_zip", accountId, appId, subpath,
                        "Duplicate entry in ZIP archive: " + canonicalKey);
            return finish();
        }

        auto& app = apps[AppKey{accountId, appId}];
        if (segs[offset + 2] == "blobs") {
            if (segs.size() < offset + 4) continue;
            std::string relUnderBlobs;
            for (size_t s = offset + 3; s < segs.size(); ++s) {
                if (s > offset + 3) relUnderBlobs += '/';
                relUnderBlobs += segs[s];
            }
            ZipBlobEntry entry;
            entry.zipIndex = i;
            entry.relUnderBlobs = relUnderBlobs;

            // Detect CAS SHA-1 leaf (exact 40-char hex, or Google Drive's
            // MIME-appended "<40-hex>.<ext>" such as ".xml").
            const std::string& leaf = segs.back();
            std::string shaLower;
            bool hasExtSuffix = false;
            if (ExtractCasShaLeaf(leaf, shaLower, hasExtSuffix)) {
                entry.shaLeafLower = shaLower;
                entry.hasExtensionSuffix = hasExtSuffix;
                std::string canonicalRel =
                    relUnderBlobs.substr(0, relUnderBlobs.size() - leaf.size()) + shaLower;
                if (canonicalRel != relUnderBlobs) {
                    auto existing = app.blobsByPath.find(canonicalRel);
                    if (existing == app.blobsByPath.end() ||
                        (existing->second.hasExtensionSuffix && !hasExtSuffix)) {
                        app.blobsByPath[canonicalRel] = entry;
                    }
                }
                auto& bySha = app.blobsBySha[shaLower];
                if (!hasExtSuffix) {
                    bySha.insert(bySha.begin(), entry);
                } else {
                    bySha.push_back(entry);
                }
            }
            auto existingExact = app.blobsByPath.find(relUnderBlobs);
            if (existingExact == app.blobsByPath.end() ||
                (existingExact->second.hasExtensionSuffix && !entry.hasExtensionSuffix)) {
                app.blobsByPath[relUnderBlobs] = std::move(entry);
            }
        } else if (segs[offset + 2] == "staging") {
            // Transient staging files are ignored.
            continue;
        } else if (segs.size() == offset + 3) {
            const std::string& meta = segs[offset + 2];
            if (meta == CloudStorage::kStateFilename) app.stateIdx = static_cast<int>(i);
            else if (meta == CloudIntercept::kManifestFilename) app.manifestIdx = static_cast<int>(i);
            else if (meta == CloudIntercept::kLegacyManifestFilename) app.legacyManifestIdx = static_cast<int>(i);
            else if (meta == CloudIntercept::kCNFilename) app.cnIdx = static_cast<int>(i);
            else if (meta == CloudIntercept::kLegacyCNFilename) app.legacyCnIdx = static_cast<int>(i);
            else if (meta == CloudIntercept::kRootTokenFilename) app.rootTokenIdx = static_cast<int>(i);
            else if (meta == CloudIntercept::kLegacyRootTokenFilename) app.legacyRootTokenIdx = static_cast<int>(i);
            else if (meta == CloudIntercept::kFileTokensFilename) app.fileTokensIdx = static_cast<int>(i);
            else if (meta == CloudIntercept::kLegacyFileTokensFilename) app.legacyFileTokensIdx = static_cast<int>(i);
            // Other per-app bookkeeping files (deleted.*, manifest.<N>.cloudredirect, stats.json, OS junk) ignored.
        }
    }

    if (apps.empty()) {
        recordError("invalid_backup_structure", 0, 0, {},
                    "ZIP archive does not contain any CloudRedirect game save folders");
        return finish();
    }

    if (sawCloudRedirectRoot && sawDirectRoot) result.layout = "mixed";
    else if (sawCloudRedirectRoot) result.layout = "cloudredirect_root";
    else result.layout = "direct_root";

    result.appsTotal = static_cast<int64_t>(apps.size());

    // 3) Pre-parse metadata for all apps to determine total active files for progress reporting.
    struct PreparedApp {
        AppKey key;
        const IndexedApp* indexed = nullptr;
        bool metadataOk = false;
        std::string metaErrCode;
        std::string metaErrMsg;
        CloudStorage::CloudAppState backupState;
        std::vector<std::string> activeFiles;
        std::unordered_set<std::string> backupRootTokens;
        std::unordered_map<std::string, std::string> backupFileTokens;
    };

    uint64_t totalExtractedBytes = 0;
    std::vector<PreparedApp> preparedApps;
    preparedApps.reserve(apps.size());

    for (const auto& [key, indexed] : apps) {
        PreparedApp prep;
        prep.key = key;
        prep.indexed = &indexed;

        if (indexed.stateIdx >= 0) {
            std::vector<uint8_t> rawState;
            std::string err;
            if (!ExtractZipEntry(guard.zip, static_cast<mz_uint>(indexed.stateIdx),
                                 kMaxMetadataBytes, totalExtractedBytes, rawState, err)) {
                prep.metaErrCode = "corrupt_zip_entry";
                prep.metaErrMsg = "Failed to extract state.cloudredirect: " + err;
            } else {
                std::string json(rawState.begin(), rawState.end());
                prep.metadataOk = ParseStateFromBackup(key.accountId, key.appId, json,
                                                       prep.backupState, prep.activeFiles,
                                                       prep.metaErrCode, prep.metaErrMsg);
            }
        } else if (indexed.manifestIdx >= 0 || indexed.legacyManifestIdx >= 0) {
            int mIdx = indexed.manifestIdx >= 0 ? indexed.manifestIdx : indexed.legacyManifestIdx;
            std::vector<uint8_t> rawManifest;
            std::string err;
            if (!ExtractZipEntry(guard.zip, static_cast<mz_uint>(mIdx),
                                 kMaxMetadataBytes, totalExtractedBytes, rawManifest, err)) {
                prep.metaErrCode = "corrupt_zip_entry";
                prep.metaErrMsg = "Failed to extract manifest metadata: " + err;
            } else {
                std::string cnText;
                int cIdx = indexed.cnIdx >= 0 ? indexed.cnIdx : indexed.legacyCnIdx;
                if (cIdx >= 0) {
                    std::vector<uint8_t> rawCn;
                    std::string cnErr;
                    if (ExtractZipEntry(guard.zip, static_cast<mz_uint>(cIdx),
                                        1024, totalExtractedBytes, rawCn, cnErr)) {
                        cnText.assign(rawCn.begin(), rawCn.end());
                    }
                }
                std::string manifestJson(rawManifest.begin(), rawManifest.end());
                prep.metadataOk = ParseLegacyManifestFromBackup(key.appId, manifestJson, cnText,
                                                                prep.backupState, prep.activeFiles,
                                                                prep.metaErrCode, prep.metaErrMsg);
            }
        } else {
            prep.metaErrCode = "missing_metadata";
            prep.metaErrMsg = "Missing state.cloudredirect metadata for app " + std::to_string(key.appId);
        }

        if (prep.metadataOk) {
            int rtIdx = indexed.rootTokenIdx >= 0 ? indexed.rootTokenIdx : indexed.legacyRootTokenIdx;
            if (rtIdx >= 0) {
                std::vector<uint8_t> raw;
                std::string err;
                if (ExtractZipEntry(guard.zip, static_cast<mz_uint>(rtIdx),
                                    kMaxMetadataBytes, totalExtractedBytes, raw, err)) {
                    ParseRootTokensText(std::string(raw.begin(), raw.end()), prep.backupRootTokens);
                }
            }
            int ftIdx = indexed.fileTokensIdx >= 0 ? indexed.fileTokensIdx : indexed.legacyFileTokensIdx;
            if (ftIdx >= 0) {
                std::vector<uint8_t> raw;
                std::string err;
                if (ExtractZipEntry(guard.zip, static_cast<mz_uint>(ftIdx),
                                    kMaxMetadataBytes, totalExtractedBytes, raw, err)) {
                    ParseFileTokensText(std::string(raw.begin(), raw.end()), prep.backupFileTokens);
                }
            }
            result.filesTotal += static_cast<int64_t>(prep.activeFiles.size());
        }

        preparedApps.push_back(std::move(prep));
    }

    {
        Json::Value startObj = Json::Object();
        startObj.objVal["type"] = Json::String("start");
        startObj.objVal["layout"] = Json::String(result.layout);
        startObj.objVal["apps_total"] = Json::Number(static_cast<double>(result.appsTotal));
        startObj.objVal["files_total"] = Json::Number(static_cast<double>(result.filesTotal));
        emit(startObj);
    }

    const bool cloudActive = CloudStorage::IsCloudActive();
    int64_t filesProcessed = 0;
    int64_t appsDone = 0;
    std::set<uint32_t> importedAccounts;

    // 4) Process each app atomically: validate all active files -> compare -> upload -> publish -> persist local.
    for (const auto& prep : preparedApps) {
        const uint32_t accountId = prep.key.accountId;
        const uint32_t appId = prep.key.appId;

        AppReport appReport;
        appReport.accountId = accountId;
        appReport.appId = appId;

        if (!prep.metadataOk) {
            recordError(prep.metaErrCode, accountId, appId, CloudStorage::kStateFilename, prep.metaErrMsg);
            appReport.status = "failed";
            result.appsFailed++;
            result.apps.push_back(std::move(appReport));
            appsDone++;
            emitProgress("validating", accountId, appId, CloudStorage::kStateFilename, filesProcessed, appsDone);
            continue;
        }

        if (prep.activeFiles.empty()) {
            appReport.status = "unchanged";
            result.appsUnchanged++;
            result.apps.push_back(std::move(appReport));
            appsDone++;
            emitProgress("validating", accountId, appId, {}, filesProcessed, appsDone);
            continue;
        }

        // 4a) Validate SHA-1 integrity and size for EVERY active file in this app BEFORE any mutation.
        struct ValidatedBackupFile {
            std::string filename;
            CloudStorage::FileEntry entry;
            std::string shaHex;
            mz_uint zipIndex = 0;
        };

        std::vector<ValidatedBackupFile> validated;
        validated.reserve(prep.activeFiles.size());
        bool appValid = true;

        for (const auto& filename : prep.activeFiles) {
            const auto& fe = prep.backupState.files.at(filename);
            const std::string expectedShaHex = CloudStorage::ShaToHex(fe.sha);

            const ZipBlobEntry* blobEntry = LocateBackupBlob(*prep.indexed, accountId, appId,
                                                             filename, expectedShaHex);
            if (!blobEntry) {
                recordError("missing_blob", accountId, appId, filename,
                            "Missing blob in backup ZIP for " + filename + " (expected SHA-1 " + expectedShaHex + ")");
                appValid = false;
                appReport.invalid++;
                result.filesInvalid++;
                filesProcessed++;
                emitProgress("validating", accountId, appId, filename, filesProcessed, appsDone);
                continue;
            }

            std::vector<uint8_t> bytes;
            std::string extractErr;
            if (!ExtractZipEntry(guard.zip, blobEntry->zipIndex, kMaxSingleBlobBytes,
                                 totalExtractedBytes, bytes, extractErr)) {
                recordError("corrupt_zip_entry", accountId, appId, filename,
                            "Corrupt ZIP entry for " + filename + ": " + extractErr);
                appValid = false;
                appReport.invalid++;
                result.filesInvalid++;
                filesProcessed++;
                emitProgress("validating", accountId, appId, filename, filesProcessed, appsDone);
                continue;
            }

            if (bytes.size() != fe.size) {
                recordError("size_mismatch", accountId, appId, filename,
                            "Size mismatch for " + filename + " (expected " + std::to_string(fe.size) +
                            " bytes, got " + std::to_string(bytes.size()) + ")");
                appValid = false;
                appReport.invalid++;
                result.filesInvalid++;
                filesProcessed++;
                emitProgress("validating", accountId, appId, filename, filesProcessed, appsDone);
                continue;
            }

            const auto actualSha = ComputeSha1Safe(bytes);
            const std::string actualShaHex = CloudStorage::ShaToHex(actualSha);
            if (actualSha != fe.sha) {
                recordError("sha1_mismatch", accountId, appId, filename,
                            "SHA-1 mismatch for " + filename + " (expected " + expectedShaHex +
                            ", got " + actualShaHex + ")");
                appValid = false;
                appReport.invalid++;
                result.filesInvalid++;
                filesProcessed++;
                emitProgress("validating", accountId, appId, filename, filesProcessed, appsDone);
                continue;
            }

            result.filesValidated++;
            filesProcessed++;
            validated.push_back(ValidatedBackupFile{filename, fe, expectedShaHex, blobEntry->zipIndex});
            emitProgress("validating", accountId, appId, filename, filesProcessed, appsDone);
        }

        if (!appValid) {
            appReport.status = "failed";
            result.appsFailed++;
            result.apps.push_back(std::move(appReport));
            appsDone++;
            continue;
        }

        // 4b) Inspect existing cloud and local state for this app.
        // Fetch cloud state FIRST so a provider/auth failure never creates empty
        // local storage folders for apps that were not imported.
        bool cloudExists = false;
        CloudStorage::CloudAppState cloudState;
        if (cloudActive) {
            auto fetchRes = CloudStorage::FetchCloudState(accountId, appId);
            if (fetchRes.status != CloudStorage::StateFetchStatus::Ok &&
                fetchRes.status != CloudStorage::StateFetchStatus::NotFound) {
                if (isAuthFailed && isAuthFailed()) {
                    LOG("[BackupImport] Aborting import: provider '%s' authentication failed while reading app %u",
                        providerName.c_str(), appId);
                    recordError("not_authenticated", accountId, appId, CloudStorage::kStateFilename,
                                "Authentication failed with " + providerName +
                                "; reconnect your account in Lumen and try again");
                    appReport.status = "failed";
                    result.appsFailed++;
                    result.filesFailed += static_cast<int64_t>(validated.size());
                    result.apps.push_back(std::move(appReport));
                    appsDone++;
                    break;
                }
                LOG("[BackupImport] App %u: FetchCloudState failed (status=%d)",
                    appId, static_cast<int>(fetchRes.status));
                recordError("cloud_state_fetch_failed", accountId, appId, CloudStorage::kStateFilename,
                            "Failed to read existing cloud state for app " + std::to_string(appId));
                appReport.status = "failed";
                result.appsFailed++;
                result.filesFailed += static_cast<int64_t>(validated.size());
                result.apps.push_back(std::move(appReport));
                appsDone++;
                continue;
            }
            if (fetchRes.status == CloudStorage::StateFetchStatus::Ok) {
                cloudExists = true;
                cloudState = std::move(fetchRes.state);
            }
        }

        uint64_t localCN = 0;
        std::vector<LocalStorage::FileEntry> localList;
        CloudStorage::Manifest localManifest;
        {
            std::error_code localDirEc;
            const auto localAppPath = FileUtil::Utf8ToPath(LocalStorage::GetAppPath(accountId, appId));
            if (std::filesystem::is_directory(localAppPath, localDirEc) && !localDirEc) {
                localCN = LocalStorage::GetChangeNumber(accountId, appId);
                localList = LocalStorage::GetFileList(accountId, appId);
                localManifest = CloudStorage::LoadLocalManifest(accountId, appId);
            }
        }

        std::unordered_map<std::string, LocalSnapshotEntry> localMap;
        localMap.reserve(localList.size());
        for (const auto& lfe : localList) {
            if (CloudIntercept::IsReservedBlobFilename(lfe.filename)) continue;
            LocalSnapshotEntry snap;
            snap.sha = lfe.sha;
            snap.size = lfe.rawSize;
            snap.timestamp = lfe.timestamp;
            auto mit = localManifest.find(lfe.filename);
            if (mit != localManifest.end() && mit->second.sha == lfe.sha && mit->second.timestamp > 0) {
                snap.timestamp = mit->second.timestamp;
            }
            localMap[lfe.filename] = std::move(snap);
        }

        // 4c) Decide per file: import / skip identical / preserve newer / inconclusive conflict.
        std::vector<const ValidatedBackupFile*> toImport;
        std::unordered_set<std::string> importedNames;

        auto decideAgainstSingle = [&](const ValidatedBackupFile& bf,
                                       const std::vector<uint8_t>& existingSha,
                                       uint64_t existingTs,
                                       uint64_t existingSize,
                                       bool existingIsTombstone) {
            if (!existingIsTombstone) {
                if (existingSha.size() != 20) {
                    appReport.conflicts++;
                    recordConflict({accountId, appId, bf.filename, "missing_existing_sha",
                                    bf.shaHex, CloudStorage::ShaToHex(existingSha),
                                    bf.entry.timestamp, existingTs, bf.entry.size, existingSize});
                    return;
                }
                if (existingSha == bf.entry.sha) {
                    appReport.skippedIdentical++;
                    result.filesSkippedIdentical++;
                    return;
                }
            }

            if (bf.entry.timestamp == 0 || existingTs == 0) {
                appReport.conflicts++;
                recordConflict({accountId, appId, bf.filename, "missing_timestamp",
                                bf.shaHex, CloudStorage::ShaToHex(existingSha),
                                bf.entry.timestamp, existingTs, bf.entry.size, existingSize});
                return;
            }
            if (existingTs > bf.entry.timestamp) {
                appReport.preservedNewer++;
                result.filesPreservedNewer++;
                return;
            }
            if (bf.entry.timestamp == existingTs) {
                appReport.conflicts++;
                recordConflict({accountId, appId, bf.filename, "equal_timestamp",
                                bf.shaHex, CloudStorage::ShaToHex(existingSha),
                                bf.entry.timestamp, existingTs, bf.entry.size, existingSize});
                return;
            }
            // Strictly newer backup save (bf.entry.timestamp > existingTs).
            toImport.push_back(&bf);
            importedNames.insert(bf.filename);
        };

        for (const auto& bf : validated) {
            if (!cloudActive) {
                auto lit = localMap.find(bf.filename);
                if (lit == localMap.end()) {
                    toImport.push_back(&bf);
                    importedNames.insert(bf.filename);
                } else {
                    decideAgainstSingle(bf, lit->second.sha, lit->second.timestamp,
                                        lit->second.size, false);
                }
                continue;
            }

            auto cit = cloudState.files.find(bf.filename);
            auto lit = localMap.find(bf.filename);
            const bool inCloud = (cit != cloudState.files.end());
            const bool inLocal = (lit != localMap.end());
            const bool localAtOrAhead = (localCN >= cloudState.cn);

            if (inCloud) {
                const auto& ce = cit->second;
                const bool cloudActiveFile = (ce.persistState == 0);

                // Detect pre-existing unsynced local-vs-cloud divergence for this file.
                if (cloudActiveFile && inLocal && localAtOrAhead &&
                    ce.sha.size() == 20 && lit->second.sha != ce.sha) {
                    bool backupOlderThanEither =
                        bf.entry.timestamp > 0 &&
                        ((ce.timestamp > 0 && ce.timestamp > bf.entry.timestamp) ||
                         (lit->second.timestamp > 0 && lit->second.timestamp > bf.entry.timestamp));
                    if (backupOlderThanEither) {
                        appReport.preservedNewer++;
                        result.filesPreservedNewer++;
                    } else {
                        appReport.conflicts++;
                        recordConflict({accountId, appId, bf.filename, "local_cloud_diverged",
                                        bf.shaHex, CloudStorage::ShaToHex(lit->second.sha),
                                        bf.entry.timestamp,
                                        std::max(ce.timestamp, lit->second.timestamp),
                                        bf.entry.size, lit->second.size});
                    }
                    continue;
                }

                decideAgainstSingle(bf, ce.sha, ce.timestamp, ce.size, !cloudActiveFile);
            } else if (inLocal && localAtOrAhead) {
                // Not in cloud yet, but present in local cache (e.g. unsynced local save or fresh provider).
                if (lit->second.sha == bf.entry.sha) {
                    // Content matches local identically, and is missing in cloud -> publish to cloud.
                    toImport.push_back(&bf);
                    importedNames.insert(bf.filename);
                } else {
                    decideAgainstSingle(bf, lit->second.sha, lit->second.timestamp,
                                        lit->second.size, false);
                }
            } else {
                // Absent from cloud (and absent from local or local is stale behind cloudCN).
                toImport.push_back(&bf);
                importedNames.insert(bf.filename);
            }
        }

        if (toImport.empty()) {
            appReport.status = (appReport.conflicts > 0) ? "conflict" : "unchanged";
            appReport.cn = cloudActive ? cloudState.cn : localCN;
            result.appsUnchanged++;
            result.apps.push_back(std::move(appReport));
            appsDone++;
            emitProgress("importing", accountId, appId, {}, filesProcessed, appsDone);
            continue;
        }

        // 4d) Upload blobs and publish metadata reusing CloudRedirect's storage system.
        if (cloudActive) {
            if (cloudExists && ShortcutSaveKey::IsShortcut(appId) &&
                !cloudState.shortcutKey.empty() && !prep.backupState.shortcutKey.empty() &&
                cloudState.shortcutKey != prep.backupState.shortcutKey) {
                recordError("shortcut_identity_mismatch", accountId, appId, {},
                            "Shortcut backup key does not match existing remote shortcut slot");
                appReport.status = "failed";
                result.appsFailed++;
                result.apps.push_back(std::move(appReport));
                appsDone++;
                emitProgress("importing", accountId, appId, {}, filesProcessed, appsDone);
                continue;
            }
            CloudStorage::CloudAppState mergedState = cloudExists ? cloudState : CloudStorage::CloudAppState{};
            if (!cloudExists) {
                mergedState.version = 2;
                mergedState.appBuildId = prep.backupState.appBuildId;
                mergedState.quota = prep.backupState.quota;
                mergedState.machines = prep.backupState.machines;
                mergedState.shortcutKey = prep.backupState.shortcutKey;
                mergedState.shortcutName = prep.backupState.shortcutName;
                mergedState.session = {}; // Never import a stale session lock from a backup.
            } else if (ShortcutSaveKey::IsShortcut(appId)) {
                if (mergedState.shortcutKey.empty() && !prep.backupState.shortcutKey.empty())
                    mergedState.shortcutKey = prep.backupState.shortcutKey;
                if (mergedState.shortcutName.empty() && !prep.backupState.shortcutName.empty())
                    mergedState.shortcutName = prep.backupState.shortcutName;
            }

            // If cloud didn't have existing local-only files (e.g. fresh provider with
            // pre-existing newer local saves), preserve them in mergedState AND upload
            // their CAS blobs so PublishCloudState verifies cleanly and SyncFromCloud
            // never drops them.
            std::vector<std::string> preservedLocalUploads;
            if (!cloudExists || localCN > cloudState.cn) {
                for (const auto& [localName, lsnap] : localMap) {
                    if (importedNames.count(localName) > 0) continue;
                    if (mergedState.files.count(localName) > 0) continue;
                    if (lsnap.sha.size() != 20) continue;
                    if (ShortcutSaveKey::IsShortcut(appId) &&
                        !ShortcutSaveKey::Contains(accountId, appId, localName)) {
                        continue;
                    }
                    CloudStorage::FileEntry lfe;
                    lfe.sha = lsnap.sha;
                    lfe.timestamp = lsnap.timestamp;
                    lfe.size = lsnap.size;
                    lfe.persistState = 0;
                    mergedState.files[localName] = std::move(lfe);
                    preservedLocalUploads.push_back(localName);
                }
            }

            for (const auto* bf : toImport) {
                CloudStorage::FileEntry mergedEntry = bf->entry;
                mergedEntry.persistState = 0;
                if (cloudExists && !prep.backupState.machines.empty()) {
                    mergedEntry.machineIndex = RemapMachineIndex(
                        prep.backupState.machines, bf->entry.machineIndex, mergedState.machines);
                }
                mergedState.files[bf->filename] = std::move(mergedEntry);
            }
            mergedState.cn = std::max(cloudState.cn, localCN) + 1;

            // Upload newly imported blobs in bounded memory batches via CloudStorage::UploadCasBlobs.
            bool uploadOk = true;
            std::vector<CloudStorage::CasBlobUpload> batch;
            size_t batchBytes = 0;
            uint64_t appImportedBytes = 0;

            auto flushBatch = [&](const std::string& lastFile) -> bool {
                if (batch.empty()) return true;
                emitProgress("importing", accountId, appId, lastFile, filesProcessed, appsDone);
                bool ok = CloudStorage::UploadCasBlobs(accountId, appId, std::move(batch));
                batch.clear();
                batchBytes = 0;
                return ok;
            };

            for (const auto* bf : toImport) {
                std::vector<uint8_t> bytes;
                std::string extractErr;
                uint64_t scratchExtracted = 0;
                if (!ExtractZipEntry(guard.zip, bf->zipIndex, kMaxSingleBlobBytes,
                                     scratchExtracted, bytes, extractErr)) {
                    recordError("corrupt_zip_entry", accountId, appId, bf->filename,
                                "Failed to re-read validated blob " + bf->filename + ": " + extractErr);
                    uploadOk = false;
                    break;
                }
                appImportedBytes += bytes.size();
                batchBytes += bytes.size();
                batch.push_back(CloudStorage::CasBlobUpload{bf->filename, bf->entry.sha, std::move(bytes)});
                if (batch.size() >= kUploadBatchMaxFiles || batchBytes >= kUploadBatchMaxBytes) {
                    if (!flushBatch(bf->filename)) {
                        recordError("upload_failed", accountId, appId, bf->filename,
                                    "Failed to upload save blobs for app " + std::to_string(appId));
                        uploadOk = false;
                        break;
                    }
                }
            }
            if (uploadOk && !flushBatch(toImport.back()->filename)) {
                recordError("upload_failed", accountId, appId, toImport.back()->filename,
                            "Failed to upload save blobs for app " + std::to_string(appId));
                uploadOk = false;
            }

            // Also upload any preserved local-only blobs we added to mergedState.
            if (uploadOk && !preservedLocalUploads.empty()) {
                for (const auto& localName : preservedLocalUploads) {
                    auto bytes = LocalStorage::ReadFile(accountId, appId, localName);
                    auto sha = ComputeSha1Safe(bytes);
                    batchBytes += bytes.size();
                    batch.push_back(CloudStorage::CasBlobUpload{localName, std::move(sha), std::move(bytes)});
                    if (batch.size() >= kUploadBatchMaxFiles || batchBytes >= kUploadBatchMaxBytes) {
                        if (!flushBatch(localName)) {
                            recordError("upload_failed", accountId, appId, localName,
                                        "Failed to upload preserved local blob for app " + std::to_string(appId));
                            uploadOk = false;
                            break;
                        }
                    }
                }
                if (uploadOk && !flushBatch(preservedLocalUploads.back())) {
                    recordError("upload_failed", accountId, appId, preservedLocalUploads.back(),
                                "Failed to upload preserved local blob for app " + std::to_string(appId));
                    uploadOk = false;
                }
            }

            if (!uploadOk) {
                appReport.status = "failed";
                result.appsFailed++;
                result.filesFailed += static_cast<int64_t>(toImport.size());
                result.apps.push_back(std::move(appReport));
                appsDone++;
                if (isAuthFailed && isAuthFailed()) {
                    LOG("[BackupImport] Aborting import: provider '%s' authentication failed during upload for app %u",
                        providerName.c_str(), appId);
                    recordError("not_authenticated", accountId, appId, {},
                                "Authentication failed with " + providerName +
                                "; reconnect your account in Lumen and try again");
                    break;
                }
                continue;
            }

            emitProgress("publishing", accountId, appId, CloudStorage::kStateFilename, filesProcessed, appsDone);
            if (!CloudStorage::PublishCloudState(accountId, appId, mergedState, /*lockOnly=*/false)) {
                if (isAuthFailed && isAuthFailed()) {
                    LOG("[BackupImport] Aborting import: provider '%s' authentication failed during publish for app %u",
                        providerName.c_str(), appId);
                    recordError("not_authenticated", accountId, appId, CloudStorage::kStateFilename,
                                "Authentication failed with " + providerName +
                                "; reconnect your account in Lumen and try again");
                    appReport.status = "failed";
                    result.appsFailed++;
                    result.filesFailed += static_cast<int64_t>(toImport.size());
                    result.apps.push_back(std::move(appReport));
                    appsDone++;
                    break;
                }
                recordError("publish_failed", accountId, appId, CloudStorage::kStateFilename,
                            "Failed to publish cloud metadata (state.cloudredirect) for app " +
                            std::to_string(appId));
                appReport.status = "failed";
                result.appsFailed++;
                result.filesFailed += static_cast<int64_t>(toImport.size());
                result.apps.push_back(std::move(appReport));
                appsDone++;
                continue;
            }

            // Persist imported blobs into local cache now that cloud publish succeeded.
            LocalStorage::InitApp(accountId, appId);
            LocalMetadataStore::InitApp(accountId, appId);
            bool localWriteOk = true;
            for (const auto* bf : toImport) {
                std::vector<uint8_t> bytes;
                std::string extractErr;
                uint64_t scratchExtracted = 0;
                if (!ExtractZipEntry(guard.zip, bf->zipIndex, kMaxSingleBlobBytes,
                                     scratchExtracted, bytes, extractErr)) {
                    localWriteOk = false;
                    continue;
                }
                const uint8_t dummy = 0;
                const uint8_t* ptr = bytes.empty() ? &dummy : bytes.data();
                if (!LocalStorage::WriteFileNoIncrement(accountId, appId, bf->filename, ptr, bytes.size())) {
                    localWriteOk = false;
                    continue;
                }
                if (bf->entry.timestamp > 0) {
                    LocalStorage::SetFileTimestamp(accountId, appId, bf->filename, bf->entry.timestamp);
                }
            }

            // Save local manifest mirror and advance localCN only if every active file
            // in mergedState is cached locally (so cloud-only files still sync on launch).
            CloudStorage::Manifest mergedManifest;
            bool allPresentLocally = localWriteOk;
            for (const auto& [name, fe] : mergedState.files) {
                if (fe.persistState != 0) continue;
                CloudStorage::ManifestEntry me;
                me.sha = fe.sha;
                me.timestamp = fe.timestamp;
                me.size = fe.size;
                mergedManifest[name] = std::move(me);
                if (allPresentLocally && !CloudStorage::HasLocalBlob(accountId, appId, name)) {
                    allPresentLocally = false;
                }
            }
            CloudStorage::SaveManifestLocal(accountId, appId, mergedManifest);
            if (allPresentLocally) {
                LocalStorage::SetChangeNumber(accountId, appId, mergedState.cn);
            }

            // Merge AutoCloud / shortcut root_token & file_tokens if present in backup.
            if (!prep.backupRootTokens.empty()) {
                auto mergedRoots = CloudStorage::LoadRootTokens(accountId, appId);
                size_t before = mergedRoots.size();
                mergedRoots.insert(prep.backupRootTokens.begin(), prep.backupRootTokens.end());
                if (mergedRoots.size() > before) {
                    CloudStorage::SaveRootTokens(accountId, appId, mergedRoots);
                }
            }
            if (!prep.backupFileTokens.empty()) {
                auto mergedTokens = CloudStorage::LoadFileTokens(accountId, appId);
                bool tokensChanged = false;
                for (const auto& [fname, tok] : prep.backupFileTokens) {
                    if (importedNames.count(fname) > 0 || mergedTokens.find(fname) == mergedTokens.end()) {
                        if (mergedTokens[fname] != tok) {
                            mergedTokens[fname] = tok;
                            tokensChanged = true;
                        }
                    }
                }
                if (tokensChanged) {
                    CloudStorage::SaveFileTokens(accountId, appId, mergedTokens);
                }
            }
            CloudWorkQueue::DrainQueueForApp(accountId, appId);

            importedAccounts.insert(accountId);
            appReport.imported = static_cast<int64_t>(toImport.size());
            appReport.published = true;
            appReport.cn = mergedState.cn;
            appReport.status = (appReport.conflicts > 0) ? "conflict" : "imported";
            result.appsImported++;
            result.filesImported += static_cast<int64_t>(toImport.size());
            result.bytesImported += appImportedBytes;
        } else {
            // Local-only mode: write blobs + manifest + CN + tokens directly to LocalStorage.
            LocalStorage::InitApp(accountId, appId);
            LocalMetadataStore::InitApp(accountId, appId);
            bool localWriteOk = true;
            uint64_t appImportedBytes = 0;

            for (const auto* bf : toImport) {
                emitProgress("importing", accountId, appId, bf->filename, filesProcessed, appsDone);
                std::vector<uint8_t> bytes;
                std::string extractErr;
                uint64_t scratchExtracted = 0;
                if (!ExtractZipEntry(guard.zip, bf->zipIndex, kMaxSingleBlobBytes,
                                     scratchExtracted, bytes, extractErr)) {
                    recordError("corrupt_zip_entry", accountId, appId, bf->filename,
                                "Failed to extract blob " + bf->filename + ": " + extractErr);
                    localWriteOk = false;
                    break;
                }
                const uint8_t dummy = 0;
                const uint8_t* ptr = bytes.empty() ? &dummy : bytes.data();
                if (!LocalStorage::WriteFileNoIncrement(accountId, appId, bf->filename, ptr, bytes.size())) {
                    recordError("local_write_failed", accountId, appId, bf->filename,
                                "Failed to write local save file " + bf->filename);
                    localWriteOk = false;
                    break;
                }
                if (bf->entry.timestamp > 0) {
                    LocalStorage::SetFileTimestamp(accountId, appId, bf->filename, bf->entry.timestamp);
                }
                appImportedBytes += bytes.size();
            }

            if (!localWriteOk) {
                appReport.status = "failed";
                result.appsFailed++;
                result.filesFailed += static_cast<int64_t>(toImport.size());
                result.apps.push_back(std::move(appReport));
                appsDone++;
                continue;
            }

            emitProgress("publishing", accountId, appId, CloudIntercept::kManifestFilename, filesProcessed, appsDone);
            CloudStorage::Manifest mergedManifest = localManifest;
            for (const auto& [localName, lsnap] : localMap) {
                if (mergedManifest.find(localName) == mergedManifest.end()) {
                    CloudStorage::ManifestEntry me;
                    me.sha = lsnap.sha;
                    me.timestamp = lsnap.timestamp;
                    me.size = lsnap.size;
                    mergedManifest[localName] = std::move(me);
                }
            }
            for (const auto* bf : toImport) {
                CloudStorage::ManifestEntry me;
                me.sha = bf->entry.sha;
                me.timestamp = bf->entry.timestamp;
                me.size = bf->entry.size;
                mergedManifest[bf->filename] = std::move(me);
            }
            const uint64_t newCN = localCN + 1;
            LocalStorage::SetChangeNumber(accountId, appId, newCN);
            CloudStorage::SaveManifestLocal(accountId, appId, mergedManifest);

            if (!prep.backupRootTokens.empty()) {
                auto mergedRoots = LocalMetadataStore::LoadRootTokens(accountId, appId);
                size_t before = mergedRoots.size();
                mergedRoots.insert(prep.backupRootTokens.begin(), prep.backupRootTokens.end());
                if (mergedRoots.size() > before) {
                    LocalMetadataStore::SaveRootTokens(accountId, appId, mergedRoots);
                }
            }
            if (!prep.backupFileTokens.empty()) {
                auto mergedTokens = LocalMetadataStore::LoadFileTokens(accountId, appId);
                bool tokensChanged = false;
                for (const auto& [fname, tok] : prep.backupFileTokens) {
                    if (importedNames.count(fname) > 0 || mergedTokens.find(fname) == mergedTokens.end()) {
                        if (mergedTokens[fname] != tok) {
                            mergedTokens[fname] = tok;
                            tokensChanged = true;
                        }
                    }
                }
                if (tokensChanged) {
                    LocalMetadataStore::SaveFileTokens(accountId, appId, mergedTokens);
                }
            }

            appReport.imported = static_cast<int64_t>(toImport.size());
            appReport.published = true;
            appReport.cn = newCN;
            appReport.status = (appReport.conflicts > 0) ? "conflict" : "imported";
            result.appsImported++;
            result.filesImported += static_cast<int64_t>(toImport.size());
            result.bytesImported += appImportedBytes;
        }

        result.apps.push_back(std::move(appReport));
        appsDone++;
        emitProgress("importing", accountId, appId, {}, filesProcessed, appsDone);
    }

    if (cloudActive && ToLowerAscii(providerName) == "gdrive") {
        for (uint32_t acct : importedAccounts) {
            InvalidateGoogleDriveAppListCache(acct);
        }
    }

    return finish();
}

} // namespace BackupImport
