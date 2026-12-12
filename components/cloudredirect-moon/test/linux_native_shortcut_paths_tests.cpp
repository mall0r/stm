#include "native_shortcut_paths.h"
#include "shortcut_save_key.h"
#include "json.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using NativeShortcutPaths::Resolve;

int main() {
    char tmp[] = "/tmp/stm-native-shortcut-paths-XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    struct Temp {
        fs::path root;
        ~Temp() { std::error_code ec; fs::remove_all(root, ec); }
    } fixture{fs::canonical(tmp)};
    const auto home = fixture.root / "home";
    const auto config = home / ".config/CloudRedirect";
    const auto data = fixture.root / "custom-data";
    const auto legacy = home / ".stm-shortcut-cloud";
    const auto aliases = data / "CloudRedirect/shortcut-saves";
    const auto accountDir = aliases / "77";
    const auto external = fixture.root / "external/save directory";
    const auto other = home / "game/saves";
    const auto steam = home / ".local/share/Steam";
    const auto proton = steam / "steamapps/compatdata/7/pfx/drive_c/users/steamuser/Saved Games/Game";
    const auto provider = fixture.root / "folder-provider";
    const auto storage = fixture.root / "local-storage";
    const auto credentials = fixture.root / "credentials";
    const auto steamConfig = fixture.root / "steam-config";
    const auto sibling = config.parent_path() / "CloudRedirect-Saves";
    const auto otherExternal = fixture.root / "other saves";
    for (const auto& dir : {config, external, other, otherExternal, proton, provider / "blobs", storage / "77", credentials,
                           steamConfig, sibling, steam / "userdata/77", home / "bad\npath"}) fs::create_directories(dir);
    const auto steamLink = home / ".steam/steam";
    fs::create_directories(steamLink.parent_path());
    fs::create_directory_symlink(steam, steamLink);
    fs::create_directory_symlink(steamConfig, steam / "config");
    fs::create_directory_symlink(external.parent_path(), fixture.root / "external-link");
    fs::create_directory_symlink(external, other / "save-link");
    fs::create_directory_symlink(provider, config / "provider-link");
    fs::create_directory_symlink(storage, config / "storage");
    std::ofstream(credentials / "tokens.json") << "{}";

    auto providerConfig = Json::Object();
    providerConfig.objVal["provider"] = Json::String("folder");
    providerConfig.objVal["sync_folder_path"] = Json::String("provider-link");
    providerConfig.objVal["token_paths"] = Json::Object();
    providerConfig.objVal["token_paths"].objVal["gdrive"] = Json::String((credentials / "tokens.json").string());
    std::ofstream(config / "config.json") << Json::Stringify(providerConfig);
    setenv("HOME", home.c_str(), 1);
    setenv("XDG_CONFIG_HOME", config.parent_path().c_str(), 1);
    setenv("XDG_DATA_HOME", data.c_str(), 1);
    setenv("XDG_STATE_HOME", (home / ".local/state").c_str(), 1);
    unsetenv("STEAM_COMPAT_CLIENT_INSTALL_PATH");

    int failures = 0;
    const auto check = [&](bool good, const char* name) {
        if (!good) {
            std::fprintf(stderr, "FAIL: %s\n", name);
            ++failures;
        }
    };
    const auto privateDir = [](const fs::path& path) {
        struct stat st{};
        return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
               (st.st_mode & 0777) == 0700;
    };
    constexpr uint32_t app = 0xf0000001u;
    constexpr uint32_t secondApp = 0xffffffffu;
    const std::string relative = "CloudRedirect/shortcut-saves/77/4026531841";
    const auto link = data / relative;
    auto settings = Json::Object();
    const auto configure = [&](uint32_t account, uint32_t id, const std::string& path, bool enabled = true) {
        auto& entry = settings.objVal["shortcuts"].objVal[std::to_string(account)].objVal[std::to_string(id)];
        settings.objVal["shortcuts"].type = Json::Type::Object;
        settings.objVal["shortcuts"].objVal[std::to_string(account)].type = Json::Type::Object;
        entry.type = Json::Type::Object;
        entry.objVal["enabled"].type = Json::Type::Bool;
        entry.objVal["enabled"].boolVal = enabled;
        entry.objVal["path"] = Json::String(path);
        std::ofstream(config / "app-sync.json") << Json::Stringify(settings);
    };

    const auto path = [](uint32_t account, uint32_t id) { return Resolve(account, id).path; };
    check(!Resolve(77, app), "shortcuts default off");
    for (const auto& path : std::initializer_list<fs::path>{"/", "/tmp", home, fixture.root,
            config.parent_path(), config, credentials, steam, steam / "userdata/77",
            steamConfig, steam / "steamapps/compatdata", provider, provider / "blobs", storage / "77", external / "missing",
            other / "save-link", fixture.root / "external-link/save directory", external / "../save directory",
            external / ".", external / "", credentials / "tokens.json", "relative", home / "bad\npath"}) {
        configure(77, app, path.string());
        check(!Resolve(77, app), path.c_str());
    }
    check(!fs::exists(aliases), "invalid selections create no alias tree");
    configure(0, app, external.string());
    configure(77, 440, external.string());
    check(!Resolve(0, app) && !Resolve(77, 440), "reject non-shortcut and zero account keys");
    configure(77, app, external.string());
    chmod(home.c_str(), 0770);
    check(!Resolve(77, app) && !fs::exists(aliases), "reject a group-writable LinuxHome");
    chmod(home.c_str(), 0755);
    fs::create_directories(aliases.parent_path());
    fs::create_directory_symlink(other, aliases);
    check(!Resolve(77, app) && !fs::exists(other / "77"), "do not follow alias-root symlinks");
    fs::remove(aliases);
    fs::create_directory(aliases);
    chmod(aliases.c_str(), 0750);
    check(!Resolve(77, app) && !fs::exists(accountDir), "reject group-readable alias root");
    fs::remove(aliases);
    fs::create_directory(aliases);
    chmod(aliases.c_str(), 0700);
    fs::create_directory_symlink(other, accountDir);
    check(!Resolve(77, app) && !fs::exists(other / link.filename()), "do not follow account-directory symlinks");
    fs::remove(accountDir);
    fs::create_directory(accountDir);
    chmod(accountDir.c_str(), 0701);
    check(!Resolve(77, app) && !fs::exists(link), "reject other-searchable account directory");
    chmod(accountDir.c_str(), 0700);
    fs::create_directory(link);
    check(!Resolve(77, app) && fs::is_directory(fs::symlink_status(link)), "never replace a non-symlink entry");
    fs::remove(link);
    fs::create_directory(accountDir / "not-a-save");
    configure(77, app, (accountDir / "not-a-save").string());
    check(!Resolve(77, app), "alias tree cannot be selected as a save folder");
    fs::remove_all(aliases);

    configure(77, app, external.string());
    check(!Resolve(78, app), "an opt-in is account scoped");
    std::array<std::string, 4> results;
    std::array<std::thread, results.size()> threads;
    for (size_t i = 0; i < threads.size(); ++i) threads[i] = std::thread([&, i] { results[i] = path(77, app); });
    for (auto& t : threads) t.join();
    for (const auto& result : results) check(result == relative, "concurrent resolution returns the same stable path");
    check(privateDir(aliases) && privateDir(accountDir), "new alias parents are private and owned by the user");
    check(fs::read_symlink(link) == external, "alias points to the selected canonical absolute directory");

    check(!fs::exists(legacy) && Resolve(77, app).root == ShortcutSaveKey::DataRoot,
          "external saves use only the XDG link, never a new HOME tree");
    configure(78, app, proton.string());
    const auto direct = Resolve(78, app);
    check(direct.root == ShortcutSaveKey::NativeRoot && direct.path == proton.lexically_relative(home) &&
          !fs::exists(aliases / "78"), "Proton paths under HOME use the stock root without a link");
    const auto dataSaves = data / "Game/Save Folder";
    fs::create_directories(dataSaves);
    configure(79, app, dataSaves.string());
    const auto xdgDirect = Resolve(79, app);
    check(xdgDirect.root == ShortcutSaveKey::DataRoot && xdgDirect.path == "Game/Save Folder" &&
          !fs::exists(aliases / "79"), "an XDG save folder is used directly, including spaces");
    configure(77, secondApp, external.string());
    const auto preexisting = accountDir / "4294967295";
    fs::create_directory_symlink(external, preexisting);
    check(path(77, secondApp) == "CloudRedirect/shortcut-saves/77/4294967295", "capture an existing exact match");
    configure(78, secondApp, external.string());
    const auto stale = aliases / "78/4294967295";
    fs::create_directory(stale.parent_path());
    chmod(stale.parent_path().c_str(), 0700);
    fs::create_directory_symlink(other, stale);
    check(!Resolve(78, secondApp) && fs::read_symlink(stale) == other, "never retarget a pre-existing alias");
    fs::remove(stale);
    check(!Resolve(78, secondApp) && !fs::exists(stale), "never recreate an observed alias in this process");

    configure(77, app, other.string());
    check(!Resolve(77, app) && fs::read_symlink(link) == external, "a changed selection cannot retarget a published alias");
    configure(77, app, external.string(), false);
    check(!Resolve(77, app) && fs::is_symlink(link), "opt-out does not remove the published alias");
    configure(77, app, external.string());
    std::ofstream(config / "disable").close();
    check(!Resolve(77, app), "honor the global kill switch on every call");
    fs::remove(config / "disable");
    check(path(77, app) == relative, "restoring the original selection preserves the stable path");
    fs::remove(link);
    fs::create_directory_symlink(other, link);
    check(!Resolve(77, app) && fs::read_symlink(link) == other, "reject a link edited outside the process");

    constexpr uint32_t managedApp = 0xf0000002u;
    const std::string managedPath = "CloudRedirect/shortcut-saves/77/4026531842";
    const auto managedAlias = data / managedPath;
    configure(77, managedApp, external.string());
    std::ofstream(external / "old.sav") << "synthetic save in the original folder";
    int ready[2], finish[2];
    if (pipe(ready) != 0 || pipe(finish) != 0) return 1;
    const pid_t holder = fork();
    if (holder < 0) return 1;
    if (holder == 0) {
        close(ready[0]);
        close(finish[1]);
        const char bound = path(77, managedApp) == managedPath;
        if (write(ready[1], &bound, 1) != 1) _exit(1);
        char signal;
        _exit(read(finish[0], &signal, 1) != 1);
    }
    close(ready[1]);
    close(finish[0]);
    char bound = 0;
    check(read(ready[0], &bound, 1) == 1 && bound, "first client holds a lease for a managed alias");
    close(ready[0]);
    configure(77, managedApp, otherExternal.string());
    const auto probe = [&](bool canSwitch) {
        const pid_t child = fork();
        if (child == 0) _exit(path(77, managedApp) == (canSwitch ? managedPath : std::string{}) ? 0 : 1);
        int status = 0;
        return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    };
    check(probe(false) && fs::read_symlink(managedAlias) == external, "another client cannot retarget an in-use alias");
    check(write(finish[1], &bound, 1) == 1, "release first client");
    close(finish[1]);
    int holderStatus = 0;
    check(waitpid(holder, &holderStatus, 0) == holder && WIFEXITED(holderStatus) && WEXITSTATUS(holderStatus) == 0,
          "first client exits");
    check(probe(true) && fs::read_symlink(managedAlias) == otherExternal, "new client can retarget the managed alias after exit");
    check(fs::is_regular_file(external / "old.sav") && !fs::exists(otherExternal / "old.sav"),
          "retargeting only changes the alias; no files are copied or removed");

    constexpr uint32_t migrated = 0xf0000003u;
    const auto oldLink = home / ShortcutSaveKey::Alias(77, migrated);
    fs::create_directories(oldLink.parent_path());
    chmod(legacy.c_str(), 0700);
    chmod(oldLink.parent_path().c_str(), 0700);
    fs::create_directory_symlink(external, oldLink);
    const auto leasePath = oldLink.parent_path() / ".4026531843.lock";
    int lease = open(leasePath.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    struct stat st{};
    if (lease < 0 || lstat(oldLink.c_str(), &st) != 0) return 1;
    const uint64_t stamp[]{1, uint64_t(st.st_dev), uint64_t(st.st_ino),
        uint64_t(st.st_ctim.tv_sec), uint64_t(st.st_ctim.tv_nsec)};
    if (write(lease, stamp, sizeof(stamp)) != sizeof(stamp) || flock(lease, LOCK_SH | LOCK_NB) != 0) return 1;
    configure(77, migrated, dataSaves.string());
    check(!Resolve(77, migrated) && fs::is_symlink(oldLink), "a running legacy client prevents retiring its link");
    close(lease);
    check(path(77, migrated) == "Game/Save Folder" && !fs::exists(legacy) && fs::exists(external / "old.sav"),
          "migration removes only the owned link, lease and empty HOME directories");
    return failures ? 1 : 0;
}
