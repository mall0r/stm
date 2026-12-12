#include "cloud_hooks.h"
#include "rpc_handlers.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include "cloud_storage.h"
#include "http_server.h"

extern "C" int hook_BYieldingSend(void*, const char*, void*, void*, int*);
extern "C" int hook_NotificationDirect(void*, const char*, void*, int*);
extern "C" int hook_SyncSend2(void*, const char*, void*, unsigned, void*, int*);

namespace {
int calls = 0;
int Yield(void*, const char*, void*, void*, int*) { ++calls; return 1; }
int Notify(void*, const char*, void*, int*) { ++calls; return 1; }
int Raw(void*, const char*, void*, unsigned, void*, int*) { ++calls; return 1; }

void Send(const char* method) {
    int flags[4]{};
    unsigned char roaming[] = {8, 7};
    unsigned char malformed[] = {0x80};
    hook_BYieldingSend(nullptr, method, nullptr, nullptr, flags);
    hook_NotificationDirect(nullptr, method, nullptr, flags);
    hook_SyncSend2(nullptr, method, nullptr, 0, nullptr, flags);
    hook_SyncSend2(nullptr, method, malformed, sizeof(malformed), nullptr, flags);
    hook_SyncSend2(nullptr, method, roaming, sizeof(roaming), nullptr, flags);
}

void Verify() {
    using namespace CloudIntercept;
    calls = 0;
    Send(nullptr);
    for (const auto* name : {"", "Cloud.Unknown#99", "CloudClient.Update#1", "cloud.future#2",
                             RPC_GET_CHANGELIST, RPC_BEGIN_UPLOAD, RPC_COMMIT_UPLOAD, RPC_FILE_DOWNLOAD,
                             RPC_DELETE_FILE, RPC_BEGIN_BATCH, RPC_COMPLETE_BATCH, RPC_QUOTA_USAGE,
                             RPC_LAUNCH_INTENT, RPC_EXIT_SYNC, RPC_CONFLICT, RPC_SYNC_STATS, RPC_TRANSFER_REPORT})
        Send(name);
    if (calls != 0) std::abort();
    Send("OtherService.Query#1");
    if (calls != 5) std::abort();
}
} // namespace

int main() {
    char home[] = "/tmp/isolated-cloud-test-XXXXXX";
    if (!mkdtemp(home)) return 1;
    for (auto key : {"HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME"})
        if (setenv(key, home, 1)) return 1;
    CloudHooks::SetOriginals(reinterpret_cast<void*>(Yield), reinterpret_cast<void*>(Notify), reinterpret_cast<void*>(Raw));
    Verify();
    CloudHooks::BeginShutdown();
    Verify();
    CloudStorage::Shutdown();
    HttpServer::Stop();
    std::filesystem::remove_all(home);
    std::puts("Isolated Cloud guard (including shutdown): PASS");
}
