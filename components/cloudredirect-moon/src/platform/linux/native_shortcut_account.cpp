#include "native_shortcut_account.h"

#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
#include "mapped_scan.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace NativeShortcutAccount {
namespace {

// Native AutoCloud runs on the same dispatcher, but between BMainLoop calls.
// Resolve the engine afresh there, from precisely the singleton used by the
// original UFS lookup. Never retain a CUser.
struct Profile {
    uintptr_t engineSingleton;
    uintptr_t engineTypeInfo;
    uintptr_t engineTable;
    uintptr_t frameSlot;
    uintptr_t frame;
    uintptr_t globalUser;
    uintptr_t globalUserHandleOff;
    uintptr_t userTable;
    uintptr_t userInterface;
    uintptr_t loggedOn;
    uintptr_t steamId;
};

constexpr Profile kProfiles[] = {
    // SteamRT64 59231c09 (Dec 16, 2026)
    {
        0x36d1390, 0x34ffc08, 0x3500538, 0x35005c8, 0x19a3580,
        0x198a290, 0x1190, 0x3507700, 0x2080, 0x12d2c70, 0x157ee40,
    },
    // SteamRT64 92e5aed0 (previous build)
    {
        0x332d190, 0x31aaf78, 0x31ab8a0, 0x31ab930, 0x185fa90,
        0x1846f30, 0x1120, 0x31b2968, 0x1f90, 0x11a2ef0, 0x1446880,
    },
};

constexpr uintptr_t kStopped = 1;
using Frame = bool (*)(void*);
using GlobalUser = void* (*)(void*);
using LoggedOn = bool (*)(const void*);
using SteamId = uint64_t (*)(const void*);

constinit std::atomic<uintptr_t> g_base{};
constinit std::atomic<const Profile*> g_profile{nullptr};
constinit std::atomic<Frame> g_original{};
void (*g_prepare)(uint32_t) noexcept = nullptr;
constinit std::atomic<uint32_t> g_prepareApp{};
constinit std::atomic<pid_t> g_owner{};
thread_local bool t_dispatcher = false;
constinit std::atomic<const char*> g_state{"no engine frame"};

// Only the engine thread samples native state. Off-thread readers must see
// a response to their own ticket, not merely a recent heartbeat.
constinit std::atomic<uint64_t> g_request{}, g_serviced{}, g_session{};
uint32_t g_handle = 0;

uintptr_t Load(uintptr_t address) noexcept {
    return __atomic_load_n(reinterpret_cast<const uintptr_t*>(address), __ATOMIC_ACQUIRE);
}

Session Observe(uint32_t handle, uint64_t id) noexcept {
    uint32_t account = handle && (id >> 32) == 0x01100001u ? static_cast<uint32_t>(id) : 0;
    if (!account) handle = 0;
    Session session{g_session.load(std::memory_order_relaxed)};
    if (handle != g_handle || account != session.Account()) {
        g_handle = handle;
        session.token = ((session.token >> 32) + 1) << 32 | account;
        g_session.store(session.token, std::memory_order_release);
    }
    return session;
}

Session Sample(uintptr_t base, const Profile& profile, void* engine) noexcept {
    const auto object = reinterpret_cast<uintptr_t>(engine);
    if (!object || object != Load(base + profile.engineSingleton) || Load(object) != base + profile.engineTable) {
        g_state.store("unexpected engine interface", std::memory_order_relaxed);
        return Observe(0, 0);
    }
    uint32_t handle;
    std::memcpy(&handle, reinterpret_cast<const void*>(object + profile.globalUserHandleOff), sizeof(handle));
    if (!handle) {
        g_state.store("no global user", std::memory_order_relaxed);
        return Observe(0, 0);
    }
    const auto user = reinterpret_cast<uintptr_t>(reinterpret_cast<GlobalUser>(base + profile.globalUser)(engine));
    if (!user || Load(user + profile.userInterface) != base + profile.userTable) {
        g_state.store("unexpected global user interface", std::memory_order_relaxed);
        return Observe(0, 0);
    }
    // These exact leaf functions do not dispatch through the per-game
    // IClientUser overrides and cannot pump IPC or yield to another frame.
    const auto* iface = reinterpret_cast<const void*>(user + profile.userInterface);
    if (!reinterpret_cast<LoggedOn>(base + profile.loggedOn)(iface)) {
        g_state.store("global user offline", std::memory_order_relaxed);
        return Observe(0, 0);
    }
    g_state.store("global user logged on", std::memory_order_relaxed);
    return Observe(handle, reinterpret_cast<SteamId>(base + profile.steamId)(iface));
}

void Reply(uintptr_t base, const Profile& profile, void* engine) noexcept {
    const auto ticket = g_request.load(std::memory_order_acquire);
    const auto session = Sample(base, profile, engine);
    if (const auto app = g_prepareApp.exchange(0, std::memory_order_acq_rel); app && session.Account() && g_prepare)
        g_prepare(app);
    g_serviced.store(ticket, std::memory_order_release);
}

void PumpPendingReads() noexcept {
    if (!t_dispatcher) return;
    const auto base = g_base.load(std::memory_order_acquire);
    const auto* profile = g_profile.load(std::memory_order_acquire);
    if (base <= kStopped || !profile) return;
    const auto ticket = g_request.load(std::memory_order_acquire);
    if (ticket <= g_serviced.load(std::memory_order_relaxed)) return;
    Sample(base, *profile, reinterpret_cast<void*>(Load(base + profile->engineSingleton)));
    // An account reply is not rule publication. Leave g_prepareApp for RunFrame.
    g_serviced.store(ticket, std::memory_order_release);
}

bool RunFrame(void* engine) {
    const auto original = g_original.load(std::memory_order_acquire);
    const auto base = g_base.load(std::memory_order_acquire);
    const auto* profile = g_profile.load(std::memory_order_acquire);
    if (base <= kStopped || !profile) return original(engine);
    if (!t_dispatcher) {
        pid_t owner = 0;
        if (!g_owner.compare_exchange_strong(owner, gettid())) {
            // A second dispatcher (even a reused TID) invalidates this ABI.
            g_base.store(kStopped, std::memory_order_release);
            return original(engine);
        }
        t_dispatcher = true;
    }
    Reply(base, *profile, engine);
    const bool result = original(engine);
    if (g_base.load(std::memory_order_acquire) == base) Reply(base, *profile, engine);
    return result;
}

bool SetSlot(uintptr_t base, const Profile& profile, uintptr_t expected, uintptr_t desired) noexcept {
    auto* slot = reinterpret_cast<uintptr_t*>(base + profile.frameSlot);
    auto* page = reinterpret_cast<void*>((base + profile.frameSlot) & ~uintptr_t(4095));
    if (mprotect(page, 4096, PROT_READ | PROT_WRITE) != 0) return false;
    const auto previous = expected;
    const bool changed = __atomic_compare_exchange_n(slot, &expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (mprotect(page, 4096, PROT_READ) == 0) return changed;
    if (changed) __atomic_compare_exchange_n(slot, &desired, previous, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    mprotect(page, 4096, PROT_READ);
    return false;
}

const Profile* MatchProfile(uintptr_t base) noexcept {
    for (const auto& profile : kProfiles) {
        if (profile.engineTable < 16 || profile.userTable < 16) continue;
        if (!MappedScan::IsReadable(base + profile.engineTable - 16, 16) ||
            !MappedScan::IsReadable(base + profile.userTable - 16, 8) ||
            !MappedScan::IsReadable(base + profile.frameSlot, 8)) continue;
        if (Load(base + profile.engineTable - 16) == 0 &&
            Load(base + profile.engineTable - 8) == base + profile.engineTypeInfo &&
            Load(base + profile.userTable - 16) == uintptr_t(0) - profile.userInterface &&
            Load(base + profile.frameSlot) == base + profile.frame)
            return &profile;
    }
    return nullptr;
}

} // namespace

const char* State() noexcept { return g_state.load(std::memory_order_relaxed); }

bool Install(uintptr_t base, void (*prepare)(uint32_t) noexcept) noexcept {
    if (base <= kStopped || base % 4096 || sysconf(_SC_PAGESIZE) != 4096) return false;
    const auto installed = g_base.load(std::memory_order_acquire);
    if (installed) {
        const auto* profile = g_profile.load(std::memory_order_acquire);
        return installed == base && profile &&
               Load(base + profile->frameSlot) == reinterpret_cast<uintptr_t>(&RunFrame);
    }
    const auto* matched = MatchProfile(base);
    if (!matched) return false;
    g_prepare = prepare;
    g_profile.store(matched, std::memory_order_release);
    g_original.store(reinterpret_cast<Frame>(base + matched->frame), std::memory_order_release);
    if (!SetSlot(base, *matched, base + matched->frame, reinterpret_cast<uintptr_t>(&RunFrame))) return false;
    g_base.store(base, std::memory_order_release);
    return true;
}

void Stop() noexcept {
    const auto base = g_base.exchange(kStopped, std::memory_order_acq_rel);
    const auto* profile = g_profile.load(std::memory_order_acquire);
    if (base > kStopped && profile)
        SetSlot(base, *profile, reinterpret_cast<uintptr_t>(&RunFrame), base + profile->frame);
}

Session Read(uintptr_t base, uint32_t prepareApp) noexcept {
    if (base <= kStopped || g_base.load(std::memory_order_acquire) != base) return {};
    const auto* profile = g_profile.load(std::memory_order_acquire);
    if (!profile) return {};
    Session result;
    if (t_dispatcher) {
        result = Sample(base, *profile, reinterpret_cast<void*>(Load(base + profile->engineSingleton)));
        if (prepareApp && result.Account() && g_prepare) g_prepare(prepareApp);
    } else {
        if (prepareApp) g_prepareApp.store(prepareApp, std::memory_order_release);
        const auto ticket = g_request.fetch_add(1, std::memory_order_acq_rel) + 1;
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + milliseconds(150);
        while (g_serviced.load(std::memory_order_acquire) < ticket) {
            if (g_base.load(std::memory_order_acquire) != base || steady_clock::now() >= deadline) return {};
            usleep(500);
        }
        if (steady_clock::now() >= deadline) return {};
        result.token = g_session.load(std::memory_order_acquire);
    }
    return Current(base, result) ? result : Session{};
}

bool Current(uintptr_t base, Session session) noexcept {
    return session.Account() && base > kStopped && g_base.load(std::memory_order_acquire) == base &&
           g_session.load(std::memory_order_acquire) == session.token;
}

uint32_t ObservedAccount() noexcept {
    if (g_base.load(std::memory_order_acquire) <= kStopped) return 0;
    return Session{g_session.load(std::memory_order_acquire)}.Account();
}

WaitPump GetOwnerWaitPump() noexcept {
    return t_dispatcher && g_base.load(std::memory_order_acquire) > kStopped ? PumpPendingReads : nullptr;
}

} // namespace NativeShortcutAccount
#else
namespace NativeShortcutAccount {
const char* State() noexcept { return "unsupported"; }
bool Install(uintptr_t, void (*)(uint32_t) noexcept) noexcept { return false; }
void Stop() noexcept {}
Session Read(uintptr_t, uint32_t) noexcept { return {}; }
bool Current(uintptr_t, Session) noexcept { return false; }
uint32_t ObservedAccount() noexcept { return 0; }
WaitPump GetOwnerWaitPump() noexcept { return nullptr; }
} // namespace NativeShortcutAccount
#endif
