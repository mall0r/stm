#include "native_shortcut_account.h"

#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
#include <atomic>
#include <chrono>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace NativeShortcutAccount {
namespace {

// SteamRT64 92e5aed0. Native AutoCloud runs on the same dispatcher, but
// between BMainLoop calls. Resolve the engine afresh there, from precisely
// the singleton used by the original UFS lookup. Never retain a CUser.
constexpr uintptr_t kEngineSingleton = 0x332d190;
constexpr uintptr_t kEngineTable = 0x31ab8a0;
constexpr uintptr_t kFrameSlot = 0x31ab930;
constexpr uintptr_t kFrame = 0x185fa90;
constexpr uintptr_t kGlobalUser = 0x1846f30;
constexpr uintptr_t kUserTable = 0x31b2968;
constexpr uintptr_t kUserInterface = 0x1f90;
constexpr uintptr_t kLoggedOn = 0x11a2ef0;
constexpr uintptr_t kSteamId = 0x1446880;
constexpr uintptr_t kStopped = 1;
using Frame = bool (*)(void*);
using GlobalUser = void* (*)(void*);
using LoggedOn = bool (*)(const void*);
using SteamId = uint64_t (*)(const void*);

constinit std::atomic<uintptr_t> g_base{};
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

Session Sample(uintptr_t base, void* engine) noexcept {
    const auto object = reinterpret_cast<uintptr_t>(engine);
    if (!object || object != Load(base + kEngineSingleton) || Load(object) != base + kEngineTable) {
        g_state.store("unexpected engine interface", std::memory_order_relaxed);
        return Observe(0, 0);
    }
    uint32_t handle;
    std::memcpy(&handle, reinterpret_cast<const void*>(object + 0x1120), sizeof(handle));
    if (!handle) {
        g_state.store("no global user", std::memory_order_relaxed);
        return Observe(0, 0);
    }
    const auto user = reinterpret_cast<uintptr_t>(reinterpret_cast<GlobalUser>(base + kGlobalUser)(engine));
    if (!user || Load(user + kUserInterface) != base + kUserTable) {
        g_state.store("unexpected global user interface", std::memory_order_relaxed);
        return Observe(0, 0);
    }
    // These exact leaf functions do not dispatch through the per-game
    // IClientUser overrides and cannot pump IPC or yield to another frame.
    const auto* iface = reinterpret_cast<const void*>(user + kUserInterface);
    if (!reinterpret_cast<LoggedOn>(base + kLoggedOn)(iface)) {
        g_state.store("global user offline", std::memory_order_relaxed);
        return Observe(0, 0);
    }
    g_state.store("global user logged on", std::memory_order_relaxed);
    return Observe(handle, reinterpret_cast<SteamId>(base + kSteamId)(iface));
}

void Reply(uintptr_t base, void* engine) noexcept {
    const auto ticket = g_request.load(std::memory_order_acquire);
    const auto session = Sample(base, engine);
    if (const auto app = g_prepareApp.exchange(0, std::memory_order_acq_rel); app && session.Account() && g_prepare)
        g_prepare(app);
    g_serviced.store(ticket, std::memory_order_release);
}

void PumpPendingReads() noexcept {
    if (!t_dispatcher) return;
    const auto base = g_base.load(std::memory_order_acquire);
    if (base <= kStopped) return;
    const auto ticket = g_request.load(std::memory_order_acquire);
    if (ticket <= g_serviced.load(std::memory_order_relaxed)) return;
    Sample(base, reinterpret_cast<void*>(Load(base + kEngineSingleton)));
    // An account reply is not rule publication. Leave g_prepareApp for RunFrame.
    g_serviced.store(ticket, std::memory_order_release);
}

bool RunFrame(void* engine) {
    const auto original = g_original.load(std::memory_order_acquire);
    const auto base = g_base.load(std::memory_order_acquire);
    if (base <= kStopped) return original(engine);
    if (!t_dispatcher) {
        pid_t owner = 0;
        if (!g_owner.compare_exchange_strong(owner, gettid())) {
            // A second dispatcher (even a reused TID) invalidates this ABI.
            g_base.store(kStopped, std::memory_order_release);
            return original(engine);
        }
        t_dispatcher = true;
    }
    Reply(base, engine);
    const bool result = original(engine);
    if (g_base.load(std::memory_order_acquire) == base) Reply(base, engine);
    return result;
}

bool SetSlot(uintptr_t base, uintptr_t expected, uintptr_t desired) noexcept {
    auto* slot = reinterpret_cast<uintptr_t*>(base + kFrameSlot);
    auto* page = reinterpret_cast<void*>((base + kFrameSlot) & ~uintptr_t(4095));
    if (mprotect(page, 4096, PROT_READ | PROT_WRITE) != 0) return false;
    const auto previous = expected;
    const bool changed = __atomic_compare_exchange_n(slot, &expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (mprotect(page, 4096, PROT_READ) == 0) return changed;
    if (changed) __atomic_compare_exchange_n(slot, &desired, previous, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    mprotect(page, 4096, PROT_READ);
    return false;
}

} // namespace

const char* State() noexcept { return g_state.load(std::memory_order_relaxed); }

bool Install(uintptr_t base, void (*prepare)(uint32_t) noexcept) noexcept {
    if (base <= kStopped || base % 4096 || sysconf(_SC_PAGESIZE) != 4096) return false;
    const auto installed = g_base.load(std::memory_order_acquire);
    if (installed) return installed == base && Load(base + kFrameSlot) == reinterpret_cast<uintptr_t>(&RunFrame);
    if (Load(base + kEngineTable - 16) || Load(base + kEngineTable - 8) != base + 0x31aaf78 ||
        Load(base + kUserTable - 16) != uintptr_t(0) - kUserInterface ||
        Load(base + kFrameSlot) != base + kFrame) return false;
    g_prepare = prepare;
    g_original.store(reinterpret_cast<Frame>(base + kFrame), std::memory_order_release);
    if (!SetSlot(base, base + kFrame, reinterpret_cast<uintptr_t>(&RunFrame))) return false;
    g_base.store(base, std::memory_order_release);
    return true;
}

void Stop() noexcept {
    const auto base = g_base.exchange(kStopped, std::memory_order_acq_rel);
    if (base > kStopped) SetSlot(base, reinterpret_cast<uintptr_t>(&RunFrame), base + kFrame);
}

Session Read(uintptr_t base, uint32_t prepareApp) noexcept {
    if (base <= kStopped || g_base.load(std::memory_order_acquire) != base) return {};
    Session result;
    if (t_dispatcher) {
        result = Sample(base, reinterpret_cast<void*>(Load(base + kEngineSingleton)));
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
WaitPump GetOwnerWaitPump() noexcept { return nullptr; }
} // namespace NativeShortcutAccount
#endif
