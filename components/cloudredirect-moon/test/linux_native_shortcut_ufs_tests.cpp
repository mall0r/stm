#include "native_shortcut_cloud.h"
#include "native_shortcut_paths.h"
#include "native_shortcut_ufs.h"

#include <cstdio>
#include <map>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <variant>

#include <dlfcn.h>
#include <link.h>

namespace {

struct Node {
    std::string name;
    std::map<std::string, std::unique_ptr<Node>> children;
    std::variant<std::monostate, std::string, int32_t, uint64_t> value;
};

unsigned allocations, rawDeletes, treeDeletes, finds, setters;
unsigned failFind;
bool failAlloc, failName, failSetter, correctCalls = true;
const NativeShortcutPaths::Location fixturePath{"LinuxHome", ".local/share/Steam/Example Game/Saves"};

void* Allocate(size_t size) {
    correctCalls &= size == 0x20;
    ++allocations;
    return failAlloc ? nullptr : ::operator new(sizeof(Node));
}

void ReleaseRaw(void* p, size_t size) {
    correctCalls &= size == 0x20;
    ++rawDeletes;
    ::operator delete(p);
}

void NameNode(void* p, const char* name) {
    if (failName) throw std::runtime_error("name allocation");
    new (p) Node{name, {}, {}};
}

void Destroy(void* p) {
    ++treeDeletes;
    delete static_cast<Node*>(p);
}

void* Find(void* p, const char* name, int create, void* vector) {
    correctCalls &= p && create == 1 && vector == nullptr;
    if (++finds == failFind) return nullptr;
    auto& children = static_cast<Node*>(p)->children;
    return children.try_emplace(name, std::make_unique<Node>(Node{name, {}, {}})).first->second.get();
}

void SetString(void* p, const char* str) {
    ++setters;
    if (failSetter) throw std::runtime_error("string allocation");
    static_cast<Node*>(p)->value = std::string(str);
}

void SetInt(void* p, int32_t value) {
    ++setters;
    static_cast<Node*>(p)->value = value;
}

void SetU64(void* p, uint64_t value) {
    ++setters;
    static_cast<Node*>(p)->value = value;
}

// Optional ABI probe. Invoke only in a disposable network namespace without a
// Steam profile. It loads a library, not the Steam executable, and never opens
// a user pipe, logs in, or creates product metadata on disk. The optional
// handoff probe needs the test auditor, not the installed SLSsteam auditor.
int ProbeStock(const char* path, bool checkHandoff) {
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    void* module = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!module) { std::fprintf(stderr, "%s\n", dlerror()); return 1; }
    struct link_map* image = nullptr;
    if (dlinfo(module, RTLD_DI_LINKMAP, &image) != 0 || !image) return 1;
    const auto api = NativeShortcutUfs::ResolveApi(image->l_addr);
    if (!api) return 1;
    void* tree = NativeShortcutUfs::BuildRule(api, 77, 0xf0000001u, fixturePath);
    if (!tree) return 1;
    auto* files = api.find(tree, "savefiles", 0, nullptr);
    auto* entry = files ? api.find(files, "0", 0, nullptr) : nullptr;
    auto* platforms = entry ? api.find(entry, "platforms", 0, nullptr) : nullptr;
    // ResolveApi already checked the mapped Steam build. Read the two fields
    // the scanner uses through that binary's KeyValues string accessor.
    const bool isDec2026 = (reinterpret_cast<uintptr_t>(api.allocate) - image->l_addr) == 0x33e43ec;
    using ReadString = const char* (*)(const void*, const char*);
    const auto readString = reinterpret_cast<ReadString>(image->l_addr + (isDec2026 ? 0x33ad620 : 0x305d080));
    const auto* rootKey = entry ? api.find(entry, "root", 0, nullptr) : nullptr;
    const auto* pathKey = entry ? api.find(entry, "path", 0, nullptr) : nullptr;
    bool ok = rootKey && pathKey && readString(rootKey, "") == fixturePath.root &&
                    readString(pathKey, "") == fixturePath.path && !api.find(tree, "rootoverrides", 0, nullptr) &&
                    platforms && api.find(platforms, "1", 0, nullptr) &&
                    api.find(entry, "recursive", 0, nullptr) && api.find(entry, "pattern", 0, nullptr) &&
                    api.find(tree, "quota", 0, nullptr) && api.find(tree, "maxnumfiles", 0, nullptr);
    if (ok && checkHandoff) {
        constexpr uint32_t app = 0xf0000001u;
        using Borrow = const void* (*)(uint32_t) noexcept;
        using Quota = bool (*)(uint32_t, uint32_t, const char*, uint64_t*) noexcept;
        using Bind = bool (*)(uintptr_t, Borrow, Quota) noexcept;
        const auto bind = reinterpret_cast<Bind>(dlsym(RTLD_DEFAULT, "slsteam_shortcut_metadata_v1"));
        static const void* published;
        published = tree;
        const auto borrow = [](uint32_t id) noexcept -> const void* { return id == app ? published : nullptr; };
        const auto quota = [](uint32_t id, uint32_t section, const char* key, uint64_t* out) noexcept {
            const auto value = NativeShortcutUfs::QuotaFor(section, key);
            if (id != app || !value) return false;
            *out = *value;
            return true;
        };
        ok = bind && bind(image->l_addr, borrow, quota);
        if (ok) {
            using Lookup = const void* (*)(void*, uint32_t);
            using Config = uint64_t (*)(void*, uint32_t, uint32_t, const char*, uint64_t);
            const auto lookup = reinterpret_cast<Lookup>(image->l_addr + (isDec2026 ? 0x11a9fe0 : 0x108a8a0));
            const auto config = reinterpret_cast<Config>(image->l_addr + (isDec2026 ? 0x116ae60 : 0x104fde0));
            using FileLimit = int32_t (*)(void*, uint32_t, uint32_t, const char*, int32_t);
            const auto limit = reinterpret_cast<FileLimit>(image->l_addr + (isDec2026 ? 0x116ada0 : 0x104fd20));
            // Only the test shortcut enters these paths: stock calls need a
            // fully started Steam engine, which this fixture never starts.
            ok = lookup(nullptr, app) == tree && config(nullptr, app, 10, "quota", 0) == NativeShortcutUfs::kQuota &&
                 config(nullptr, app, 10, "maxnumfiles", 0) == NativeShortcutUfs::kMaxFiles &&
                 limit(nullptr, app, 10, "maxnumfiles", 0) == NativeShortcutUfs::kMaxFiles;
            ok = bind(image->l_addr, nullptr, nullptr) && ok;
        }
        published = nullptr;
        if (ok) std::puts("Native Steam metadata callback handoff: PASS (synthetic constructor and quota)");
    }
    api.destroy(tree);
    if (ok) std::puts("Native Steam KeyValues ABI probe: PASS");
    return ok ? 0 : 1;
#else
    (void)path;
    (void)checkHandoff;
    return 1;
#endif
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        const std::string_view mode(argv[1]);
        if (argc != 3 || (mode != "--verify-stock" && mode != "--verify-stock-metadata")) return 1;
        return ProbeStock(argv[2], mode == "--verify-stock-metadata");
    }
    using namespace NativeShortcutUfs;
    constexpr uint32_t account = 77, app = 0xf0000001u;
    const Api api{Allocate, ReleaseRaw, NameNode, Destroy, Find, SetString, SetInt, SetU64};
    int failures = 0;
    const auto check = [&](bool value, const char* description) {
        if (!value) {
            std::fprintf(stderr, "FAIL: %s\n", description);
            ++failures;
        }
    };
    check(!ResolveApi(0) && !ResolveApi(0x10000), "reject unmapped or absent native image");
    check(!BuildRule({}, account, app, fixturePath) && !BuildRule(api, 0, app, fixturePath) &&
          !BuildRule(api, account, 440, fixturePath) && !BuildRule(api, account, app, {}) &&
          allocations == 0, "no work without an API or valid shortcut scope");
    check(QuotaFor(10, "quota") == kQuota && QuotaFor(10, "maxnumfiles") == kMaxFiles &&
          !QuotaFor(9, "quota") && !QuotaFor(10, "ignoreexternalfiles") &&
          !QuotaFor(10, "appidredirect") && !QuotaFor(10, "hidecloudui"), "only native UFS quota fields are overridden");
    uint64_t untouched = 17;
    check(!NativeShortcutCloud::BorrowUfs(app) &&
          !NativeShortcutCloud::ReadQuota(app, 10, "quota", untouched) && untouched == 17,
          "metadata stays stock before publication");

    failAlloc = true;
    check(!BuildRule(api, account, app, fixturePath) && rawDeletes == 0 && treeDeletes == 0, "null allocation is harmless");
    failAlloc = false;
    failName = true;
    check(!BuildRule(api, account, app, fixturePath) && rawDeletes == 1 && treeDeletes == 0,
          "failed construction frees raw memory without treating it as a tree");
    failName = false;
    constexpr unsigned nodeCount = 10;
    for (unsigned n = 1; n <= nodeCount; ++n) {
        finds = 0;
        failFind = n;
        check(!BuildRule(api, account, app, fixturePath) && treeDeletes == n && setters == 0,
              "a missing node destroys the unpublished tree without writing any fields");
    }
    failFind = 0;
    failSetter = true;
    check(!BuildRule(api, account, app, fixturePath) && treeDeletes == nodeCount + 1, "a failed field write never publishes a partial rule");
    failSetter = false;
    auto* root = static_cast<Node*>(BuildRule(api, account, app, fixturePath));
    check(root && correctCalls, "build complete rule with the verified ABI shape");
    if (root) {
        const auto& rule = root->children.at("savefiles")->children.at("0")->children;
        check(root->name == "ufs" && root->children.size() == 3 && rule.size() == 5, "one detached UFS rule");
                check(std::get<std::string>(rule.at("platforms")->children.at("1")->value) == "Linux",
                      "the native save rule is scoped to Linux");
        check(std::get<uint64_t>(root->children.at("quota")->value) == kQuota &&
              std::get<int32_t>(root->children.at("maxnumfiles")->value) == kMaxFiles, "metadata and quota replies agree");
        check(std::get<std::string>(rule.at("root")->value) == fixturePath.root &&
              std::get<std::string>(rule.at("path")->value) == fixturePath.path &&
              std::get<std::string>(rule.at("pattern")->value) == "*" &&
              std::get<int32_t>(rule.at("recursive")->value) == 1 && !root->children.contains("rootoverrides"),
              "savefiles points directly at the chosen folder instead of asking Steam to apply an override");
        Destroy(root); // the fixture never publishes or borrows this tree
    }
    return failures ? 1 : 0;
}
