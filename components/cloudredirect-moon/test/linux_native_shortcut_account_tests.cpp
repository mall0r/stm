#include "../src/platform/linux/native_shortcut_account.cpp"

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

int main() {
    constexpr uintptr_t base = 0x12340000;
    Check(!Read(base).Account() && !Current(base, {}), "no account source");
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    constexpr uint64_t account = 0x011000010000004d;
    g_base.store(base);
    Check(!Observe(0, account).Account() && !Observe(2, 0).Account() &&
          !Observe(2, 0x0110000100000000).Account() && !Observe(2, 0x011000020000004d).Account(),
          "reject missing, zero and non-desktop users");
    const auto first = Observe(2, account);
    Check(first.Account() == 77 && Current(base, first) && !Current(base + 4096, first), "match current image only");
    Check(Observe(2, account).token == first.token, "same session across ticks");
    Check(!Read(base).Account(), "a stalled engine never serves an old observation");
    const auto next = g_request.load() + 1;
    Session worker;
    std::thread reader([&] { worker = Read(base); });
    while (g_request.load() < next) std::this_thread::yield();
    g_serviced.store(next, std::memory_order_release);
    reader.join();
    Check(worker.token == first.token, "fresh engine reply serves waiting worker");
    Observe(0, 0);
    Check(!Current(base, worker), "disconnect revokes permits");
    auto reconnect = Observe(2, account);
    Check(reconnect.token != first.token && !Current(base, worker), "same user reconnect is a new session");
    auto replacement = Observe(3, account);
    Check(!Current(base, reconnect) && Current(base, replacement), "new global handle revokes the old one");
    auto other = Observe(3, account + 1);
    Check(!Current(base, replacement) && other.Account() == 78, "account switch");
    const auto pending = g_request.load() + 1;
    std::thread stopped([&] { worker = Read(base); });
    while (g_request.load() < pending) std::this_thread::yield();
    g_base.store(kStopped);
    g_serviced.store(pending);
    stopped.join();
    Check(!worker.Account() && !Current(base, Observe(3, account)) && !Install(base), "no delayed result or same-base reuse after stop");
#else
    Check(!Install(base), "unsupported architecture");
#endif
    Stop();
    std::puts("Native shortcut account: PASS");
}
