#include "native_shortcut_cloud.h"

#include "cloud_hooks.h"
#include "cloud_intercept.h"
#include "log.h"
#include "app_sync_settings.h"
#include "native_shortcut_account.h"
#include "native_shortcut_launch.h"
#include "native_shortcut_paths.h"
#include "native_shortcut_ufs.h"
#include "shortcut_save_key.h"

#include <atomic>
#include <cerrno>
#include <cstring>

#include <filesystem>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <sys/stat.h>
#include <unistd.h>

using BorrowUfsCallback = const void* (*)(uint32_t) noexcept;
using ReadQuotaCallback = bool (*)(uint32_t, uint32_t, const char*, uint64_t*) noexcept;

extern "C" __attribute__((weak, visibility("default")))
bool slsteam_shortcut_metadata_v1(uintptr_t, BorrowUfsCallback, ReadQuotaCallback) noexcept {
    return false;
}

namespace NativeShortcutCloud {
namespace {

// A single publication, revoked permanently at teardown.
constexpr uintptr_t kStopped = 1;
constinit std::atomic<uintptr_t> g_client{0};
constinit std::atomic<bool> g_rulePublished{false};
constinit std::mutex g_publication;
// Published before g_client. Never modified afterwards.
NativeShortcutUfs::Api g_kv;

struct RuleCache {
    std::mutex mutex;
    std::map<uint64_t, void*> entries;
};

RuleCache& Rules() {
    // Steam owns the allocations and readers may still hold a borrowed tree
    // during shutdown. A separate process lifetime cache avoids freeing any
    // published node or racing a C++ static destructor.
    static auto* const rules = new RuleCache;
    return *rules;
}

#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
using BindMetadata = bool (*)(uintptr_t, BorrowUfsCallback, ReadQuotaCallback) noexcept;
BindMetadata g_bound = nullptr;

BindMetadata MetadataBridge() noexcept {
    Dl_info here{};
    if (!dladdr(reinterpret_cast<const void*>(&MetadataBridge), &here) || !here.dli_fname) return nullptr;
    void* self = dlopen(here.dli_fname, RTLD_NOLOAD | RTLD_LAZY);
    if (!self) return nullptr;
    const auto bind = reinterpret_cast<BindMetadata>(dlsym(self, "slsteam_shortcut_metadata_v1"));
    dlclose(self);
    return bind;
}

bool PinImage(const void* address, uintptr_t expected = 0) noexcept {
    Dl_info image{};
    if (!dladdr(address, &image) || !image.dli_fname ||
        (expected && reinterpret_cast<uintptr_t>(image.dli_fbase) != expected)) return false;
    void* pin = dlopen(image.dli_fname, RTLD_NOLOAD | RTLD_LAZY | RTLD_NODELETE);
    if (!pin) return false;
    // NODELETE survives dlclose. No new image is loaded with RTLD_NOLOAD.
    dlclose(pin);
    return true;
}

struct Bases { uintptr_t client = 0, ui = 0; bool ambiguous = false; };
int FindBases(dl_phdr_info* info, size_t, void* opaque) {
    auto& bases = *static_cast<Bases*>(opaque);
    if (!info->dlpi_name || !info->dlpi_addr) return 0;
    std::string_view path(info->dlpi_name);
    const auto name = path.substr(path.rfind('/') + 1);
    auto* slot = name == "steamclient.so" ? &bases.client : name == "steamui.so" ? &bases.ui : nullptr;
    if (slot) {
        if (*slot) { bases.ambiguous = true; return 1; }
        *slot = info->dlpi_addr;
    }
    return 0;
}

constexpr size_t kBuildIdLen = 20;

struct ClientProfile {
    unsigned char clientBuild[kBuildIdLen];
    unsigned char uiBuild[kBuildIdLen];
    // Native KeyValues functions in the same image as the UFS borrower, not the
    // libc allocator and not the KeyValues API of another Steam process/module.
    uintptr_t allocate;
    uintptr_t releaseRaw;
    uintptr_t nameNode;
    uintptr_t destroy;
    uintptr_t find;
    uintptr_t setString;
    uintptr_t setInt;
    uintptr_t setU64;
    bool (*checkText)(const dl_phdr_info&);
};

bool MatchesText(const dl_phdr_info& image, uintptr_t rva, std::initializer_list<unsigned char> bytes) {
    for (ElfW(Half) i = 0; i < image.dlpi_phnum; ++i) {
        const auto& phdr = image.dlpi_phdr[i];
        if (phdr.p_type != PT_LOAD || (phdr.p_flags & (PF_R | PF_X)) != (PF_R | PF_X) ||
            rva < phdr.p_vaddr) continue;
        const auto offset = rva - phdr.p_vaddr;
        if (offset <= phdr.p_filesz && bytes.size() <= phdr.p_filesz - offset)
            return std::memcmp(reinterpret_cast<const void*>(image.dlpi_addr + rva), bytes.begin(), bytes.size()) == 0;
    }
    return false;
}

bool MatchKvApi59231c09(const dl_phdr_info& image) {
    return MatchesText(image, 0x19a3580, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x89, 0xfb}) &&
           MatchesText(image, 0x198a290, {0x8b, 0xb7, 0x90, 0x11, 0, 0, 0x85, 0xf6, 0x74, 6, 0xe9, 0x71, 0xaf, 0xff, 0xff, 0x90, 0x31, 0xc0, 0xc3}) &&
           MatchesText(image, 0x12d2c70, {0x83, 0xbf, 0x30, 0xe1, 0xff, 0xff, 4, 0x0f, 0x94, 0xc0, 0xc3}) &&
           MatchesText(image, 0x157ee40, {0x48, 0x8b, 0x87, 0xc2, 0xe1, 0xff, 0xff, 0xc3}) &&
           MatchesText(image, 0x33e43ec, {0x55, 0x48, 0x89, 0xe5, 0x53, 0x48, 0x83, 0xec, 0x28}) &&
           MatchesText(image, 0x33e07b6, {0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xec, 0x10, 0x48, 0x89, 0x7d, 0xf8}) &&
           MatchesText(image, 0x33aa870, {0x55, 0x48, 0x89, 0xf5, 0x53, 0x48, 0x89, 0xfb}) &&
           MatchesText(image, 0x33af2e0, {0x41, 0x54, 0x49, 0x89, 0xfc, 0x55, 0x53}) &&
           MatchesText(image, 0x33b32c0, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x49, 0x89, 0xcd, 0x41}) &&
           MatchesText(image, 0x33ade50, {0x48, 0x85, 0xff, 0x74, 0x7b, 0x41, 0x54, 0x55, 0x48, 0x89, 0xf5}) &&
           MatchesText(image, 0x33adfa0, {0x48, 0x85, 0xff, 0x74, 0x2b, 0x55, 0x89, 0xf5, 0x53}) &&
           MatchesText(image, 0x33adfe0, {0x48, 0x85, 0xff, 0x74, 0x2b, 0x55, 0x48, 0x89, 0xf5, 0x53});
}

bool MatchKvApi92e5aed0(const dl_phdr_info& image) {
    return MatchesText(image, 0x185fa90, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x89, 0xfb}) &&
           MatchesText(image, 0x1846f30, {0x8b, 0xb7, 0x20, 0x11, 0, 0, 0x85, 0xf6, 0x74, 6, 0xe9, 0x11, 0xb1, 0xff, 0xff, 0x90, 0x31, 0xc0, 0xc3}) &&
           MatchesText(image, 0x11a2ef0, {0x83, 0xbf, 0x20, 0xe2, 0xff, 0xff, 4, 0x0f, 0x94, 0xc0, 0xc3}) &&
           MatchesText(image, 0x1446880, {0x48, 0x8b, 0x87, 0xb2, 0xe2, 0xff, 0xff, 0xc3}) &&
           MatchesText(image, 0x3090d6c, {0x55, 0x48, 0x89, 0xe5, 0x53, 0x48, 0x83, 0xec, 0x28}) &&
           MatchesText(image, 0x308d136, {0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xec, 0x10, 0x48, 0x89, 0x7d, 0xf8}) &&
           MatchesText(image, 0x3057cd0, {0x55, 0x48, 0x89, 0xf5, 0x53, 0x48, 0x89, 0xfb}) &&
           MatchesText(image, 0x305e240, {0x41, 0x54, 0x49, 0x89, 0xfc, 0x55, 0x53}) &&
           MatchesText(image, 0x3064460, {0x41, 0x57, 0x49, 0x89, 0xf7, 0x41, 0x56, 0x49, 0x89, 0xf6}) &&
           MatchesText(image, 0x305d8e0, {0x48, 0x85, 0xff, 0x74, 0x7b, 0x41, 0x54, 0x55, 0x48, 0x89, 0xf5}) &&
           MatchesText(image, 0x305da30, {0x48, 0x85, 0xff, 0x74, 0x2b, 0x55, 0x89, 0xf5, 0x53}) &&
           MatchesText(image, 0x305da70, {0x48, 0x85, 0xff, 0x74, 0x2b, 0x55, 0x48, 0x89, 0xf5, 0x53});
}

constexpr ClientProfile kClientProfiles[] = {
    // SteamRT64 Dec 16, 2026
    {
        {0x59, 0x23, 0x1c, 0x09, 0x66, 0xe5, 0x7d, 0x25, 0xc8, 0x29,
         0xdc, 0xab, 0xf8, 0x94, 0x50, 0xfc, 0xa5, 0x3f, 0x9b, 0x37},
        {0x64, 0x94, 0x09, 0xcc, 0x06, 0x9f, 0x57, 0xfe, 0xac, 0x08,
         0x71, 0x2c, 0xb9, 0x60, 0x7a, 0x0c, 0x16, 0xd7, 0xa4, 0xd3},
        0x33e43ec, 0x33e07b6, 0x33aa870, 0x33af2e0, 0x33b32c0,
        0x33ade50, 0x33adfa0, 0x33adfe0, MatchKvApi59231c09,
    },
    // SteamRT64 previous build
    {
        {0x92, 0xe5, 0xae, 0xd0, 0x5c, 0x3e, 0x82, 0x89, 0x96, 0xe0,
         0xc7, 0xc9, 0x7a, 0x9b, 0x2a, 0xad, 0x41, 0x80, 0x2d, 0xf9},
        {0xa2, 0x9b, 0x84, 0x66, 0xe7, 0x2f, 0x38, 0x6c, 0x53, 0x5c,
         0xf9, 0x6e, 0x69, 0x7b, 0x8c, 0xc4, 0x09, 0x56, 0xe9, 0x68},
        0x3090d6c, 0x308d136, 0x3057cd0, 0x305e240, 0x3064460,
        0x305d8e0, 0x305da30, 0x305da70, MatchKvApi92e5aed0,
    },
};

struct BuildMatch {
    const char* file;
    uintptr_t base;
    const unsigned char* hash;
    bool (*checkText)(const dl_phdr_info&) = nullptr;
    bool found = false;
};

int MatchBuild(dl_phdr_info* info, size_t, void* opaque) {
    auto& match = *static_cast<BuildMatch*>(opaque);
    if (info->dlpi_addr != match.base || !info->dlpi_name) return 0;
    std::string_view path(info->dlpi_name);
    if (path.substr(path.rfind('/') + 1) != match.file) return 0;

    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        const auto& note = info->dlpi_phdr[i];
        if (note.p_type != PT_NOTE || note.p_memsz > 64 * 1024) continue;
        // Not every PT_NOTE is necessarily mapped. Only read notes backed by a
        // readable PT_LOAD from the same image.
        bool readable = false;
        for (ElfW(Half) j = 0; j < info->dlpi_phnum; ++j) {
            const auto& load = info->dlpi_phdr[j];
            if (load.p_type != PT_LOAD || !(load.p_flags & PF_R) || note.p_vaddr < load.p_vaddr)
                continue;
            const auto offset = note.p_vaddr - load.p_vaddr;
            if (offset <= load.p_filesz && note.p_memsz <= load.p_filesz - offset) {
                readable = true;
                break;
            }
        }
        if (!readable) continue;
        auto bytes = reinterpret_cast<const unsigned char*>(match.base + note.p_vaddr);
        size_t left = note.p_memsz;
        while (left >= sizeof(ElfW(Nhdr))) {
            ElfW(Nhdr) header;
            std::memcpy(&header, bytes, sizeof(header));
            bytes += sizeof(header);
            left -= sizeof(header);
            const size_t nameSize = (size_t(header.n_namesz) + 3) & ~size_t(3);
            const size_t descSize = (size_t(header.n_descsz) + 3) & ~size_t(3);
            if (nameSize > left || descSize > left - nameSize) break;
            if (header.n_type == NT_GNU_BUILD_ID && header.n_namesz == 4 &&
                header.n_descsz == kBuildIdLen && std::memcmp(bytes, "GNU", 4) == 0) {
                match.found = std::memcmp(bytes + nameSize, match.hash, kBuildIdLen) == 0 &&
                              (!match.checkText || match.checkText(*info));
                return 1;
            }
            bytes += nameSize + descSize;
            left -= nameSize + descSize;
        }
    }
    return 0;
}

const ClientProfile* ResolveClientProfile(uintptr_t base) noexcept {
    if (base <= kStopped) return nullptr;
    for (const auto& profile : kClientProfiles) {
        BuildMatch client{"steamclient.so", base, profile.clientBuild, profile.checkText};
        dl_iterate_phdr(MatchBuild, &client);
        if (client.found) return &profile;
    }
    return nullptr;
}

NativeShortcutUfs::Api BuildKvApi(uintptr_t base, const ClientProfile& profile) noexcept {
    NativeShortcutUfs::Api api;
    api.allocate = reinterpret_cast<decltype(api.allocate)>(base + profile.allocate);
    api.releaseRaw = reinterpret_cast<decltype(api.releaseRaw)>(base + profile.releaseRaw);
    api.nameNode = reinterpret_cast<decltype(api.nameNode)>(base + profile.nameNode);
    api.destroy = reinterpret_cast<decltype(api.destroy)>(base + profile.destroy);
    api.find = reinterpret_cast<decltype(api.find)>(base + profile.find);
    api.setString = reinterpret_cast<decltype(api.setString)>(base + profile.setString);
    api.setInt = reinterpret_cast<decltype(api.setInt)>(base + profile.setInt);
    api.setU64 = reinterpret_cast<decltype(api.setU64)>(base + profile.setU64);
    return api;
}
#endif

// A high-bit ID isn't sufficient to prove membership. Check the account's
// binary shortcuts.vdf, and only accept AppID fields directly inside an entry.
class ShortcutIndex {
    std::string_view bytes_;
    uint32_t wanted_;
    bool found_ = false;

    bool Take(size_t length) {
        if (length > bytes_.size()) return false;
        bytes_.remove_prefix(length);
        return true;
    }
    bool String(std::string_view& result) {
        const auto end = bytes_.find('\0');
        if (end == bytes_.npos) return false;
        result = bytes_.substr(0, end);
        return Take(end + 1);
    }
    enum Level { Top, Shortcuts, Entry, Other };
    bool Object(Level level, unsigned depth) {
        if (depth > 16) return false;
        while (!bytes_.empty()) {
            const unsigned char type = bytes_.front();
            Take(1);
            if (type == 8) return true;
            std::string_view key;
            if (!String(key)) return false;
            switch (type) {
            case 0: {
                const auto child = level == Top && key == "shortcuts" ? Shortcuts :
                                   level == Shortcuts ? Entry : Other;
                if (!Object(child, depth + 1)) return false;
                break;
            }
            case 1: {
                std::string_view ignored;
                if (!String(ignored)) return false;
                break;
            }
            case 2:
                if (bytes_.size() < 4) return false;
                if (level == Entry && key == "appid") {
                    uint32_t app = 0;
                    for (unsigned i = 0; i < 4; ++i)
                        app |= uint32_t(static_cast<unsigned char>(bytes_[i])) << (8 * i);
                    found_ |= app == wanted_;
                }
                Take(4);
                break;
            case 3: case 4: case 6:
                if (!Take(4)) return false;
                break;
            case 7: case 10:
                if (!Take(8)) return false;
                break;
            default:
                return false;
            }
        }
        return false;
    }
public:
    ShortcutIndex(std::string_view bytes, uint32_t wanted) : bytes_(bytes), wanted_(wanted) {}
    bool Contains() { return Object(Top, 0) && bytes_.empty() && found_; }
};

bool IsRegistered(uint32_t account, uint32_t app) {
    const auto root = CloudIntercept::GetSteamPath();
    if (root.empty()) return false;
    const auto path = std::filesystem::path(root) / "userdata" / std::to_string(account) / "config/shortcuts.vdf";
    struct File {
        int fd;
        ~File() { if (fd >= 0) close(fd); }
    } file{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    struct stat st{};
    if (file.fd < 0 || fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_size <= 0 || st.st_size > 8 * 1024 * 1024) return false;
    std::vector<char> data(st.st_size);
    for (size_t offset = 0; offset < data.size();) {
        const auto n = read(file.fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        offset += n;
    }
    char extra;
    return read(file.fd, &extra, 1) == 0 && ShortcutIndex({data.data(), data.size()}, app).Contains();
}

using NativeShortcutAccount::Session;

bool AccountMatches(uintptr_t client, Session session) noexcept {
    return g_client.load(std::memory_order_acquire) == client &&
           session.Account() == CloudIntercept::GetAccountId() && NativeShortcutAccount::Current(client, session);
}

Session Eligible(uintptr_t client, uint32_t account, uint32_t app, bool prepare = false,
                 AppSyncSettings::Purpose purpose = AppSyncSettings::Purpose::Sync) {
    if (client <= kStopped || !ShortcutSaveKey::IsShortcut(app) || !account ||
        account != CloudIntercept::GetAccountId() || AppSyncSettings::ShortcutSavePath(account, app, nullptr, purpose).empty() ||
        !CloudHooks::NativeShortcutTransportReady() || !IsRegistered(account, app)) return {};
    const auto session = NativeShortcutAccount::Read(client, prepare ? app : 0);
    if (session.Account() != account || !NativeShortcutPaths::Resolve(account, app) ||
        !AccountMatches(client, session)) return {};
    return session;
}

#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
bool ReadyForDetails(uint32_t app) noexcept {
    return CanShowProperties(CloudIntercept::GetAccountId(), app);
}

bool EligibleForPlay(uint32_t app) noexcept {
    try {
        const auto client = g_client.load(std::memory_order_acquire);
        return Eligible(client, CloudIntercept::GetAccountId(), app).Account() != 0;
    } catch (...) {
        return false;
    }
}
#endif

} // namespace

static NativeShortcutUfs::Api ResolveKvApi(uintptr_t base) noexcept {
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    const auto* profile = ResolveClientProfile(base);
    return profile ? BuildKvApi(base, *profile) : NativeShortcutUfs::Api{};
#else
    (void)base;
    return {};
#endif
}

bool PublishHooks(uintptr_t steamclientBase, uintptr_t steamuiBase) noexcept {
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    if (steamclientBase <= kStopped || steamuiBase <= kStopped || steamclientBase == steamuiBase) return false;
    const std::lock_guard lock(g_publication);
    if (g_client.load(std::memory_order_acquire) != 0) return false;
    const auto* profile = ResolveClientProfile(steamclientBase);
    if (!profile) return false;
    const auto api = BuildKvApi(steamclientBase, *profile);
    if (!api) return false;
    BuildMatch ui{"steamui.so", steamuiBase, profile->uiBuild};
    dl_iterate_phdr(MatchBuild, &ui);
    if (!ui.found || !CloudHooks::NativeShortcutTransportReady()) return false;
    const auto bind = MetadataBridge();
    if (!bind || !PinImage(reinterpret_cast<const void*>(steamclientBase), steamclientBase) ||
        !PinImage(reinterpret_cast<const void*>(steamuiBase), steamuiBase) ||
        !PinImage(reinterpret_cast<const void*>(&PublishHooks)) ||
        !NativeShortcutAccount::Install(steamclientBase, [](uint32_t app) noexcept { BorrowUfs(app); })) return false;
    const auto session = NativeShortcutAccount::Read(steamclientBase);
    if (!session.Account() || session.Account() != CloudIntercept::GetAccountId()) {
        static const char* previous = nullptr;
        const char* state = NativeShortcutAccount::State();
        if (state != previous) LOG("[ShortcutCloud] Waiting for matching Steam session: %s", state);
        previous = state;
        return false;
    }
    const auto borrow = [](uint32_t app) noexcept -> const void* { return BorrowUfs(app); };
    const auto quota = [](uint32_t app, uint32_t section, const char* key, uint64_t* out) noexcept {
        return key && out && ReadQuota(app, section, key, *out);
    };
    if (!bind(steamclientBase, borrow, quota)) return false;
    if (!NativeShortcutAccount::Current(steamclientBase, session) || !CloudHooks::NativeShortcutTransportReady() ||
        !NativeShortcutLaunch::Install(steamuiBase, EligibleForPlay, ReadyForDetails)) {
        bind(steamclientBase, nullptr, nullptr);
        return false;
    }
    g_bound = bind;
    g_kv = api;
    g_client.store(steamclientBase, std::memory_order_release);
    LOG("[ShortcutCloud] Native Steam metadata and Play integration active");
    return true;
#else
    (void)steamclientBase;
    (void)steamuiBase;
    return false;
#endif
}

bool TryActivate() noexcept {
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    const auto client = g_client.load(std::memory_order_acquire);
    if (client != 0) return client > kStopped;
    if (!CloudHooks::NativeShortcutTransportReady()) return false;

    Bases bases;
    dl_iterate_phdr(FindBases, &bases);
    if (!bases.ambiguous && bases.client && bases.ui)
        PublishHooks(bases.client, bases.ui);
    return g_client.load(std::memory_order_acquire) > kStopped;
#else
    return false;
#endif
}

bool HasPublishedRules() noexcept {
    return g_rulePublished.load(std::memory_order_acquire);
}

void Stop() noexcept {
    const std::lock_guard lock(g_publication);
    const auto base = g_client.exchange(kStopped, std::memory_order_acq_rel);
    (void)base;
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    if (base > kStopped && g_bound) g_bound(base, nullptr, nullptr);
#endif
    NativeShortcutAccount::Stop();
    NativeShortcutLaunch::Stop();
    // Any borrower that passed the last account check must finish publishing
    // before teardown decides whether to retain the transport guards.
    if (base > kStopped) {
        const std::lock_guard wait(Rules().mutex);
    }
}

ShortcutAccess::Grant Authorize(uint32_t account, uint32_t app) noexcept {
    try {
        const auto client = g_client.load(std::memory_order_acquire);
        if (client <= kStopped || !account || !ShortcutSaveKey::IsShortcut(app)) return {};
        auto& rules = Rules();
        const auto key = (uint64_t(account) << 32) | app;
        bool missing;
        {
            const std::lock_guard lock(rules.mutex);
            missing = !rules.entries.contains(key);
        }
        // A cold Properties view can precede Steam's first UFS query. Only
        // the engine dispatcher may construct the native object, never CEF.
        const auto session = Eligible(client, account, app, missing);
        const auto cfg = AppSyncSettings::ReadShortcutConfig(account, app);
        if (!session.Account() || !cfg) return {};
        ShortcutAccess::Grant grant{session.token, account, app, cfg.revision, cfg.cloudAppId};
        const std::lock_guard lock(rules.mutex);
        if (rules.entries.contains(key) && AccountMatches(client, session)) return grant;
    } catch (...) {}
    return {};
}

bool CanShowProperties(uint32_t account, uint32_t app) noexcept {
    try {
        if (!AppSyncSettings::ShortcutSavePath(account, app).empty()) return Authorize(account, app).token != 0;
        const auto client = g_client.load(std::memory_order_acquire);
        return Eligible(client, account, app, false, AppSyncSettings::Purpose::Properties).Account() != 0;
    } catch (...) {
        return false;
    }
}

bool StillAuthorized(const ShortcutAccess::Grant& grant) noexcept {
    try {
        const auto client = g_client.load(std::memory_order_acquire);
        const Session session{grant.token};
        const auto cfg = AppSyncSettings::ReadShortcutConfig(grant.account, grant.app);
        return grant.account == session.Account() && AccountMatches(client, session) &&
               CloudHooks::NativeShortcutTransportReady() && IsRegistered(grant.account, grant.app) &&
               static_cast<bool>(NativeShortcutPaths::Resolve(grant.account, grant.app)) &&
               cfg && cfg.revision == grant.revision && cfg.cloudAppId == grant.CloudApp() &&
               AccountMatches(client, session);
    } catch (...) {
        return false;
    }
}

void* BorrowUfs(uint32_t app) noexcept {
    try {
        const auto client = g_client.load(std::memory_order_acquire);
        const auto account = CloudIntercept::GetAccountId();
        const auto session = Eligible(client, account, app);

        if (!session.Account()) return nullptr;
        auto& rules = Rules();
        const std::lock_guard lock(rules.mutex);
        if (!AccountMatches(client, session)) return nullptr;
        const uint64_t key = (uint64_t(account) << 32) | app;
        if (const auto found = rules.entries.find(key); found != rules.entries.end()) return found->second;
        if (rules.entries.size() >= 4096) return nullptr;
        const auto location = NativeShortcutPaths::Resolve(account, app);
        if (!location) return nullptr;
        const auto entry = rules.entries.emplace(key, nullptr).first;
        auto* node = NativeShortcutUfs::BuildRule(g_kv, account, app, location);
        if (!node || !AccountMatches(client, session)) {
            rules.entries.erase(entry);
            if (node) g_kv.destroy(node);
            return nullptr;
        }
        entry->second = node;
        g_rulePublished.store(true, std::memory_order_release);
        LOG("[ShortcutCloud] Native UFS rule ready for app %u (direct root %s)", app, location.root.c_str());
        return node;
    } catch (...) {
        return nullptr;
    }
}

bool ReadQuota(uint32_t app, uint32_t section, std::string_view key, uint64_t& value) noexcept {

    const auto quota = NativeShortcutUfs::QuotaFor(section, key);
    if (!quota || !BorrowUfs(app)) return false;
    value = *quota;
    return true;
}

} // namespace NativeShortcutCloud

namespace NativeShortcutUfs {
Api ResolveApi(uintptr_t steamclientBase) noexcept {
    return NativeShortcutCloud::ResolveKvApi(steamclientBase);
}
} // namespace NativeShortcutUfs
