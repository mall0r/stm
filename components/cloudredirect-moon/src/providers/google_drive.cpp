#include "google_drive_provider.h"
#include "app_state.h"
#include "cloud_metadata_paths.h"
#include "shortcut_save_key.h"
#include "file_util.h"
#include "http_util.h"
#include "json.h"
#include "log.h"
#include "sha256_hmac.h"

#include <charconv>
#include <cstdlib>
#include <thread>
#include <chrono>
#include <random>
#include <unordered_set>
#include <fstream>
#include <atomic>
#include <mutex>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#else
#include <unistd.h>
#endif

using HttpUtil::UrlEncode;
using HttpUtil::Iso8601ToUnix;
using HttpUtil::UnixToIso8601;
using HttpUtil::HttpResp;

namespace {

Json::Value ReadInstalledOAuthProfile() {
#ifdef __linux__
    const char* home = std::getenv("HOME");
    if (!home || home[0] != '/') return {};
    // Installed by STM beside its CloudRedirect library and CLI. Not the
    // per-account token store or the user's optional provider configuration.
    const auto path = std::string(home) + "/.local/share/CloudRedirect/gdrive-desktop-oauth.json";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return {};
    std::ifstream in(path, std::ios::binary);
    constexpr size_t maxBytes = 4096;
    std::string bytes(maxBytes + 1, '\0');
    in.read(bytes.data(), bytes.size());
    if (in.bad() || in.gcount() <= 0 || static_cast<size_t>(in.gcount()) > maxBytes) return {};
    bytes.resize(static_cast<size_t>(in.gcount()));

    Json::Value profile;
    // STM publishes the two fields as literal ASCII so Lumen and the native
    // provider interpret the same bytes, with no ambiguous escaped members.
    if (bytes.find('\\') != bytes.npos || !Json::ParseStrict(bytes, profile) ||
        profile.type != Json::Type::Object || profile.objVal.size() != 2) return {};
    return profile;
#else
    return {};
#endif
}

bool IsUrlSafeId(std::string_view value) {
    return !value.empty() && value.find_first_not_of(
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == value.npos;
}

bool IsPersonalOAuthComponent(std::string_view value) {
    return !value.empty() && value.find_first_of(" \t\r\n\v\f") == value.npos && value.find('\0') == value.npos;
}

} // namespace

GoogleDriveProvider::GoogleDriveProvider(const std::string& configJson) {
    Json::Value config = Json::Object();
    if (!configJson.empty() && (!Json::ParseStrict(configJson, config) || config.type != Json::Type::Object)) return;
    const auto absent = [&](const char* key) {
        return !config.has(key) || (config[key].type == Json::Type::String && config[key].str().empty());
    };
    if (!absent("gdrive_client_id") || !absent("gdrive_client_secret")) {
        const auto& id = config["gdrive_client_id"].str();
        const auto& secret = config["gdrive_client_secret"].str();
        if (!IsPersonalOAuthComponent(id) || !IsPersonalOAuthComponent(secret)) return;
        m_clientId = id;
        m_clientSecret = secret;
        m_oauthSource = OAuthSource::Personal;
        return;
    }

    m_oauthSource = OAuthSource::MissingInstalled;
    const auto profile = ReadInstalledOAuthProfile();
    const std::string_view id = profile["client_id"].str();
    const auto& secret = profile["client_secret"].str();
    constexpr std::string_view suffix = ".apps.googleusercontent.com";
    if (!id.ends_with(suffix) || !IsUrlSafeId(id.substr(0, id.size() - suffix.size())) ||
        !IsUrlSafeId(secret)) return;
    m_clientId = id;
    m_clientSecret = secret;
    m_oauthSource = OAuthSource::Installed;
}

bool GoogleDriveProvider::Init(const std::string& tokenPath) {
    if (m_oauthSource == OAuthSource::InvalidConfig) {
        LOG("[GDrive] Invalid OAuth configuration: provide both gdrive_client_id and gdrive_client_secret or neither");
        return false;
    }
    if (m_oauthSource == OAuthSource::MissingInstalled) {
        LOG("[GDrive] Missing or invalid gdrive-desktop-oauth.json -- install the STM OAuth profile or configure a personal client");
        return false;
    }
    LOG("[GDrive] OAuth client: %s", m_oauthSource == OAuthSource::Installed ? "STM release default" : "configured");
    return CloudProviderBase::Init(tokenPath);
}

std::string GoogleDriveProvider::BuildRefreshBody(const std::string& refreshToken) const {
    return "client_id=" + UrlEncode(m_clientId) +
        "&client_secret=" + UrlEncode(m_clientSecret) +
        "&refresh_token=" + UrlEncode(refreshToken) +
        "&grant_type=refresh_token";
}

bool GoogleDriveProvider::IsRateLimited(int status, const std::string& body) const {
    return status == 429 || (status == 403 && (body.find("rateLimitExceeded") != std::string::npos ||
                                              body.find("userRateLimitExceeded") != std::string::npos));
}

std::string GoogleDriveProvider::EscapeQuery(const std::string& s) const {
    std::string out;
    for (char c : s) {
        if (c == '\'') out += "\\'";
        else if (c == '\\') out += "\\\\";
        else if (c == '\"') out += "\\\"";
        else out += c;
    }
    return out;
}

std::string GoogleDriveProvider::BuildChildCacheKey(const std::string& parentId,
                                                     const std::string& name) const {
    if (parentId.empty() || name.empty()) return {};
    return parentId + "/" + name;
}

void GoogleDriveProvider::CacheFolderChild(const std::string& parentId,
                                            const std::string& name,
                                            const std::string& id) {
    auto key = BuildChildCacheKey(parentId, name);
    if (key.empty() || id.empty()) return;
    std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
    m_folders[key] = id;
}

void GoogleDriveProvider::CacheFileChild(const std::string& parentId,
                                          const std::string& name,
                                          const std::string& id) {
    auto key = BuildChildCacheKey(parentId, name);
    if (key.empty() || id.empty()) return;
    std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
    m_files[key] = id;
}

void GoogleDriveProvider::InvalidateFolderChild(const std::string& parentId,
                                                 const std::string& name) {
    auto key = BuildChildCacheKey(parentId, name);
    if (key.empty()) return;
    std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
    m_folders.erase(key);
}

void GoogleDriveProvider::InvalidateFileChild(const std::string& parentId,
                                               const std::string& name) {
    auto key = BuildChildCacheKey(parentId, name);
    if (key.empty()) return;
    std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
    m_files.erase(key);
}

void GoogleDriveProvider::InvalidateFilesInFolder(const std::string& folderId) {
    if (folderId.empty()) return;
    std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
    std::string prefix = folderId + "/";
    for (auto it = m_files.begin(); it != m_files.end(); ) {
        if (it->first.rfind(prefix, 0) == 0) {
            it = m_files.erase(it);
        } else {
            ++it;
        }
    }
}

std::string GoogleDriveProvider::GetCachedFileId(const std::string& name,
                                                  const std::string& folderId) {
    auto key = BuildChildCacheKey(folderId, name);
    if (key.empty()) return {};
    std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
    auto it = m_files.find(key);
    return it == m_files.end() ? std::string() : it->second;
}

void GoogleDriveProvider::InvalidateFolderById(const std::string& folderId) {
    std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
    for (auto it = m_folders.begin(); it != m_folders.end(); ) {
        if (it->second == folderId) {
            LOG("[GDrive] Cache invalidate: %s -> %s", it->first.c_str(), it->second.c_str());
            it = m_folders.erase(it);
        } else {
            ++it;
        }
    }

    std::string prefix = folderId + "/";
    for (auto it = m_folders.begin(); it != m_folders.end(); ) {
        if (it->first.rfind(prefix, 0) == 0) {
            it = m_folders.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = m_files.begin(); it != m_files.end(); ) {
        if (it->first.rfind(prefix, 0) == 0) {
            it = m_files.erase(it);
        } else {
            ++it;
        }
    }
}

GoogleDriveProvider::LookupStatus GoogleDriveProvider::FindDriveFolderStatus(
    const std::string& name, const std::string& parentId, std::string* outId,
    bool repairDuplicates) {
    std::string q = "name='" + EscapeQuery(name) + "'"
                    " and mimeType='application/vnd.google-apps.folder'"
                    " and trashed=false";
    if (parentId.empty()) q += " and 'root' in parents";
    else q += " and '" + EscapeQuery(parentId) + "' in parents";

    const char* fields = "nextPageToken,incompleteSearch,files(id,createdTime)";
    auto r = ApiGet("/drive/v3/files?q=" + UrlEncode(q) +
                    "&fields=" + fields + "&orderBy=createdTime&pageSize=10");
    if (repairDuplicates && r.status == 404 && !parentId.empty()) {
        InvalidateFolderById(parentId);
        return LookupStatus::Error;
    }
    Json::Value j;
    if (r.status != 200 || !Json::ParseStrict(r.body, j) || j["files"].type != Json::Type::Array ||
        j["incompleteSearch"].boolean() || !j["nextPageToken"].str().empty()) return LookupStatus::Error;
    auto& files = j["files"];
    if (files.size() == 0) {
        InvalidateFolderChild(parentId, name);
        return LookupStatus::Missing;
    }
    if (files.size() > 1) {
        LOG("[GDrive] FindDriveFolderStatus '%s' parent=%s: found %zu results (T%zu)",
            name.c_str(), parentId.c_str(), files.size(),
            std::hash<std::thread::id>{}(std::this_thread::get_id()) % 10000);
        for (size_t i = 0; i < files.size(); ++i) {
            LOG("[GDrive]   [%zu] id=%s created=%s", i,
                files[i]["id"].str().c_str(),
                files[i]["createdTime"].str().c_str());
        }
    }
    // Keep the oldest folder (first by createdTime ascending)
    std::string keepId = files[(size_t)0]["id"].str();
    if (keepId.empty()) return LookupStatus::Error;
    // Merge duplicate folders outside read-only listings. Never delete: move
    // children to the kept folder and rename the empty duplicate.
    for (size_t i = 1; repairDuplicates && i < files.size(); ++i) {
        std::string dupId = files[i]["id"].str();
        LOG("[GDrive] Merging duplicate folder '%s' (id=%s into %s)",
            name.c_str(), dupId.c_str(), keepId.c_str());
        MergeDuplicateFolder(keepId, dupId, name, parentId);
    }
    CacheFolderChild(parentId, name, keepId);
    if (outId) *outId = keepId;
    return LookupStatus::Exists;
}


GoogleDriveProvider::LookupStatus GoogleDriveProvider::LookupRootFolder(std::string* outId, bool repairDuplicates) {
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find("root");
        if (it != m_folders.end()) {
            if (outId) *outId = it->second;
            return LookupStatus::Exists;
        }
    }

    std::string id;
    auto status = FindDriveFolderStatus("CloudRedirect", "", &id, repairDuplicates);
    if (status == LookupStatus::Exists) {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_folders["root"] = id;
        if (outId) *outId = id;
    }
    return status;
}

GoogleDriveProvider::LookupStatus GoogleDriveProvider::LookupAccountFolder(uint32_t accountId,
                                                                            std::string* outId, bool recheckMissing) {
    static constexpr auto kNegativeCacheTTL = std::chrono::minutes(5);
    std::string key = "acct_" + std::to_string(accountId);
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find(key);
        if (it != m_folders.end()) {
            if (outId) *outId = it->second;
            return LookupStatus::Exists;
        }
        auto neg = m_missingFolders.find(key);
        if (neg != m_missingFolders.end()) {
            if (!recheckMissing && std::chrono::steady_clock::now() - neg->second < kNegativeCacheTTL)
                return LookupStatus::Missing;
            m_missingFolders.erase(neg);
        }
    }

    std::string rootId;
    // Shortcut state probes (including pre-retirement verification) must never
    // move or merge folders while resolving the provider tree.
    auto rootStatus = LookupRootFolder(&rootId, !recheckMissing);
    if (rootStatus != LookupStatus::Exists) return rootStatus;

    std::string id;
    auto status = FindDriveFolderStatus(std::to_string(accountId), rootId, &id, !recheckMissing);
    if (status == LookupStatus::Exists) {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_folders[key] = id;
        if (outId) *outId = id;
    } else if (status == LookupStatus::Missing) {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_missingFolders[key] = std::chrono::steady_clock::now();
    }
    return status;
}

GoogleDriveProvider::LookupStatus GoogleDriveProvider::LookupAppFolder(uint32_t accountId,
                                                                        uint32_t appId,
                                                                        std::string* outId) {
    static constexpr auto kNegativeCacheTTL = std::chrono::minutes(5);
    // A native shortcut must see a new remote folder on the very next base
    // check, even if a previous launch saw no account or game directory.
    const bool recheckMissing = ShortcutSaveKey::IsShortcut(appId);
    std::string key = "app_" + std::to_string(accountId) + "_" + std::to_string(appId);
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find(key);
        if (it != m_folders.end()) {
            if (outId) *outId = it->second;
            return LookupStatus::Exists;
        }
        auto neg = m_missingFolders.find(key);
        if (neg != m_missingFolders.end()) {
            if (!recheckMissing && std::chrono::steady_clock::now() - neg->second < kNegativeCacheTTL)
                return LookupStatus::Missing;
            m_missingFolders.erase(neg); // expired
        }
    }

    std::string accountFolder;
    auto accountStatus = LookupAccountFolder(accountId, &accountFolder, recheckMissing);
    if (accountStatus != LookupStatus::Exists) return accountStatus;

    std::string id;
    auto status = FindDriveFolderStatus(std::to_string(appId), accountFolder, &id, !recheckMissing);
    if (status == LookupStatus::Exists) {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_folders[key] = id;
        if (outId) *outId = id;
    } else if (status == LookupStatus::Missing) {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_missingFolders[key] = std::chrono::steady_clock::now();
    }
    return status;
}

std::string GoogleDriveProvider::CreateDriveFolder(const std::string& name,
                                                    const std::string& parentId) {
    auto meta = Json::Object();
    meta.objVal["name"] = Json::String(name);
    meta.objVal["mimeType"] = Json::String("application/vnd.google-apps.folder");
    if (!parentId.empty()) {
        auto arr = Json::Array();
        arr.arrVal.push_back(Json::String(parentId));
        meta.objVal["parents"] = std::move(arr);
    }
    LOG("[GDrive] CreateFolder '%s' under parent=%s (T%zu)",
        name.c_str(), parentId.empty() ? "root" : parentId.c_str(),
        std::hash<std::thread::id>{}(std::this_thread::get_id()) % 10000);
    auto r = ApiRequest("POST", "/drive/v3/files?fields=id", Json::Stringify(meta));
    if (r.status < 200 || r.status >= 300) {
        LOG("[GDrive] CreateFolder '%s' failed: HTTP %d", name.c_str(), r.status);
        return {};
    }
    auto id = Json::Parse(r.body)["id"].str();
    LOG("[GDrive] CreateFolder '%s' -> %s (HTTP %d)", name.c_str(), id.c_str(), r.status);
    return id;
}

std::string GoogleDriveProvider::GetRootFolder() {
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find("root");
        if (it != m_folders.end()) return it->second;
    }
    std::string id;
    const auto status = LookupRootFolder(&id);
    if (status == LookupStatus::Error) return {};
    if (status == LookupStatus::Exists) {
        if (!id.empty()) {
            std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
            m_folders["root"] = id;
        }
        return id;
    }
    // Serialize folder creation to prevent duplicate folders from concurrent workers
    std::lock_guard<std::recursive_mutex> createLock(m_folderCreateMtx);
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find("root");
        if (it != m_folders.end()) return it->second;
    }
    id = CreateDriveFolder("CloudRedirect", "");
    if (!id.empty()) {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_folders["root"] = id;
    }
    return id;
}

std::string GoogleDriveProvider::GetAccountFolder(uint32_t accountId) {
    std::string key = "acct_" + std::to_string(accountId);
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find(key);
        if (it != m_folders.end()) return it->second;
    }
    std::string id;
    const auto status = LookupAccountFolder(accountId, &id);
    if (status == LookupStatus::Error) return {};
    if (status == LookupStatus::Exists) {
        if (!id.empty()) {
            std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
            m_folders[key] = id;
        }
        return id;
    }
    // Serialize folder creation to prevent duplicate folders from concurrent workers
    std::lock_guard<std::recursive_mutex> createLock(m_folderCreateMtx);
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find(key);
        if (it != m_folders.end()) return it->second;
    }
    auto root = GetRootFolder();
    if (root.empty()) return {};
    std::string name = std::to_string(accountId);
    id = CreateDriveFolder(name, root);
    if (!id.empty()) {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_folders[key] = id;
        m_missingFolders.erase(key);
    }
    return id;
}

std::string GoogleDriveProvider::GetAppFolder(uint32_t accountId, uint32_t appId, bool* created) {
    if (created) *created = false;
    std::string key = "app_" + std::to_string(accountId) + "_" + std::to_string(appId);
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find(key);
        if (it != m_folders.end()) return it->second;
    }
    // Serialize the cold lookup as well as creation: simultaneous native PUTs
    // must not all query a missing app folder before the first creates it.
    std::lock_guard<std::recursive_mutex> createLock(m_folderCreateMtx);
    std::string id;
    const auto status = LookupAppFolder(accountId, appId, &id);
    if (status == LookupStatus::Error) return {};
    if (status == LookupStatus::Exists) return id;

    auto acctFolder = GetAccountFolder(accountId);
    if (acctFolder.empty()) return {};
    id = CreateDriveFolder(std::to_string(appId), acctFolder);
    if (!id.empty()) {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_folders[key] = id;
        m_missingFolders.erase(key);
        if (created) *created = true;
    }
    return id;
}

GoogleDriveProvider::LookupStatus GoogleDriveProvider::ResolveSubfolders(
    const std::string& parentId, const std::string& relDir, std::string* outId, bool create,
    bool parentCreated, bool* outCreated) {

    std::string current = parentId;
    size_t start = 0;
    while (start < relDir.size()) {
        size_t slash = relDir.find('/', start);
        std::string seg = (slash != std::string::npos) ?
            relDir.substr(start, slash - start) : relDir.substr(start);
        start = (slash != std::string::npos) ? slash + 1 : relDir.size();
        if (!seg.empty()) {
            const auto cacheKey = BuildChildCacheKey(current, seg);
            const auto useCachedFolder = [&] {
                std::lock_guard lock(m_folderMtx);
                const auto it = m_folders.find(cacheKey);
                if (it == m_folders.end()) return false;
                current = it->second;
                parentCreated = false;
                return true;
            };
            if (useCachedFolder()) continue;

            // Hold just one parent/name lock across the lookup and creation. Release it
            // before descending so siblings can progress even when a shared prefix was cold.
            std::unique_lock<std::mutex> createLock;
            if (create) {
                const auto stripe = std::hash<std::string>{}(cacheKey) % m_subfolderCreateLocks.size();
                createLock = std::unique_lock(m_subfolderCreateLocks[stripe]);
                if (useCachedFolder()) continue; // another PUT resolved this child while we waited
            }
            std::string id;
            // Only the fresh ID returned in this operation allows skipping a
            // lookup. A cached folder, or an uncertain response, never does.
            const auto lookup = parentCreated ? LookupStatus::Missing : FindDriveFolderStatus(seg, current, &id);
            if (lookup == LookupStatus::Error) return LookupStatus::Error;
            parentCreated = lookup == LookupStatus::Missing && outCreated;
            if (lookup == LookupStatus::Missing) {
                if (!create) return LookupStatus::Missing;
                id = CreateDriveFolder(seg, current);
            }
            if (id.empty()) return LookupStatus::Error;

            {
                std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
                m_folders[cacheKey] = id;
                current = id;
            }
        }
    }
    if (outId) *outId = current;
    if (outCreated) *outCreated = parentCreated;
    return LookupStatus::Exists;
}

struct GoogleDriveProvider::BlobRetirement {
    std::unordered_set<std::string> ids, folders, keep;
    std::vector<std::pair<std::string, std::string>> edges; // live parent -> candidate, parents first
};

bool GoogleDriveProvider::ListChildren(const std::vector<std::string>& parents, bool foldersOnly,
                                       std::vector<DriveFileInfo>& result, BlobRetirement* retirement,
                                       const std::string& exactName) {
    if (parents.empty()) return false;
    const bool rootLookup = retirement && parents.size() == 1 && parents.front() == "root" && exactName == "CloudRedirect";
    std::string q;
    for (const auto& parent : parents) {
        if (!q.empty()) q += " or ";
        q += "'" + EscapeQuery(parent) + "' in parents";
    }
    q = "(" + q + ") and trashed=false";
    if (foldersOnly) q += " and mimeType='application/vnd.google-apps.folder'";
    if (!exactName.empty()) q += " and name='" + EscapeQuery(exactName) + "'";
    const char* fields = foldersOnly ? "nextPageToken,incompleteSearch,files(id,name,mimeType)"
                                     : "nextPageToken,incompleteSearch,files(id,name,mimeType,modifiedTime,size,parents)";
    if (retirement) fields = "nextPageToken,incompleteSearch,files(id,name,mimeType,size,parents,trashed)";
    std::string baseUrl = "/drive/v3/files?q=" + UrlEncode(q) + "&fields=" + fields + "&pageSize=1000";
    std::unordered_set<std::string> pages;
    std::string pageToken;
    do {
        std::string url = baseUrl;
        if (!pageToken.empty())
            url += "&pageToken=" + UrlEncode(pageToken);
        auto r = ApiGet(url);
        if (r.status == 404 && parents.size() == 1) InvalidateFolderById(parents.front());
        const auto reject = [&](const char* reason) {
            if (retirement) LOG("[GDrive] Shortcut cleanup: %s refused (HTTP %d): %s",
                                rootLookup ? "root lookup" : exactName.empty() ? "blob listing" : "folder lookup",
                                r.status, reason);
            return false;
        };
        Json::Value j;
        if (r.status != 200) return reject("request failed");
        if (!Json::ParseStrict(r.body, j) || j["files"].type != Json::Type::Array ||
            (j.has("incompleteSearch") && (j["incompleteSearch"].type != Json::Type::Bool || j["incompleteSearch"].boolean())) ||
            (j.has("nextPageToken") && j["nextPageToken"].type != Json::Type::String)) return reject("invalid or incomplete page");
        const auto& files = j["files"];
        for (const auto& file : files.arrVal) {
            DriveFileInfo df;
            df.id = file["id"].str();
            df.name = file["name"].str();
            const auto& mime = file["mimeType"].str();
            if (df.id.empty() || df.name.empty() || mime.empty()) return reject("missing metadata");
            if (retirement) {
                if (!IsUrlSafeId(df.id) || !retirement->ids.insert(df.id).second ||
                    (!exactName.empty() && df.name != exactName) || mime == "application/vnd.google-apps.shortcut" ||
                    file.has("shortcutDetails")) return reject("invalid, repeated or unexpected item");
                if (file.has("trashed") && (file["trashed"].type != Json::Type::Bool || file["trashed"].boolean()))
                    return reject("invalid trash state");
            }
            if (parents.size() == 1 && !retirement) df.parent = parents.front();
            else {
                const auto& ids = file["parents"];
                if (ids.type != Json::Type::Array || ids.size() != 1) return reject("missing or ambiguous parent");
                df.parent = ids[size_t{0}].str();
                if (rootLookup) {
                    // The root-scoped query establishes membership. Drive returns the
                    // real root ID in parents; reserve it against cycles below this point.
                    if (!IsUrlSafeId(df.parent) || !retirement->ids.insert(df.parent).second)
                        return reject("invalid or repeated root ID");
                } else if (std::find(parents.begin(), parents.end(), df.parent) == parents.end()) {
                    return reject("unexpected parent");
                }
            }
            if (!retirement) df.modifiedTime = Iso8601ToUnix(file["modifiedTime"].str());
            const auto& sizeStr = file["size"].str();
            if (retirement && file.has("size") && (sizeStr.empty() || sizeStr.front() == '-')) return reject("invalid size");
            if (!sizeStr.empty()) {
                const auto end = sizeStr.data() + sizeStr.size();
                const auto [ptr, ec] = std::from_chars(sizeStr.data(), end, df.size);
                if (ec != std::errc{} || ptr != end || df.size < 0) return reject("invalid size");
            } else if (!foldersOnly) {
                df.size = -1;
            }
            df.isFolder = mime == "application/vnd.google-apps.folder";
            df.isBlob = mime == "application/octet-stream";
            result.push_back(std::move(df));
        }

        pageToken = j["nextPageToken"].str();
        if (!pageToken.empty() && !pages.insert(pageToken).second) return reject("repeated page token");
    } while (!pageToken.empty());
    return true;
}

std::vector<GoogleDriveProvider::DriveFileInfo>
GoogleDriveProvider::ListFolder(const std::string& folderId, bool* ok, bool foldersOnly) {
    std::vector<DriveFileInfo> result;
    if (ok) *ok = false;
    if (!ListChildren({folderId}, foldersOnly, result)) return {};
    if (foldersOnly) {
        if (ok) *ok = true;
        return result;
    }

    std::unordered_map<std::string, size_t> fileCounts;
    fileCounts.reserve(result.size());
    for (const auto& item : result) {
        if (item.isFolder) continue;
        ++fileCounts[item.name];
    }
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        InvalidateFilesInFolder(folderId);
        for (const auto& item : result) {
            if (item.isFolder) continue;
            if (fileCounts[item.name] != 1) continue;
            auto key = BuildChildCacheKey(folderId, item.name);
            if (!key.empty()) m_files[key] = item.id;
        }
    }

    if (ok) *ok = true;
    return result;
}

static constexpr int MAX_RECURSION_DEPTH = 32;

static void AddShortcutBlobPath(std::unordered_set<std::string>& wanted, std::string_view relative) {
    wanted.emplace(relative);
    for (auto slash = relative.find('/'); slash != relative.npos; slash = relative.find('/', slash + 1))
        wanted.emplace(relative.substr(0, slash + 1));
}

// A shortcut commit must verify every filename/SHA pair before Steam's RPC
// deadline. Batch parent queries instead of issuing a serial GET per folder.
// Cached IDs are prefetch hints only: rebuild paths from live parent links,
// starting at the freshly resolved blobs folder, ignoring detached subtrees.
bool GoogleDriveProvider::ListShortcutBlobs(const std::string& root, std::vector<RemoteFile>& out,
                                             const std::unordered_set<std::string>* wanted, BlobRetirement* retirement) {
    struct CachedChild { std::string id, name; };
    std::unordered_map<std::string, std::vector<CachedChild>> hints;
    {
        std::lock_guard lock(m_folderMtx);
        for (const auto& [key, id] : m_folders) {
            const auto slash = key.find('/');
            if (slash != key.npos) hints[key.substr(0, slash)].push_back({id, key.substr(slash + 1)});
        }
    }
    struct Folder { std::string id, path; int depth; };
    std::vector<Folder> queue{{root, {}, 0}};
    std::unordered_set<std::string> visited{root};
    std::unordered_map<std::string, std::vector<DriveFileInfo>> listed;
    constexpr size_t maxParents = 32;
    for (size_t i = 0; i < queue.size(); ++i) {
        const auto folder = queue[i];
        if (folder.depth >= MAX_RECURSION_DEPTH) return false;
        if (!listed.contains(folder.id)) {
            std::vector<Folder> batch;
            batch.reserve(maxParents);
            const auto add = [&](const Folder& f) {
                if (batch.size() < maxParents && f.depth < MAX_RECURSION_DEPTH &&
                    listed.try_emplace(f.id).second) batch.push_back(f);
            };
            for (size_t k = i; k < queue.size() && batch.size() < maxParents; ++k) add(queue[k]);
            for (size_t k = 0; k < batch.size() && batch.size() < maxParents; ++k) {
                const auto known = hints.find(batch[k].id);
                if (known == hints.end()) continue;
                for (const auto& child : known->second) {
                    if (batch.size() == maxParents) break;
                    auto path = batch[k].path + child.name + '/';
                    if (!wanted || wanted->contains(path)) add({child.id, std::move(path), batch[k].depth + 1});
                }
            }
            std::vector<std::string> parents;
            parents.reserve(batch.size());
            for (auto& f : batch) parents.push_back(std::move(f.id));
            std::vector<DriveFileInfo> children;
            if (!ListChildren(parents, false, children, retirement)) return false;
            for (auto& child : children) listed.at(child.parent).push_back(std::move(child));
        }
        std::unordered_set<std::string> names;
        for (auto& item : listed.at(folder.id)) {
            if (item.name.find('/') != item.name.npos || !names.insert(item.name).second) return false;
            auto path = folder.path + item.name;
            // A file in place of a required directory (or vice versa) isn't absence.
            if (retirement && wanted->contains(item.isFolder ? path : path + '/')) return false;
            if (item.isFolder) path += '/';
            if (wanted && !wanted->contains(path)) {
                if (retirement) retirement->keep.insert(folder.id);
                continue;
            }
            if (retirement) retirement->edges.emplace_back(folder.id, item.id);
            if (item.isFolder) {
                if (!visited.insert(item.id).second) return false;
                if (!retirement) CacheFolderChild(folder.id, item.name, item.id);
                queue.push_back({item.id, std::move(path), folder.depth + 1});
            } else {
                if (item.size < 0 || (retirement && !item.isBlob)) return false;
                out.push_back({item.id, std::move(path), item.modifiedTime, item.size});
            }
        }
    }
    if (retirement) retirement->folders = std::move(visited);
    return true;
}

bool GoogleDriveProvider::RetireShortcutBlobs(uint32_t accountId, uint32_t appId,
                                              const std::vector<FileInfo>& obsolete,
                                              const std::function<bool()>& stillCurrent) {
    if (!accountId || appId == kNoAppId || !ShortcutSaveKey::IsShortcut(appId) || !stillCurrent) return false;
    if (obsolete.empty()) return true;
    const auto account = std::to_string(accountId), app = std::to_string(appId);
    const auto prefix = account + '/' + app + "/blobs/";
    std::unordered_set<std::string> wanted;
    std::unordered_map<std::string, uint64_t> sizes;
    for (const auto& file : obsolete) {
        if (!ShortcutSaveKey::IsBlobPath(accountId, appId, file.path)) return false;
        const auto relative = std::string_view(file.path).substr(prefix.size());
        if (!sizes.emplace(relative, file.size).second) return false;
        AddShortcutBlobPath(wanted, relative);
    }

    // With drive.file, files.get(root) can return 404 even though files.list
    // permits 'root' in parents. Never repair or hide same-name items here.
    std::string parent = "root";
    BlobRetirement plan;
    plan.ids.insert(parent);
    const auto descend = [&](const std::string& name, const std::string& cacheKey) {
        std::vector<DriveFileInfo> matches;
        if (!parent.empty() && !ListChildren({parent}, false, matches, &plan, name)) return false;
        if (matches.size() > 1 || (!matches.empty() && !matches.front().isFolder)) {
            LOG("[GDrive] Shortcut cleanup: ambiguous path or non-folder ancestor");
            return false;
        }
        parent = matches.empty() ? std::string{} : std::move(matches.front().id);
        // A reentrant ReadAppState must see the same app we just resolved.
        std::lock_guard lock(m_folderMtx);
        m_missingFolders.erase(cacheKey);
        if (parent.empty()) m_folders.erase(cacheKey);
        else m_folders[cacheKey] = parent;
        return true;
    };
    if (!descend("CloudRedirect", "root") || !descend(account, "acct_" + account) ||
        !descend(app, "app_" + account + '_' + app) || !descend("blobs", BuildChildCacheKey(parent, "blobs")))
        return false;
    if (parent.empty()) return true;

    std::vector<RemoteFile> files;
    if (!ListShortcutBlobs(parent, files, &wanted, &plan)) {
        LOG("[GDrive] Shortcut cleanup: incomplete or ambiguous blob tree");
        return false;
    }
    for (const auto& file : files) {
        if (static_cast<uint64_t>(file.size) != sizes.at(file.relativePath)) {
            LOG("[GDrive] Shortcut cleanup: historical blob size mismatch");
            return false;
        }
    }

    // Any unrequested child protects its entire ancestry. Trash only the
    // highest fully verified subtree, including empty remnants of a retry.
    plan.keep.insert(parent); // blobs itself is never a candidate
    for (auto it = plan.edges.rbegin(); it != plan.edges.rend(); ++it)
        if (plan.keep.contains(it->second)) plan.keep.insert(it->first);

    const auto trash = [&](const std::string& id) {
        // ApiRequest retries timeouts without reauthorizing. An ambiguous
        // PATCH needs a new live walk, not a replay against a possibly moved ID.
        const auto token = GetAccessToken();
        if (token.empty() || !stillCurrent() || !StartApiCall()) {
            LOG("[GDrive] Shortcut cleanup: trash not authorized or request budget exhausted");
            return false;
        }
        const auto r = Request("PATCH", ApiHost(), "/drive/v3/files/" + id + "?fields=id,trashed",
                               R"({"trashed":true})", {"Authorization: Bearer " + token, "Content-Type: application/json"});
        Json::Value updated;
        if (NoteRateLimit("PATCH", 1, r) || r.status != 200 || !Json::ParseStrict(r.body, updated) ||
            updated["id"].str() != id || !updated["trashed"].boolean()) {
            LOG("[GDrive] Shortcut cleanup: trash not confirmed (HTTP %d)", r.status);
            return false;
        }
        return true;
    };
    bool ok = true;
    size_t trashed = 0;
    for (const auto& [folder, id] : plan.edges) {
        if (!plan.keep.contains(folder) || plan.keep.contains(id)) continue;
        if (!trash(id)) { ok = false; break; }
        ++trashed;
    }
    LOG("[GDrive] Shortcut cleanup: %zu obsolete blobs found, %zu files or subtrees moved to trash",
        files.size(), trashed);

    // Drop stale children even on absence or partial failure, in one pass.
    const auto stale = [&](const auto& entry) {
        const auto slash = entry.first.find('/');
        return slash != entry.first.npos && plan.folders.contains(entry.first.substr(0, slash));
    };
    std::lock_guard lock(m_folderMtx);
    std::erase_if(m_folders, stale);
    std::erase_if(m_files, stale);
    return ok;
}

bool GoogleDriveProvider::ListRecursive(const std::string& folderId, const std::string& prefix,
                                          std::vector<RemoteFile>& out,
                                          bool* outComplete, int depth) {
    if (depth >= MAX_RECURSION_DEPTH) {
        LOG("[GDrive] ListRecursive: max depth %d reached at %s, stopping",
            MAX_RECURSION_DEPTH, prefix.c_str());
        // Cap reached: not an error, but mark incomplete so destructive
        // prunes are suppressed.
        if (outComplete) *outComplete = false;
        return true;
    }
    bool ok = false;
    auto items = ListFolder(folderId, &ok);
    if (!ok) return false;
    for (auto& item : items) {
        std::string path = prefix.empty() ? item.name : prefix + "/" + item.name;
        if (item.isFolder) {
            if (!ListRecursive(item.id, path, out, outComplete, depth + 1)) return false;
        } else {
            out.push_back({item.id, path, item.modifiedTime, (std::max)(int64_t{0}, item.size)});
        }
    }
    return true;
}

std::optional<std::vector<uint8_t>>
GoogleDriveProvider::DownloadFileById(const std::string& fileId) {
    auto r = ApiGet("/drive/v3/files/" + fileId + "?alt=media");
    if (r.status != 200) {
        LOG("[GDrive] DownloadFileById: HTTP %d", r.status);
        return std::nullopt;
    }
    return std::vector<uint8_t>(r.body.begin(), r.body.end());
}

std::vector<ICloudProvider::SearchHit>
GoogleDriveProvider::SearchByName(const std::string& filename, bool* outSupported) {
    if (outSupported) *outSupported = true;
    std::vector<SearchHit> hits;

    // Per-folder-id name resolution with a tiny local cache (account/app
    // folders repeat across hits). Returns "" on failure.
    std::unordered_map<std::string, std::pair<std::string, std::string>> folderInfo; // id -> {name, parentId}
    auto getFolder = [&](const std::string& id) -> std::pair<std::string, std::string> {
        auto it = folderInfo.find(id);
        if (it != folderInfo.end()) return it->second;
        auto r = ApiGet("/drive/v3/files/" + id + "?fields=name,parents");
        std::pair<std::string, std::string> info;
        if (r.status == 200) {
            auto j = Json::Parse(r.body);
            info.first = j["name"].str();
            auto& parents = j["parents"];
            if (parents.size() > 0) info.second = parents[(size_t)0].str();
        }
        folderInfo[id] = info;
        return info;
    };

    // Global search for the exact filename.
    std::string q = "name='" + EscapeQuery(filename) + "'"
                    " and mimeType!='application/vnd.google-apps.folder'"
                    " and trashed=false";
    std::string baseUrl = "/drive/v3/files?q=" + UrlEncode(q) +
        "&fields=nextPageToken,files(id,name,parents)&pageSize=1000";
    std::string pageToken;

    do {
        std::string url = baseUrl;
        if (!pageToken.empty()) url += "&pageToken=" + UrlEncode(pageToken);

        auto r = ApiGet(url);
        if (r.status != 200) {
            LOG("[GDrive] SearchByName('%s'): HTTP %d", filename.c_str(), r.status);
            if (hits.empty() && outSupported) *outSupported = (r.status == 404);
            return hits;
        }

        auto j = Json::Parse(r.body);
        auto& files = j["files"];
        for (size_t i = 0; i < files.size(); ++i) {
            std::string fileId = files[i]["id"].str();
            auto& parents = files[i]["parents"];
            if (parents.size() == 0) continue;

            // parent = appId folder, grandparent = accountId folder.
            std::string appFolderId = parents[(size_t)0].str();
            auto appInfo = getFolder(appFolderId);          // {appId, accountFolderId}
            if (appInfo.first.empty() || appInfo.second.empty()) continue;
            auto acctInfo = getFolder(appInfo.second);      // {accountId, rootFolderId}
            if (acctInfo.first.empty()) continue;

            // Only accept numeric account/app folder names (our layout).
            bool ok = !appInfo.first.empty() && !acctInfo.first.empty();
            for (char c : appInfo.first)  if (c < '0' || c > '9') { ok = false; break; }
            for (char c : acctInfo.first) if (c < '0' || c > '9') { ok = false; break; }
            if (!ok) continue;

            auto content = DownloadFileById(fileId);
            if (!content || content->empty()) continue;

            SearchHit hit;
            hit.path = acctInfo.first + "/" + appInfo.first + "/" + filename;
            hit.content = std::move(*content);
            hits.push_back(std::move(hit));
        }

        pageToken = j["nextPageToken"].str();
    } while (!pageToken.empty());

    LOG("[GDrive] SearchByName('%s'): %zu match(es)", filename.c_str(), hits.size());
    return hits;
}

GoogleDriveProvider::LookupStatus GoogleDriveProvider::FindFileInFolderStatus(
    const std::string& name, const std::string& folderId, std::string* outId) {
    std::string q = "name='" + EscapeQuery(name) + "'"
                    " and '" + EscapeQuery(folderId) + "' in parents"
                    " and mimeType!='application/vnd.google-apps.folder'"
                    " and trashed=false";
    auto r = ApiGet("/drive/v3/files?q=" + UrlEncode(q) +
                    "&fields=nextPageToken,incompleteSearch,files(id,createdTime,size,modifiedTime)&orderBy=modifiedTime desc&pageSize=10");
    if (r.status == 404) InvalidateFolderById(folderId);
    Json::Value j;
    if (r.status != 200 || !Json::ParseStrict(r.body, j) || j["files"].type != Json::Type::Array ||
        j["incompleteSearch"].boolean() || !j["nextPageToken"].str().empty()) return LookupStatus::Error;
    auto& files = j["files"];
    if (files.size() == 0) {
        InvalidateFileChild(folderId, name);
        return LookupStatus::Missing;
    }
    // Keep the most recently modified file (newest data wins in cross-PC races)
    std::string keepId = files[(size_t)0]["id"].str();
    if (keepId.empty()) return LookupStatus::Error;
    if (files.size() > 1) {
        LOG("[GDrive] Duplicate file '%s' in folder %s (%zu copies); keeping newest id=%s, deleting rest",
            name.c_str(), folderId.c_str(), files.size(), keepId.c_str());
        for (size_t i = 1; i < files.size(); ++i) {
            std::string dupId = files[i]["id"].str();
            if (!DeleteById(dupId)) {
                LOG("[GDrive] WARNING: failed to delete duplicate file %s", dupId.c_str());
            }
        }
    }
    CacheFileChild(folderId, name, keepId);
    if (outId) *outId = keepId;
    return LookupStatus::Exists;
}

GoogleDriveProvider::DuplicateFileIdsResult GoogleDriveProvider::FindDuplicateFileIdsInFolder(
    const std::string& name, const std::string& folderId) {
    DuplicateFileIdsResult result;

    std::string q = "name='" + EscapeQuery(name) + "'"
                    " and '" + EscapeQuery(folderId) + "' in parents"
                    " and mimeType!='application/vnd.google-apps.folder'"
                    " and trashed=false";
    auto r = ApiGet("/drive/v3/files?q=" + UrlEncode(q) +
                    "&fields=files(id,modifiedTime)&orderBy=modifiedTime desc&pageSize=100");
    if (r.status == 404) {
        InvalidateFolderById(folderId);
        result.ok = true;
        return result;
    }
    if (r.status != 200) return result;

    auto j = Json::Parse(r.body);
    auto& files = j["files"];
    result.ids.reserve(files.size());
    for (size_t i = 0; i < files.size(); ++i) {
        result.ids.push_back(files[i]["id"].str());
    }
    result.ok = true;
    return result;
}

std::string GoogleDriveProvider::FindFileInFolder(const std::string& name,
                                                   const std::string& folderId) {
    std::string id;
    return FindFileInFolderStatus(name, folderId, &id) == LookupStatus::Exists ? id : std::string();
}

GoogleDriveProvider::UploadStatus GoogleDriveProvider::UploadOrUpdate(
    const std::string& name, const std::string& folderId,
    const uint8_t* data, size_t len, int64_t timestamp,
    const std::string& existingId) {
    // metadata JSON
    auto meta = Json::Object();
    meta.objVal["name"] = Json::String(name);
    if (timestamp > 0)
        meta.objVal["modifiedTime"] = Json::String(UnixToIso8601(timestamp));
    if (existingId.empty()) {
        auto arr = Json::Array();
        arr.arrVal.push_back(Json::String(folderId));
        meta.objVal["parents"] = std::move(arr);
    }
    std::string metaJson = Json::Stringify(meta);

    // Google Drive API limits simple/multipart upload to 5 MB.
    // Use resumable upload for larger files.
    static constexpr size_t kResumableThreshold = 5 * 1024 * 1024;
    if (len > kResumableThreshold) {
        auto status = ResumableUpload(name, folderId, data, len, metaJson, existingId);
        if (status != UploadStatus::Error) return status;
        // Resumable failed; don't fall through to multipart since it will
        // also fail for files over 5 MB.
        return UploadStatus::Error;
    }

    // multipart body with random boundary (files <= 5 MB)
    char randHex[33];
    {
        uint8_t randBytes[16];
#ifdef _WIN32
        BCryptGenRandom(NULL, randBytes, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
#else
        std::ifstream urandom("/dev/urandom", std::ios::binary);
        if (urandom) {
            urandom.read(reinterpret_cast<char*>(randBytes), 16);
        } else {
            auto seed = std::chrono::steady_clock::now().time_since_epoch().count();
            std::mt19937 rng(static_cast<unsigned>(seed ^ reinterpret_cast<uintptr_t>(&meta)));
            for (int i = 0; i < 16; i++)
                randBytes[i] = (uint8_t)(rng() & 0xFF);
        }
#endif
        for (int i = 0; i < 16; i++)
            snprintf(randHex + i * 2, 3, "%02x", randBytes[i]);
    }
    std::string boundary = std::string("cr_") + randHex;
    std::string body;
    body.reserve(metaJson.size() + len + 256);
    body += "--"; body += boundary; body += "\r\n";
    body += "Content-Type: application/json; charset=UTF-8\r\n\r\n";
    body += metaJson;
    body += "\r\n--"; body += boundary; body += "\r\n";
    body += "Content-Type: application/octet-stream\r\n\r\n";
    body.append((const char*)data, len);
    body += "\r\n--"; body += boundary; body += "--\r\n";

    std::string path;
    const char* method;
    if (existingId.empty()) {
        path = "/upload/drive/v3/files?uploadType=multipart&fields=id";
        method = "POST";
    } else {
        path = "/upload/drive/v3/files/" + existingId + "?uploadType=multipart&fields=id";
        method = "PATCH";
    }

    // Use the same quota cooldown and request deadline as metadata reads.
    auto r = ApiRequest(method, path, body, "multipart/related; boundary=" + boundary);

    if (r.status == 404 && !existingId.empty()) {
        InvalidateFileChild(folderId, name);
        return UploadStatus::MissingTarget;
    }
    if (r.status < 200 || r.status >= 300) {
        LOG("[GDrive] Upload '%s' failed: HTTP %d", name.c_str(), r.status);
        return UploadStatus::Error;
    }
    auto uploadedId = Json::Parse(r.body)["id"].str();
    if (!uploadedId.empty()) {
        CacheFileChild(folderId, name, uploadedId);
    } else if (!existingId.empty()) {
        CacheFileChild(folderId, name, existingId);
    }
    return UploadStatus::Success;
}

GoogleDriveProvider::UploadStatus GoogleDriveProvider::ResumableUpload(
    const std::string& name, const std::string& folderId,
    const uint8_t* data, size_t len, const std::string& metaJson,
    const std::string& existingId) {
    // Step 1: Initiate resumable upload session.
    // POST (create) or PATCH (update) with metadata → server returns session URI
    // in the Location header.
    auto token = GetAccessToken();
    if (token.empty()) return UploadStatus::Error;

    std::string initPath;
    const char* method;
    if (existingId.empty()) {
        initPath = "/upload/drive/v3/files?uploadType=resumable&fields=id";
        method = "POST";
    } else {
        initPath = "/upload/drive/v3/files/" + existingId + "?uploadType=resumable&fields=id";
        method = "PATCH";
    }

    std::vector<std::string> initHdrs = {
        "Authorization: Bearer " + token,
        "Content-Type: application/json; charset=UTF-8",
        "X-Upload-Content-Type: application/octet-stream",
        "X-Upload-Content-Length: " + std::to_string(len)
    };

    if (!StartApiCall()) return UploadStatus::Error;
    const auto initResp = Request(method, ApiHost(), initPath, metaJson, initHdrs);
    if (NoteRateLimit(method, 1, initResp)) return UploadStatus::Error;

    if (initResp.status == 404 && !existingId.empty()) {
        InvalidateFileChild(folderId, name);
        return UploadStatus::MissingTarget;
    }
    if (initResp.status < 200 || initResp.status >= 300) {
        LOG("[GDrive] Resumable init '%s' failed: HTTP %d", name.c_str(), initResp.status);
        return UploadStatus::Error;
    }

    std::string sessionUrl = initResp.location;
    if (sessionUrl.empty() || sessionUrl.find("https://") != 0) {
        LOG("[GDrive] Resumable init '%s': missing or invalid Location header", name.c_str());
        return UploadStatus::Error;
    }

    // Step 2: Upload data in a single PUT to the session URI.
    // Google streams data as it arrives, so the response comes quickly after
    // the final byte is received (no multipart parsing delay).
    std::string dataBody((const char*)data, len);
    std::vector<std::string> dataHdrs = {
        "Content-Length: " + std::to_string(len),
        "Content-Type: application/octet-stream"
    };

    HttpResp dataResp;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) {
            const auto delay = std::chrono::seconds(attempt * 2);
            if (ProviderDeadline::Limit(delay) < delay) return UploadStatus::Error;
            ProviderDeadline::SleepFor(delay);
        }
        if (!StartApiCall()) return UploadStatus::Error;
        dataResp = RequestUrl("PUT", sessionUrl, dataBody, dataHdrs);
        if (NoteRateLimit("PUT", attempt + 1, dataResp)) return UploadStatus::Error;
        if (dataResp.status != 0 && dataResp.status != 503) break;
        LOG("[GDrive] Resumable upload '%s' retry %d (HTTP %d)",
            name.c_str(), attempt + 1, dataResp.status);
    }

    if (dataResp.status == 404 && !existingId.empty()) {
        InvalidateFileChild(folderId, name);
        return UploadStatus::MissingTarget;
    }
    if (dataResp.status < 200 || dataResp.status >= 300) {
        LOG("[GDrive] Resumable upload '%s' failed: HTTP %d", name.c_str(), dataResp.status);
        return UploadStatus::Error;
    }

    auto uploadedId = Json::Parse(dataResp.body)["id"].str();
    if (!uploadedId.empty()) {
        CacheFileChild(folderId, name, uploadedId);
    } else if (!existingId.empty()) {
        CacheFileChild(folderId, name, existingId);
    }
    return UploadStatus::Success;
}

bool GoogleDriveProvider::MoveFileToFolder(const std::string& fileId,
                                            const std::string& oldParentId,
                                            const std::string& newParentId) {
    std::string path = "/drive/v3/files/" + fileId +
        "?addParents=" + UrlEncode(newParentId) +
        "&removeParents=" + UrlEncode(oldParentId) +
        "&fields=id";
    auto r = ApiRequest("PATCH", path, "", "application/json");
    return r.status >= 200 && r.status < 300;
}

bool GoogleDriveProvider::RenameDriveItem(const std::string& itemId, const std::string& newName) {
    auto obj = Json::Object();
    obj.objVal["name"] = Json::String(newName);
    std::string body = Json::Stringify(obj);
    auto r = ApiRequest("PATCH", "/drive/v3/files/" + itemId + "?fields=id",
                        body, "application/json");
    return r.status >= 200 && r.status < 300;
}

void GoogleDriveProvider::MergeDuplicateFolder(const std::string& keepId,
                                                const std::string& dupId,
                                                const std::string& folderName,
                                                const std::string& parentId) {
    // Move all children from the duplicate folder into the kept folder,
    // then rename the (now-empty) dup so it won't match future queries.
    // Never delete folders — a partial move must not lose files.
    bool listOk = false;
    auto children = ListFolder(dupId, &listOk);
    if (!listOk) {
        LOG("[GDrive] MergeDuplicateFolder: failed to list dup folder %s; skipping merge",
            dupId.c_str());
        return;
    }

    int moved = 0;
    for (const auto& child : children) {
        if (MoveFileToFolder(child.id, dupId, keepId)) {
            ++moved;
        } else {
            LOG("[GDrive] MergeDuplicateFolder: failed to move %s (%s) from %s to %s",
                child.name.c_str(), child.id.c_str(), dupId.c_str(), keepId.c_str());
        }
    }

    // Rename the empty dup to prevent future folder-name queries from matching it.
    char dateBuf[32];
    time_t now = time(nullptr);
    struct tm tm;
#ifdef _WIN32
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    strftime(dateBuf, sizeof(dateBuf), "%Y%m%d%H%M%S", &tm);
    std::string newName = folderName + "_dup_" + dateBuf;
    if (!RenameDriveItem(dupId, newName)) {
        LOG("[GDrive] MergeDuplicateFolder: rename of %s failed; folder may re-match on next lookup",
            dupId.c_str());
    }

    InvalidateFolderChild(parentId, folderName);
    LOG("[GDrive] MergeDuplicateFolder: merged %d/%zu children from %s into %s",
        moved, children.size(), dupId.c_str(), keepId.c_str());
}

bool GoogleDriveProvider::DeleteById(const std::string& fileId) {
    auto r = ApiRequest("DELETE", "/drive/v3/files/" + fileId, "", "");
    if (r.status < 200 || r.status >= 300) {
        LOG("[GDrive] DeleteById %s: HTTP %d body=%s",
            fileId.c_str(), r.status, r.body.substr(0, 200).c_str());
    }
    return r.status >= 200 && r.status < 300;
}

GoogleDriveProvider::LookupStatus GoogleDriveProvider::ResolvePath(uint32_t accountId, uint32_t appId,
                                                                    const std::string& filename,
                                                                    std::string& outParentId,
                                                                    std::string& outLeafName,
                                                                    bool create, bool* parentCreated) {
    std::string appFolder;
    bool appCreated = false;
    if (create) {
        appFolder = GetAppFolder(accountId, appId, parentCreated ? &appCreated : nullptr);
        if (appFolder.empty()) return LookupStatus::Error;
    } else {
        const auto status = LookupAppFolder(accountId, appId, &appFolder);
        if (status != LookupStatus::Exists) return status;
    }

    size_t lastSlash = filename.rfind('/');
    std::string dirPart = (lastSlash != std::string::npos) ? filename.substr(0, lastSlash) : "";
    outLeafName = (lastSlash != std::string::npos) ? filename.substr(lastSlash + 1) : filename;
    return ResolveSubfolders(appFolder, dirPart, &outParentId, create, appCreated, parentCreated);
}

bool GoogleDriveProvider::DoDriveDelete(uint32_t accountId, uint32_t appId,
                                          const std::string& filename) {
    if (GetAccessToken().empty()) return false;

    std::string parentId, leafName;
    auto status = ResolvePath(accountId, appId, filename, parentId, leafName, /*create=*/false);
    if (status == LookupStatus::Missing) {
        LOG("[GDrive] %s not on Drive, nothing to delete", filename.c_str());
        return true;
    }
    if (status != LookupStatus::Exists) return false;

    auto duplicateLookup = FindDuplicateFileIdsInFolder(leafName, parentId);
    if (!duplicateLookup.ok) return false;
    if (duplicateLookup.ids.empty()) {
        LOG("[GDrive] %s not on Drive, nothing to delete", filename.c_str());
        return true;
    }
    bool ok = true;
    for (const auto& fileId : duplicateLookup.ids) {
        if (!DeleteById(fileId)) ok = false;
    }
    if (ok) {
        InvalidateFileChild(parentId, leafName);
        LOG("[GDrive] Deleted %s for acct %u app %u", filename.c_str(), accountId, appId);
    }
    return ok;
}

bool GoogleDriveProvider::Upload(const std::string& path,
                                  const uint8_t* data, size_t len) {
    uint32_t accountId, appId;
    std::string relFilename;
    if (!ParsePath(path, accountId, appId, relFilename) || relFilename.empty()) {
        LOG("[GDriveProvider] Upload: bad path '%s'", path.c_str());
        return false;
    }

    std::string parentId, leafName;
    if (ResolvePath(accountId, appId, relFilename, parentId, leafName, /*create=*/true) != LookupStatus::Exists)
        return false;

    auto existingId = GetCachedFileId(leafName, parentId);
    if (ShortcutSaveKey::IsShortcut(appId) && relFilename == CloudStorage::kStateFilename) {
        // PublishCloudState just compared its base against ReadAppState, which
        // lists this folder and rejects duplicate states. Don't list it again
        // or recreate a state whose verified Drive ID disappeared meanwhile.
        const bool ok = UploadOrUpdate(leafName, parentId, data, len, 0, existingId) == UploadStatus::Success;
        if (!ok) LOG("[GDriveProvider] Could not publish shortcut state for app %u", appId);
        return ok;
    }
    UploadStatus uploadStatus = UploadStatus::Error;
    if (!existingId.empty()) {
        std::string verifiedId;
        auto verifyStatus = FindFileInFolderStatus(leafName, parentId, &verifiedId);
        if (verifyStatus == LookupStatus::Error) return false;
        if (verifyStatus == LookupStatus::Missing) {
            InvalidateFileChild(parentId, leafName);
            existingId.clear();
        } else if (verifiedId != existingId) {
            existingId = verifiedId;
        }
    }

    if (!existingId.empty()) {
        uploadStatus = UploadOrUpdate(leafName, parentId, data, len, 0, existingId);
        if (uploadStatus == UploadStatus::MissingTarget) {
            if (ResolvePath(accountId, appId, relFilename, parentId, leafName, /*create=*/true)
                != LookupStatus::Exists) {
                return false;
            }
            existingId.clear();
            if (FindFileInFolderStatus(leafName, parentId, &existingId) == LookupStatus::Error) return false;
            uploadStatus = UploadOrUpdate(leafName, parentId, data, len, 0, existingId);
        }
    } else {
        if (FindFileInFolderStatus(leafName, parentId, &existingId) == LookupStatus::Error) return false;
        uploadStatus = UploadOrUpdate(leafName, parentId, data, len, 0, existingId);
        // Dedup check: delete stale copies if cross-PC race created duplicates.
        if (uploadStatus == UploadStatus::Success && existingId.empty()) {
            std::string verifiedId;
            FindFileInFolderStatus(leafName, parentId, &verifiedId);
        }
    }

    bool ok = uploadStatus == UploadStatus::Success;
    if (ok)
        LOG("[GDriveProvider] Uploaded %s (%zu bytes)", path.c_str(), len);
    else
        LOG("[GDriveProvider] Upload FAILED %s", path.c_str());
    return ok;
}

// Steam's shortcut PUT already runs on a worker and the commit verifies the
// full tree. Resolve the path and check the immutable leaf only once per PUT.
bool GoogleDriveProvider::UploadShortcutBlob(const UploadItem& item) {
    uint32_t account, app;
    std::string relative, parent, leaf;
    bool parentCreated = false;
    if (!ParsePath(item.path, account, app, relative) || !relative.starts_with("blobs/") ||
        ResolvePath(account, app, relative, parent, leaf, true, &parentCreated) != LookupStatus::Exists) return false;
    if (!parentCreated) {
        const auto lookup = FindFileInFolderStatus(leaf, parent);
        if (lookup == LookupStatus::Exists) return true;
        if (lookup == LookupStatus::Error) return false;
    }
    return UploadOrUpdate(leaf, parent, item.data.data(), item.data.size(), 0) == UploadStatus::Success;
}

bool GoogleDriveProvider::UploadBatch(const std::vector<UploadItem>& items) {
    if (items.size() == 1 && ShortcutSaveKey::IsShortcutPath(items.front().path))
        return UploadShortcutBlob(items.front());
    // Drive has no batch upload API. Parallel workers mirror native (10 max, MB-capped).
    if (items.empty()) return true;

    // Per-batch throughput telemetry: wall time + rate-limit hit delta.
    auto batchStart = std::chrono::steady_clock::now();
    uint64_t rlBefore = g_rateLimitHits.load(std::memory_order_relaxed);

    static constexpr size_t kMaxParallel = 10;                 // native @nClientCloudMaxNumParallelUploads
    // Lower than native's 64MB: Drive throttles per connection, so capping in-flight
    // bytes keeps each blob above the request receive timeout on a home uplink.
    // Runtime-configurable (config.json "upload_inflight_mb"); default 24 MB.
    const uint64_t kMaxBytesInFlight =
        g_uploadInFlightCapBytes.load(std::memory_order_relaxed);

    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::atomic<size_t> dedupSkips{0};        // CAS-existing blobs skipped in-worker
    std::mutex doneMtx;
    std::vector<std::string> uploadedPaths;   // for rollback, guarded by doneMtx

    // Worker: claim items by index until exhausted or a failure is seen.
    auto worker = [&]() {
        for (;;) {
            if (failed.load(std::memory_order_relaxed)) return;
            size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= items.size()) return;
            const UploadItem& item = items[i];
            // An exception escaping a std::thread entry calls std::terminate, so catch
            // here (bad_alloc is likelier with up to 10 buffers in flight).
            bool ok = false;
            try {
                // CAS dedup: skip upload if blob already exists (mirrors native EResult-29).
                if (CheckExists(item.path) == ExistsStatus::Exists) {
                    dedupSkips.fetch_add(1, std::memory_order_relaxed);
                    ok = true;  // already durable; nothing to roll back
                } else {
                    ok = Upload(item.path, item.data.data(), item.data.size());
                    if (ok) {
                        std::lock_guard<std::mutex> lk(doneMtx);
                        uploadedPaths.push_back(item.path);
                    }
                }
            } catch (const std::exception& e) {
                LOG("[GDriveProvider] UploadBatch: worker threw on '%s': %s",
                    item.path.c_str(), e.what());
            } catch (...) {
                LOG("[GDriveProvider] UploadBatch: worker threw (unknown) on '%s'",
                    item.path.c_str());
            }
            if (!ok) {
                failed.store(true, std::memory_order_relaxed);
                LOG("[GDriveProvider] UploadBatch: failed to upload '%s'", item.path.c_str());
                return;
            }
        }
    };

    // Worker count = min(kMaxParallel, items), capped further by avg size so total
    // bytes in flight stay roughly under kMaxBytesInFlight.
    uint64_t totalBytes = 0;
    for (const auto& it : items) totalBytes += it.data.size();
    size_t byCount = (std::min)(kMaxParallel, items.size());
    size_t byBytes = byCount;
    if (totalBytes > kMaxBytesInFlight && items.size() > 1) {
        // Keep concurrent bytes roughly under the cap (avg item size based).
        uint64_t avg = totalBytes / items.size();
        if (avg > 0) {
            size_t cap = (size_t)(kMaxBytesInFlight / avg);
            byBytes = (cap < 1) ? 1 : cap;
        }
    }
    size_t workerCount = (std::min)(byCount, byBytes);
    if (workerCount < 1) workerCount = 1;

    std::vector<std::thread> pool;
    pool.reserve(workerCount);

    // Plain spawn-then-join worker pool. BMainLoop responsiveness is handled by the
    // CompleteBatch handler (PumpUntil at the active-coroutine level), not here -- the
    // coroutine is inactive this deep, so a yield would corrupt it.
    for (size_t t = 0; t < workerCount; ++t) pool.emplace_back(worker);
    for (auto& th : pool) th.join();

    if (failed.load(std::memory_order_relaxed)) {
        LOG("[GDriveProvider] UploadBatch: a parallel upload failed; rolling back %zu uploaded blob(s)",
            uploadedPaths.size());
        for (const auto& path : uploadedPaths) Remove(path);
        return false;
    }
    double elapsedSec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - batchStart).count();
    uint64_t rlHits = g_rateLimitHits.load(std::memory_order_relaxed) - rlBefore;
    double filesPerSec = elapsedSec > 0 ? items.size() / elapsedSec : 0.0;
    double mbPerSec = elapsedSec > 0 ? (totalBytes / (1024.0 * 1024.0)) / elapsedSec : 0.0;
    LOG("[GDriveProvider] UploadBatch: %zu file(s) (%zu uploaded, %zu CAS-skipped) "
        "with %zu parallel worker(s) in %.1fs (%.2f files/s, %.2f MB/s, %llu rate-limit hits)",
        items.size(), items.size() - dedupSkips.load(), dedupSkips.load(),
        workerCount, elapsedSec, filesPerSec, mbPerSec,
        (unsigned long long)rlHits);
    return true;
}

ICloudProvider::StateRead GoogleDriveProvider::ReadAppState(const std::string& path, std::vector<uint8_t>& data) {
    uint32_t account, app;
    std::string name, folder;
    if (!ParsePath(path, account, app, name) || name.empty() || name.find('/') != name.npos)
        return StateRead::Error;
    const auto status = LookupAppFolder(account, app, &folder);
    if (status == LookupStatus::Missing) return StateRead::Empty;
    if (status != LookupStatus::Exists) return StateRead::Error;

    // State, manifest and CN files are all direct children. One fresh shallow
    // listing replaces up to six files.list calls, without caching absence.
    bool complete = false, legacy = false;
    const auto files = ListFolder(folder, &complete);
    if (!complete) return StateRead::Error;
    std::string stateId;
    for (const auto& file : files) {
        if (file.name == name) {
            if (file.isFolder || !stateId.empty()) return StateRead::Error;
            stateId = file.id;
        } else if (file.name == CloudIntercept::kManifestFilename || file.name == CloudIntercept::kLegacyManifestFilename ||
                   file.name == CloudIntercept::kCNFilename || file.name == CloudIntercept::kLegacyCNFilename) {
            legacy = true;
        }
    }
    if (stateId.empty()) return legacy ? StateRead::Legacy : StateRead::Empty;
    auto bytes = DownloadFileById(stateId);
    if (!bytes) return StateRead::Error;
    data = std::move(*bytes);
    return StateRead::Downloaded;
}

bool GoogleDriveProvider::Download(const std::string& path,
                                    std::vector<uint8_t>& outData) {
    uint32_t accountId, appId;
    std::string relFilename;
    if (!ParsePath(path, accountId, appId, relFilename) || relFilename.empty()) {
        LOG("[GDriveProvider] Download: bad path '%s'", path.c_str());
        return false;
    }

    std::string parentId, leafName;
    auto status = ResolvePath(accountId, appId, relFilename, parentId, leafName, /*create=*/false);
    if (status == LookupStatus::Missing) {
        LOG("[GDriveProvider] Download: '%s' not found on Drive", path.c_str());
        return false;
    }
    if (status != LookupStatus::Exists)
        return false;

    auto fileId = FindFileInFolder(leafName, parentId);
    if (fileId.empty()) {
        LOG("[GDriveProvider] Download: '%s' not found on Drive", path.c_str());
        return false;
    }

    auto data = DownloadFileById(fileId);
    if (!data.has_value()) {
        LOG("[GDriveProvider] Download FAILED %s", path.c_str());
        return false;
    }

    outData = std::move(data.value());
    LOG("[GDriveProvider] Downloaded %s (%zu bytes)", path.c_str(), outData.size());
    return true;
}

bool GoogleDriveProvider::Remove(const std::string& path) {
    uint32_t accountId, appId;
    std::string relFilename;
    if (!ParsePath(path, accountId, appId, relFilename) || relFilename.empty()) {
        LOG("[GDriveProvider] Remove: bad path '%s'", path.c_str());
        return false;
    }

    bool ok = DoDriveDelete(accountId, appId, relFilename);
    if (ok)
        LOG("[GDriveProvider] Removed %s", path.c_str());
    return ok;
}

ICloudProvider::ExistsStatus GoogleDriveProvider::CheckExists(const std::string& path) {
    uint32_t accountId, appId;
    std::string relFilename;
    if (!ParsePath(path, accountId, appId, relFilename) || relFilename.empty())
        return ExistsStatus::Error;

    std::string parentId, leafName;
    auto status = ResolvePath(accountId, appId, relFilename, parentId, leafName, /*create=*/false);
    if (status == LookupStatus::Missing) return ExistsStatus::Missing;
    if (status != LookupStatus::Exists) return ExistsStatus::Error;

    auto fileStatus = FindFileInFolderStatus(leafName, parentId);
    if (fileStatus == LookupStatus::Exists) return ExistsStatus::Exists;
    if (fileStatus == LookupStatus::Missing) return ExistsStatus::Missing;
    return ExistsStatus::Error;
}

std::vector<ICloudProvider::FileInfo>
GoogleDriveProvider::List(const std::string& prefix) {
    std::vector<FileInfo> result;
    ListChecked(prefix, result);
    return result;
}

std::vector<std::string>
GoogleDriveProvider::ListSubfolders(const std::string& prefix) {
    std::vector<std::string> folders;
    ListSubfoldersChecked(prefix, folders);
    return folders;
}

bool GoogleDriveProvider::ListSubfoldersChecked(const std::string& prefix,
                                                std::vector<std::string>& folders,
                                                bool* outComplete) {
    folders.clear();
    if (outComplete) *outComplete = false;
    uint32_t accountId, appId;
    std::string relPrefix;
    if (!ParsePath(prefix, accountId, appId, relPrefix)) return false;
    if (appId != kNoAppId) {
        return ICloudProvider::ListSubfoldersChecked(prefix, folders, outComplete);
    }

    // Keep the account listing shallow and read-only. The regular folder
    // lookups may merge duplicates, which a Cloud Saves tab must not do.
    std::string rootId, accountFolder;
    auto status = FindDriveFolderStatus("CloudRedirect", {}, &rootId, false);
    if (status == LookupStatus::Exists) {
        status = FindDriveFolderStatus(std::to_string(accountId), rootId, &accountFolder, false);
    }
    if (status == LookupStatus::Error) return false;
    if (status == LookupStatus::Exists) {
        bool ok = false;
        auto items = ListFolder(accountFolder, &ok, true);
        if (!ok) return false;
        for (auto& item : items) {
            if (item.isFolder) folders.push_back(std::move(item.name));
        }
    }
    if (outComplete) *outComplete = true;
    LOG("[GDriveProvider] ListSubfolders '%s': %zu folders", prefix.c_str(), folders.size());
    return true;
}

namespace {

bool IsGameAppId(const std::string& name) {
    uint32_t appId = 0;
    const char* end = name.data() + name.size();
    auto parsed = std::from_chars(name.data(), end, appId);
    return parsed.ec == std::errc{} && parsed.ptr == end && appId != 0;
}

void WriteAppIdSnapshot(const std::filesystem::path& path, const Json::Value& snapshot) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return;

    // The platform writer uses a fixed temporary suffix. Give each listing
    // process its own staging path before replacing the published snapshot.
    static std::atomic<uint64_t> sequence{0};
#ifdef _WIN32
    auto pid = GetCurrentProcessId();
#else
    auto pid = getpid();
#endif
    std::string staging = FileUtil::PathToUtf8(path) + ".new-" + std::to_string(pid) +
        "." + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
    if (FileUtil::AtomicWriteText(staging, Json::Stringify(snapshot))) {
        auto stagedPath = FileUtil::Utf8ToPath(staging);
        std::filesystem::rename(stagedPath, path, ec);
        if (ec) std::filesystem::remove(stagedPath, ec);
    }
}

} // namespace

bool GoogleDriveProvider::ListAppIdsCached(uint32_t accountId, const std::string& cacheRoot,
                                          std::vector<std::string>& appIds, bool& stale) {
    static constexpr auto kFreshFor = std::chrono::seconds(60);
    static constexpr std::streamoff kMaxCacheBytes = 1024 * 1024;
    appIds.clear();
    stale = false;

    // Bind the snapshot to the Drive login as well as the Steam account. A
    // replacement OAuth credential must not see the previous login's list.
    auto credentialKey = [this]() {
        std::lock_guard<std::mutex> lock(m_mtx);
        if (m_tok.refresh.empty()) return std::string{};
        return crypto::Sha256Hex("CloudRedirect/GoogleDrive/AppIds/" + m_tok.refresh);
    };
    std::string key = credentialKey();
    if (key.empty()) return false;
    auto account = std::to_string(accountId);
    auto path = FileUtil::Utf8ToPath(cacheRoot) / (account + ".json");

    std::optional<std::vector<std::string>> cached;
    std::error_code ec;
    auto writtenAt = std::filesystem::last_write_time(path, ec);
    if (!ec) {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        auto bytes = f.tellg();
        if (bytes > 0 && bytes <= kMaxCacheBytes) {
            std::string text(static_cast<size_t>(bytes), '\0');
            f.seekg(0);
            if (f.read(text.data(), static_cast<std::streamsize>(text.size()))) {
                auto doc = Json::Parse(text);
                const auto& ids = doc["app_ids"];
                if (doc["credential"].str() == key && ids.type == Json::Type::Array &&
                    std::all_of(ids.arrVal.begin(), ids.arrVal.end(), [](const Json::Value& id) {
                        return IsGameAppId(id.str());
                    })) {
                    cached.emplace();
                    for (const auto& id : ids.arrVal) cached->push_back(id.str());
                }
            }
        }
    }
    auto now = std::filesystem::file_time_type::clock::now();
    if (cached && now >= writtenAt && now - writtenAt < kFreshFor) {
        appIds = std::move(*cached);
        return true;
    }

    if (!ListSubfoldersChecked(account + "/", appIds)) {
        if (!cached) return false;
        appIds = std::move(*cached);
        stale = true;
        return true;
    }

    appIds.erase(std::remove_if(appIds.begin(), appIds.end(), [](const std::string& id) {
        return !IsGameAppId(id);
    }), appIds.end());
    std::sort(appIds.begin(), appIds.end());
    appIds.erase(std::unique(appIds.begin(), appIds.end()), appIds.end());
    auto doc = Json::Object();
    doc.objVal["credential"] = Json::String(credentialKey());
    auto ids = Json::Array();
    for (const auto& id : appIds) ids.arrVal.push_back(Json::String(id));
    doc.objVal["app_ids"] = std::move(ids);
    WriteAppIdSnapshot(path, doc);
    return true;
}

bool GoogleDriveProvider::ListChecked(const std::string& prefix, std::vector<FileInfo>& result,
                                       bool* outComplete) {
    return ListCheckedImpl(prefix, result, outComplete, nullptr);
}

bool GoogleDriveProvider::ListCheckedPaths(const std::string& prefix, const std::vector<std::string>& paths,
                                           std::vector<FileInfo>& result) {
    uint32_t account, app;
    std::string rest;
    if (!ParsePath(prefix, account, app, rest) || !ShortcutSaveKey::IsShortcut(app) || rest != "blobs/")
        return ICloudProvider::ListCheckedPaths(prefix, paths, result);
    std::unordered_set<std::string> wanted;
    for (const auto& path : paths) {
        if (!path.starts_with(prefix) || path.size() == prefix.size() || path.back() == '/') {
            result.clear();
            return false;
        }
        AddShortcutBlobPath(wanted, std::string_view(path).substr(prefix.size()));
    }
    bool complete = false;
    return ListCheckedImpl(prefix, result, &complete, &wanted) && complete;
}

bool GoogleDriveProvider::ListCheckedImpl(const std::string& prefix, std::vector<FileInfo>& result,
                                           bool* outComplete, const std::unordered_set<std::string>* wanted) {
    result.clear();
    if (outComplete) *outComplete = false;

    // Absent folder = complete-empty listing.
    auto returnComplete = [&]() {
        if (outComplete) *outComplete = true;
        return true;
    };

    uint32_t accountId, appId;
    std::string relPrefix;
    if (!ParsePath(prefix, accountId, appId, relPrefix)) {
        return false;
    }

    // Account-wide enumeration: walk the account folder and emit
    // {accountId}/<appId>/<rest> for every file under every app subfolder.
    if (appId == kNoAppId) {
        std::string rootId;
        auto rootStatus = LookupRootFolder(&rootId);
        if (rootStatus == LookupStatus::Error) return false;
        if (rootStatus == LookupStatus::Missing) return returnComplete();

        std::string accountFolder;
        auto accountStatus = LookupAccountFolder(accountId, &accountFolder);
        if (accountStatus == LookupStatus::Error) return false;
        if (accountStatus == LookupStatus::Missing) return returnComplete();

        std::vector<RemoteFile> remoteFiles;
        bool recursiveComplete = true;
        if (!ListRecursive(accountFolder, "", remoteFiles, &recursiveComplete)) {
            return false;
        }

        std::string basePrefix = std::to_string(accountId) + "/";
        result.reserve(remoteFiles.size());
        for (auto& rf : remoteFiles) {
            FileInfo fi;
            fi.path = basePrefix + rf.relativePath;
            fi.size = (uint64_t)rf.size;
            fi.modifiedTime = (uint64_t)rf.modifiedTime;
            result.push_back(std::move(fi));
        }

        LOG("[GDriveProvider] List '%s': %zu files (complete=%d)",
            prefix.c_str(), result.size(), (int)recursiveComplete);
        if (outComplete) *outComplete = recursiveComplete;
        return true;
    }

    std::string appFolder;
    {
        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        auto it = m_folders.find("app_" + std::to_string(accountId) + "_" + std::to_string(appId));
        if (it != m_folders.end()) appFolder = it->second;
    }
    if (appFolder.empty()) {
        auto appStatus = LookupAppFolder(accountId, appId, &appFolder);
        if (appStatus == LookupStatus::Error) return false;
        if (appStatus == LookupStatus::Missing) return returnComplete();

        std::lock_guard<std::recursive_mutex> lock(m_folderMtx);
        m_folders["app_" + std::to_string(accountId) + "_" + std::to_string(appId)] = appFolder;
    }

    // Resolve any sub-prefix (e.g. "blobs/") to its subfolder.
    std::string listRoot = appFolder;
    std::string pathPrefix;
    if (!relPrefix.empty()) {
        std::string dir = relPrefix;
        if (!dir.empty() && dir.back() == '/') dir.pop_back();
        std::stringstream ss(dir);
        std::string part;
        while (std::getline(ss, part, '/')) {
            if (part.empty()) continue;
            std::string nextId;
            auto status = FindDriveFolderStatus(part, listRoot, &nextId, !ShortcutSaveKey::IsShortcut(appId));
            if (status == LookupStatus::Error) return false;
            if (status == LookupStatus::Missing) return returnComplete();
            listRoot = std::move(nextId);
        }
        pathPrefix = relPrefix;
        if (!pathPrefix.empty() && pathPrefix.back() != '/') pathPrefix += '/';
    }

    // Local flag so the recursion can downgrade completeness independently.
    std::vector<RemoteFile> remoteFiles;
    bool recursiveComplete = true;
    if (ShortcutSaveKey::IsShortcut(appId) && pathPrefix == "blobs/") {
        if (!ListShortcutBlobs(listRoot, remoteFiles, wanted)) return false;
    } else if (!ListRecursive(listRoot, "", remoteFiles, &recursiveComplete)) {
        return false;
    }

    std::string basePrefix = std::to_string(accountId) + "/" + std::to_string(appId) + "/";
    if (!pathPrefix.empty()) basePrefix += pathPrefix;

    result.reserve(remoteFiles.size());
    for (auto& rf : remoteFiles) {
        FileInfo fi;
        fi.path = basePrefix + rf.relativePath;
        fi.size = (uint64_t)rf.size;
        fi.modifiedTime = (uint64_t)rf.modifiedTime;
        result.push_back(std::move(fi));
    }

    LOG("[GDriveProvider] List '%s': %zu files (complete=%d)",
        prefix.c_str(), result.size(), (int)recursiveComplete);
    if (outComplete) *outComplete = recursiveComplete;
    return true;
}
