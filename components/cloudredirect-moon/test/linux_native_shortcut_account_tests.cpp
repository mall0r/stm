#include "../src/platform/linux/native_shortcut_account.cpp"
#include "../src/platform/linux/init_stop.h"

#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace NativeShortcutAccount;

static void Check(bool pass, const char* name) {
    if (!pass) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        std::exit(1);
    }
}

#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
namespace {
constexpr const Profile& kTestProfile = kProfiles[0];
constexpr uint64_t account = 0x011000010000004d;
uint64_t steamId = account;
bool loggedOn = true;
uintptr_t user[kTestProfile.userInterface / sizeof(uintptr_t) + 1]{};
unsigned samples = 0, frames = 0;
uint32_t prepared = 0;

void BindLeaf(uintptr_t address, auto function) {
    // endbr64; movabs rax, function; jmp rax. Use the real Sample ABI on a fake image.
    unsigned char code[] = {0xf3, 0x0f, 0x1e, 0xfa, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0};
    const auto target = reinterpret_cast<uintptr_t>(function);
    std::memcpy(code + 6, &target, sizeof(target));
    std::memcpy(reinterpret_cast<void*>(address), code, sizeof(code));
    Check(mprotect(reinterpret_cast<void*>(address & ~uintptr_t(4095)), 4096, PROT_READ | PROT_EXEC) == 0,
          "seal fake leaf page");
}

void WaitForTicket(uint64_t ticket) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (g_request.load() < ticket && std::chrono::steady_clock::now() < until) usleep(500);
    Check(g_request.load() == ticket, "worker posted a new ticket");
}

Session ReadDuringOwnerWait(uintptr_t base, WaitPump pump, uint32_t prepareApp = 0) {
    const auto next = g_request.load() + 1;
    Session result;
    std::thread reader([&] {
        Check(!GetOwnerWaitPump(), "off-thread caller has no pump");
        result = Read(base, prepareApp);
    });
    WaitForTicket(next);
    if (pump) pump();
    reader.join(); // No normal frame until the read has finished.
    return result;
}

void CheckStartupLogin(uintptr_t base, WaitPump pump) {
    using namespace LinuxInitStop;
    StopSignal stop;
    const auto firstTicket = g_request.load() + 1;
    const auto initialFrames = frames;
    loggedOn = false;
    PollOutcome outcome{};
    std::thread init([&] {
        outcome = PollShortcutLogin(stop, [&] { return Read(base).Account() == 77; });
    });
    // No stats tick or normal frame while the owner waits for startup manifests.
    WaitForTicket(firstTicket);
    pump();
    WaitForTicket(firstTicket + 1);
    steamId = account + 1;
    loggedOn = true;
    pump();
    WaitForTicket(firstTicket + 2);
    steamId = account;
    pump();
    init.join();
    Check(outcome == PollOutcome::Ready && frames == initialFrames && prepared == 0,
          "a fresh matching login unblocks startup independently of the stats worker");
    stop.Request();
    Check(PollShortcutLogin(stop, [] { return true; }) == PollOutcome::Stopped,
          "shutdown blocks even the first activation attempt");
}

void CheckSmallMappingRejected() {
    auto* tiny = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Check(tiny != MAP_FAILED, "map tiny region");
    Check(MatchProfile(reinterpret_cast<uintptr_t>(tiny)) == nullptr,
          "MatchProfile safely skips unreadable higher profile RVAs");
    munmap(tiny, 4096);
}

void CheckOwnerWait() {
    CheckSmallMappingRejected();
    constexpr size_t imageSize = kTestProfile.engineSingleton + sizeof(uintptr_t);
    auto* image = mmap(nullptr, imageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Check(image != MAP_FAILED, "map fake client image");
    const auto base = reinterpret_cast<uintptr_t>(image);
    uintptr_t engine[kTestProfile.globalUserHandleOff / sizeof(uintptr_t) + 1]{};
    engine[0] = base + kTestProfile.engineTable;
    engine[kTestProfile.globalUserHandleOff / sizeof(uintptr_t)] = 2;
    user[kTestProfile.userInterface / sizeof(uintptr_t)] = base + kTestProfile.userTable;
    const auto singleton = reinterpret_cast<uintptr_t>(engine);
    std::memcpy(reinterpret_cast<void*>(base + kTestProfile.engineSingleton), &singleton, sizeof(singleton));
    BindLeaf(base + kTestProfile.globalUser, +[](void*) -> void* { ++samples; return user; });
    BindLeaf(base + kTestProfile.loggedOn, +[](const void*) { return loggedOn; });
    BindLeaf(base + kTestProfile.steamId, +[](const void*) { return steamId; });
    g_profile.store(&kTestProfile);
    g_original.store(+[](void*) { ++frames; return true; });
    g_prepare = +[](uint32_t app) noexcept { prepared = app; };
    g_base.store(base);

    Check(!GetOwnerWaitPump(), "no owner before a frame");
    Check(!Observe(0, account).Account() && !Observe(2, 0).Account() &&
          !Observe(2, 0x0110000100000000).Account() && !Observe(2, 0x011000020000004d).Account(),
          "reject missing, zero and non-desktop users");
    Check(RunFrame(engine), "establish engine owner");
    const auto pump = GetOwnerWaitPump();
    Check(pump != nullptr, "engine owner has a wait pump at startup");
    CheckStartupLogin(base, pump);
    const auto first = Read(base);
    Check(pump && first.Account() == 77 && Current(base, first) && !Current(base + 4096, first),
          "only the current engine owner has a pump");
    const auto before = samples;
    pump();
    Check(samples == before, "no sampling without a pending ticket");
    Check(!ReadDuringOwnerWait(base, nullptr).Account() && Current(base, first),
          "without a pump a stalled owner never serves an old observation");

    constexpr uint32_t coldApp = 0xf0000001;
    const auto worker = ReadDuringOwnerWait(base, pump, coldApp);
    Check(worker.token == first.token && samples == before + 1, "busy owner serves a fresh sample without changing session");
    Check(frames == 1 && prepared == 0 && g_prepareApp.load() == coldApp, "pump never runs frames or prepares a cold rule");
    Check(RunFrame(engine) && prepared == coldApp && !g_prepareApp.load(), "normal frame prepares the deferred rule");

    steamId = account + 1;
    const auto other = ReadDuringOwnerWait(base, pump);
    Check(other.Account() == 78 && ObservedAccount() == 78 && !Current(base, worker), "fresh mismatch does not authorize the previous account");
    loggedOn = false;
    Check(!ReadDuringOwnerWait(base, pump).Account() && !ObservedAccount() && !Current(base, other), "logout denies the read and revokes the session");
    loggedOn = true;
    steamId = account;
    const auto reconnect = ReadDuringOwnerWait(base, pump);
    Check(reconnect.Account() == 77 && reconnect.token != first.token && !Current(base, worker),
          "same user reconnect is a new session");
    engine[kTestProfile.globalUserHandleOff / sizeof(uintptr_t)] = 3;
    const auto replacement = ReadDuringOwnerWait(base, pump);
    Check(!Current(base, reconnect) && Current(base, replacement), "new global handle revokes the old one");
    engine[0] = 0;
    Check(!ReadDuringOwnerWait(base, pump).Account() && !Current(base, replacement), "unexpected engine fails closed");

    Session delayed;
    const auto pending = g_request.load() + 1;
    std::thread stopped([&] { delayed = Read(base); });
    WaitForTicket(pending);
    g_base.store(kStopped);
    pump();
    Check(!GetOwnerWaitPump() && g_serviced.load() < pending, "stopped owner cannot service pending reads");
    g_serviced.store(pending);
    stopped.join();
    Check(!delayed.Account() && !Current(base, Observe(3, account)) && !Install(base), "no delayed result or same-base reuse after stop");
    munmap(image, imageSize);
}
} // namespace
#endif

int main() {
    constexpr uintptr_t base = 0x12340000;
    Check(!Read(base).Account() && !ObservedAccount() && !Current(base, {}) && !GetOwnerWaitPump(), "no account source");
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    CheckOwnerWait();
#else
    Check(!Install(base), "unsupported architecture");
#endif
    Stop();
    std::puts("Native shortcut account: PASS");
}
