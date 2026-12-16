#include "shortcut_reconcile.h"
#include "app_state.h"
#include "app_sync_settings.h"
#include "batch_tracker.h"
#include "cloud_storage.h"
#include "local_storage.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <unordered_map>

namespace ShortcutReconcile {
namespace {

struct Observation {
    ShortcutAccess::Grant grant;
    CloudStorage::SessionLock session;
    uint64_t cn;
    std::filesystem::path root;
    dev_t device;
    ino_t inode;
    CloudStorage::Manifest files;
};

std::mutex mutex;
std::unordered_map<uint32_t, Observation> launches;

// This is an optional supplement to Steam's own deletion records, not a second
// uploader. Unreadable, changing, unexpectedly large or unrecognized trees
// disable inference without preventing the normal native batch from committing.
bool Scan(const Observation& launch, CloudStorage::Manifest& unseen) {
    namespace fs = std::filesystem;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    const auto& root = launch.root;
    const auto sameRoot = [&] {
        struct stat st{};
        return lstat(root.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
               st.st_dev == launch.device && st.st_ino == launch.inode;
    };
    std::error_code ec;
    if (!sameRoot() || fs::canonical(root, ec) != root || ec) return false;
    const auto prefix = ShortcutSaveKey::Alias(launch.grant.account, launch.grant.CloudApp()) + '/';
    size_t bytesLeft = 64 * 1024 * 1024, entries = 0, matched = 0;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (++entries > 10000 || std::chrono::steady_clock::now() >= deadline) return false;
        const auto& path = it->path();
        struct stat st{};
        if (lstat(path.c_str(), &st) != 0 || st.st_dev != launch.device) return false;
        if (S_ISDIR(st.st_mode)) continue;
        if (!S_ISREG(st.st_mode) || st.st_size < 0) return false;
        const auto relative = path.lexically_relative(root).string();
        const auto file = unseen.find(prefix + relative);
        if (file == unseen.end() && relative == "steam_autocloud.vdf") continue;
        if (file == unseen.end() || file->second.size != static_cast<uint64_t>(st.st_size) ||
            file->second.size > bytesLeft || fs::canonical(path, ec) != path || ec) return false;
        std::vector<uint8_t> data(static_cast<size_t>(st.st_size));
        std::ifstream input(path, std::ios::binary);
        if (!input || (!data.empty() && !input.read(reinterpret_cast<char*>(data.data()), data.size())) ||
            input.peek() != EOF || input.bad() || LocalStorage::SHA1(data.data(), data.size()) != file->second.sha) return false;
        bytesLeft -= data.size();
        unseen.erase(file);
        ++matched;
    }
    return !ec && matched && sameRoot() && std::chrono::steady_clock::now() < deadline;
}

} // namespace

void Forget(uint32_t app) {
    std::lock_guard lock(mutex);
    launches.erase(app);
}

void ObserveLaunch(uint32_t account, uint32_t app, const CloudStorage::CloudAppState& state) {
    const auto grant = ShortcutAccess::Capture(account, app);
    if (!state.hasActiveSession() || !state.cn || !ShortcutAccess::Valid(grant) ||
        LocalStorage::GetChangeNumber(account, grant.CloudApp()) != state.cn) return;
    const auto cfg = AppSyncSettings::ReadShortcutConfig(account, app);
    if (!cfg || cfg.cloudAppId != grant.CloudApp() || cfg.revision != grant.revision) return;
    struct stat st{};
    if (lstat(cfg.path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return;
    Observation launch{grant, state.session, state.cn, cfg.path, st.st_dev, st.st_ino,
                       CloudStorage::ActiveShortcutManifest(state)};
    CloudStorage::Manifest unseen;
    if (launch.files.empty() || !CloudStorage::LoadShortcutSnapshot(account, grant.CloudApp(), state.cn, unseen) ||
        launch.files != unseen || !Scan(launch, unseen) || !unseen.empty() || !ShortcutAccess::Valid(grant)) return;
    std::lock_guard lock(mutex);
    launches.insert_or_assign(app, std::move(launch));
}

std::vector<std::string> Missing(const CloudIntercept::UploadBatchState& batch,
                                 const CloudStorage::CloudAppState& proposed) {
    const auto& grant = batch.grant;
    std::unique_lock lock(mutex);
    auto node = launches.extract(grant.app);
    lock.unlock();
    if (node.empty() || batch.uploads.empty() || !ShortcutAccess::Valid(grant)) return {};
    const auto& launch = node.mapped();
    const auto& base = batch.shortcutBase->state;
    const auto cfg = AppSyncSettings::ReadShortcutConfig(grant.account, grant.app);
    if (grant != launch.grant || !cfg || cfg.path != launch.root || cfg.revision != grant.revision ||
        cfg.cloudAppId != grant.CloudApp() || launch.session != base.session || launch.cn != base.cn ||
        LocalStorage::GetChangeNumber(grant.account, grant.CloudApp()) != base.cn ||
        launch.files != CloudStorage::ActiveShortcutManifest(base)) return {};
    auto unseen = CloudStorage::ActiveShortcutManifest(proposed);
    if (!Scan(launch, unseen)) return {};
    std::vector<std::string> missing;
    for (const auto& [name, entry] : unseen) {
        if (!launch.files.contains(name) || batch.uploads.contains(name)) return {};
        const auto rel = ShortcutSaveKey::Relative(grant.account, grant.CloudApp(), name);
        struct stat st{};
        if (rel.empty() || lstat((launch.root / rel).c_str(), &st) == 0 || errno != ENOENT) return {};
        missing.push_back(name);
    }
    return missing;
}

} // namespace ShortcutReconcile
