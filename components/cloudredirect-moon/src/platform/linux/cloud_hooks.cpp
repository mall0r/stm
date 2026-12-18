#include "cloud_hooks.h"
#include "cloud_intercept.h"
#include "mapped_scan.h"
#include "app_sync_settings.h"
#include "native_shortcut_account.h"
#include "native_shortcut_cloud.h"
#include "native_shortcut_paths.h"
#include "shortcut_cloud_routing.h"
#include "stats_hooks.h"
#include "stats_eligibility.h"
#include "gamesplayed_hook.h"
#include "live_playtime.h"
#include "stats_store.h"
#include "stats_handlers.h"
#include "metadata_sync.h"
#include "rpc_handlers.h"
#include "app_state.h"
#include "local_storage.h"
#include "pending_ops_journal.h"
#include "cloud_storage.h"
#include "cloud_provider.h"
#include "cloud_provider_base.h" // g_uploadInFlightCapBytes
#include "http_server.h"
#include "protobuf.h"
#include "json.h"
#include "log.h"
#include "xdg.h"
#include "late_discovery_queue.h"

#include <cstring>
#include <charconv>
#include <climits>
#include <fstream>
#include <atomic>
#include <mutex>
#include <optional>
#include <setjmp.h>
#include <signal.h>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
#include <chrono>
#include <condition_variable>
#include <unordered_map>
#include <unordered_set>

// 32-bit Linux cdecl: all args on stack
using BYieldingSend_t     = int(*)(void* pThis, const char* method, void* req, void* resp, int* flags);
using NotificationDirect_t = int(*)(void* pThis, const char* method, void* body, int* flags);
using SyncSend2_t         = int(*)(void* pThis, const char* method, void* buf, unsigned int bufLen, void* resp, int* flags);

static std::atomic<BYieldingSend_t>      g_origBYieldingSend{nullptr};
static std::atomic<NotificationDirect_t> g_origNotificationDirect{nullptr};
static std::atomic<SyncSend2_t>          g_origSyncSend2{nullptr};

static std::atomic<bool> g_initialized{false};
static std::atomic<bool> g_shuttingDown{false};
static std::atomic<bool> g_shortcutTransportInstalled{false};
static bool g_httpStarted = false;  // published by g_initialized
static std::atomic<int>  g_hookRefCount{0};
static std::atomic<bool> g_statsSyncEnabled{true}; // set false by config before any stats init

// Tracked (not detached) playtime poller; joined at shutdown to avoid UAF on torn-down statics.
static std::thread g_cloudPollerThread;
static std::mutex g_pollerExitMtx;
static std::condition_variable g_pollerExitCv;
static std::atomic<bool> g_pollerExited{false};
static std::mutex g_shutdownMtx;
static std::condition_variable g_shutdownCv;

// SeedApps does per-app cloud I/O; run it off the init thread so a fresh install's
// hundreds of legacy-migration pulls don't block Steam's userdata load. Tracked +
// joined like the poller so a wedged curl can't run freed statics at shutdown.
static std::thread g_seedThread;
static std::mutex g_seedExitMtx;
static std::condition_variable g_seedExitCv;
static std::atomic<bool> g_seedExited{false};

// Apps discovered after init are serialized through one worker. The previous
// thread-per-app callback could create hundreds of threads during a bulk
// stplug-in copy, exhaust pthread resources, and terminate Steam when the
// std::thread constructor threw. This queue changes only scheduling: each app
// still runs the same stats seed.
static LinuxLateDiscovery::Queue g_lateDiscoveryQueue;
static std::thread g_lateDiscoveryThread;
static std::mutex g_lateDiscoveryExitMtx;
static std::condition_variable g_lateDiscoveryExitCv;
static std::atomic<bool> g_lateDiscoveryExited{false};
static std::atomic<bool> g_lateDiscoveryStarted{false};

static void ProcessLateDiscovery(uint32_t appId) {
    if (g_shuttingDown.load(std::memory_order_acquire)) return;
    if (MetadataSync::syncAchievements.load(std::memory_order_relaxed) ||
        MetadataSync::syncPlaytime.load(std::memory_order_relaxed)) {
        LOG("[Stats] Seeding late-discovered namespace app %u", appId);
        StatsStore::SeedApps({appId});
    }
}

static void LateDiscoveryWorker() noexcept {
    LinuxLateDiscovery::Drain(
        g_lateDiscoveryQueue,
        [](uint32_t appId) { ProcessLateDiscovery(appId); },
        [](uint32_t appId) {
            LOG("[Linux] late-discovery processing failed for app %u; continuing", appId);
        });
    g_lateDiscoveryExited.store(true, std::memory_order_release);
    g_lateDiscoveryExitCv.notify_all();
}

static bool StartLateDiscoveryWorker() noexcept {
    try {
        g_lateDiscoveryThread = std::thread(LateDiscoveryWorker);
        g_lateDiscoveryStarted.store(true, std::memory_order_release);
        return true;
    } catch (const std::exception& e) {
        LOG("[Linux] unable to start late-discovery worker: %s", e.what());
    } catch (...) {
        LOG("[Linux] unable to start late-discovery worker");
    }
    return false;
}

struct HookGuard {
    HookGuard() { g_hookRefCount.fetch_add(1, std::memory_order_acquire); }
    ~HookGuard() { g_hookRefCount.fetch_sub(1, std::memory_order_release); }
};

extern "C" void CR_SetCrashContext(const char* hook, const char* method, uint32_t appId);
extern "C" void CR_ClearCrashContext();

class CrashContextScope {
public:
    CrashContextScope(const char* hook, const char* method, uint32_t appId) {
        CR_SetCrashContext(hook, method, appId);
    }

    ~CrashContextScope() {
        CR_ClearCrashContext();
    }
};

// CProtoBufMsg vtable layout on 32-bit GCC Linux (google::protobuf::MessageLite):
//   slot[5]  (+20): Clear()
//   slot[9]  (+36): ByteSizeLong() -> int
//   slot[10] (+40): GetCachedSize() -> int
//
// Standalone functions found by signature scan:
//   SerializeToArray(msg, buffer) -> uint8_t* (end pointer)
//   ParseFromArray(msg, data, len) -> int (success)

using SerializeToArray_t = void*(*)(void* msg, void* buffer);
using ParseFromArray_t   = int(*)(void* msg, const void* data, int len);

// Transport hooks can run while the init thread is still resolving these.
static std::atomic<SerializeToArray_t> g_serializeToArray{nullptr};
static std::atomic<ParseFromArray_t> g_parseFromArray{nullptr};

static sigjmp_buf g_protoJmpBuf;
static volatile sig_atomic_t g_inProtoCall = 0;

static void ProtoCrashHandler(int sig) {
    if (g_inProtoCall) {
        siglongjmp(g_protoJmpBuf, sig);
    }
    raise(sig);
}

class ProtoCrashGuard {
public:
    ProtoCrashGuard() {
        struct sigaction sa = {};
        sa.sa_handler = ProtoCrashHandler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESETHAND;
        sigaction(SIGSEGV, &sa, &m_oldSegv);
        sigaction(SIGBUS, &sa, &m_oldBus);
        g_inProtoCall = 1;
    }

    ~ProtoCrashGuard() {
        g_inProtoCall = 0;
        sigaction(SIGSEGV, &m_oldSegv, nullptr);
        sigaction(SIGBUS, &m_oldBus, nullptr);
    }

private:
    struct sigaction m_oldSegv = {};
    struct sigaction m_oldBus = {};
};

// Signature patterns for runtime resolution
//
// SerializeToArray (33 bytes total):
//   55 89 e5 53 83 ec 10 8b 5d 08 8b 03 53 ff 50 28
//   push ebp; mov ebp,esp; push ebx; sub esp,0x10; mov ebx,[ebp+8]; mov eax,[ebx]; push ebx; call [eax+0x28]
//
// ParseFromArray (first 9 bytes before PIC thunk call):
//   55 89 e5 57 56 53 83 ec 0c
//   push ebp; mov ebp,esp; push edi; push esi; push ebx; sub esp,0xC
//   Then: e8 xx xx xx xx (call __x86.get_pc_thunk.bx)
//   Then: 81 c3 xx xx xx xx (add ebx, offset)
//   Then at +0x14: mov eax,[ebp+8]  => 8b 45 08
//   Then at +0x17: mov edx,[ebp+10h] => 8b 55 10
//   Then at +0x1a: mov esi,[ebp+0Ch] => 8b 75 0c
//   Then at +0x1d: test edx,edx      => 85 d2
//   Then at +0x1f: jns short          => 79 xx

static const uint8_t kSerializeSig[] = {
    0x55, 0x89, 0xE5, 0x53, 0x83, 0xEC, 0x10,
    0x8B, 0x5D, 0x08, 0x8B, 0x03, 0x53, 0xFF, 0x50, 0x28
};

// ParseFromArray: match the prologue + arg loads after PIC fixup
// We match: 55 89 e5 57 56 53 83 ec 0c (prologue)
// Then skip the PIC thunk (e8 + 4 bytes + add ebx + 4 bytes = 11 bytes)
// Then match: 8b 45 08 8b 55 10 8b 75 0c 85 d2 79
static const uint8_t kParsePrologue[] = {
    0x55, 0x89, 0xE5, 0x57, 0x56, 0x53, 0x83, 0xEC, 0x0C
};
static const uint8_t kParseArgLoads[] = {
    0x8B, 0x45, 0x08, 0x8B, 0x55, 0x10, 0x8B, 0x75, 0x0C, 0x85, 0xD2, 0x79
};

static void* ScanForPattern(void* base, size_t size, const uint8_t* pattern, size_t patLen) {
    return MappedScan::FindBytes(reinterpret_cast<uintptr_t>(base), size, pattern, patLen);
}

bool CloudHooks::ResolveProtobufHelpers(void* steamclientBase, size_t steamclientSize) {
#if defined(__x86_64__) || defined(_M_X64)
    // 64-bit SerializeToArray (SerializeWithCachedSizesToArray) signature in steamclient.so:
    // 48 83 ec 18 48 8b 07 48 89 74 24 08 48 89 3c 24 ff 50 50 48
    // sub $0x18,%rsp; mov (%rdi),%rax; mov %rsi,0x8(%rsp); mov %rdi,(%rsp); call *0x50(%rax)
    static const uint8_t kSerializeSig64[] = {
        0x48, 0x83, 0xEC, 0x18, 0x48, 0x8B, 0x07, 0x48, 0x89, 0x74, 0x24, 0x08,
        0x48, 0x89, 0x3C, 0x24, 0xFF, 0x50, 0x50, 0x48
    };
    void* serializeFound = ScanForPattern(steamclientBase, steamclientSize, kSerializeSig64, sizeof(kSerializeSig64));
    if (serializeFound) {
        g_serializeToArray = (SerializeToArray_t)serializeFound;
        LOG("[Hook] Found 64-bit SerializeToArray at %p", serializeFound);
    } else {
        LOG("[Hook] ERROR: 64-bit SerializeToArray not found by signature");
    }

    // 64-bit ParseFromArray signature in steamclient.so:
    // 41 55 41 54 55 48 63 ea 48 85 ed 79
    static const uint8_t kParseSig64[] = {
        0x41, 0x55, 0x41, 0x54, 0x55, 0x48, 0x63, 0xEA, 0x48, 0x85, 0xED, 0x79
    };
    void* parseFound = ScanForPattern(steamclientBase, steamclientSize, kParseSig64, sizeof(kParseSig64));
    if (parseFound) {
        g_parseFromArray = (ParseFromArray_t)parseFound;
        LOG("[Hook] Found 64-bit ParseFromArray at %p", parseFound);
    } else {
        LOG("[Hook] ERROR: 64-bit ParseFromArray not found by signature");
    }

    return g_serializeToArray != nullptr && g_parseFromArray != nullptr;
#else
    // Find SerializeToArray by its unique 16-byte signature
    void* serialize = ScanForPattern(steamclientBase, steamclientSize, kSerializeSig, sizeof(kSerializeSig));
    if (serialize) {
        g_serializeToArray = (SerializeToArray_t)serialize;
        LOG("[Hook] Found SerializeToArray at %p", serialize);
    } else {
        LOG("[Hook] ERROR: SerializeToArray not found by signature");
    }

    // Find ParseFromArray by prologue + arg loads at offset +0x14
    if (steamclientSize < 0x30) {
        LOG("[Hook] ERROR: steamclient too small (%zu bytes) for signature scan", steamclientSize);
        return false;
    }
    void* parseFound = nullptr;
    for (const auto& r : MappedScan::ReadableRanges(reinterpret_cast<uintptr_t>(steamclientBase), steamclientSize)) {
        if (r.end - r.start < 0x30) continue;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(r.start);
        const uint8_t* end = reinterpret_cast<const uint8_t*>(r.end) - 0x30;
        for (; p <= end; ++p) {
            if (memcmp(p, kParsePrologue, sizeof(kParsePrologue)) != 0) continue;
            // Check arg loads at offset +0x14 (after PIC thunk: e8 + 4 + add ebx + 4 = 11 bytes after prologue)
            // Prologue is 9 bytes, PIC fixup is 11 bytes => offset 20 = 0x14
            if (memcmp(p + 0x14, kParseArgLoads, sizeof(kParseArgLoads)) == 0) {
                parseFound = const_cast<uint8_t*>(p);
                break;
            }
        }
        if (parseFound) break;
    }
    if (parseFound) {
        g_parseFromArray = (ParseFromArray_t)parseFound;
        LOG("[Hook] Found ParseFromArray at %p", parseFound);
    } else {
        LOG("[Hook] ERROR: ParseFromArray not found by signature");
    }

    return g_serializeToArray != nullptr && g_parseFromArray != nullptr;
#endif
}

static std::vector<uint8_t> SerializeMessage(void* msg) {
    const auto serialize = g_serializeToArray.load(std::memory_order_acquire);
    if (!msg || !serialize) return {};

    void** vtable = *(void***)msg;
    if (!vtable || !vtable[9]) return {};

    ProtoCrashGuard guard;
    int sig = sigsetjmp(g_protoJmpBuf, 1);
    if (sig != 0) {
        LOG("[Hook] SerializeToArray crashed with signal %d", sig);
        return {};
    }

#if defined(__x86_64__) || defined(_M_X64)
    using ByteSizeFn = size_t(*)(void*);
    size_t size = ((ByteSizeFn)vtable[9])(msg);
#else
    using ByteSizeFn = int(__attribute__((cdecl)) *)(void*);
    size_t size = (size_t)((ByteSizeFn)vtable[9])(msg);
#endif

    if (size == 0 || size > 64 * 1024 * 1024) return {};

    std::vector<uint8_t> buf(size);
    serialize(msg, buf.data());
    return buf;
}

static bool ParseIntoMessage(void* msg, const uint8_t* data, size_t len) {
    const auto parse = g_parseFromArray.load(std::memory_order_acquire);
    if (!msg || !parse || !data || len == 0) return false;
    if (len > (size_t)INT_MAX) return false;
    ProtoCrashGuard guard;
    int sig = sigsetjmp(g_protoJmpBuf, 1);
    if (sig != 0) {
        LOG("[Hook] ParseFromArray helper crashed with signal %d while parsing %zu bytes", sig, len);
        return false;
    }
    return parse(msg, data, (int)len) != 0;
}

// Serialize a protobuf body object into a thread-local buffer for the
// GamesPlayed observer (runs on Steam's network thread).
static const uint8_t* SerializeBodyTL(void* bodyObj, size_t* outLen) {
    static thread_local std::vector<uint8_t> tlBuf;
    tlBuf = SerializeMessage(bodyObj);
    if (outLen) *outLen = tlBuf.size();
    return tlBuf.empty() ? nullptr : tlBuf.data();
}

void CloudHooks::InstallGamesPlayedObserver(uintptr_t steamclientBase, size_t steamclientSize) {
    if (!g_serializeToArray) {
        LOG("[GamesPlayed] serializer not resolved -- playtime tracking disabled");
        return;
    }

    // Always install -- runs before config sets the toggles; per-message paths
    // already check the live toggle (matches Windows).
    GamesPlayedHook::SetSerializer(&SerializeBodyTL);
    GamesPlayedHook::Install(steamclientBase, steamclientSize);

    if (LivePlaytime::Resolve(steamclientBase, steamclientSize, g_parseFromArray))
        LivePlaytime::InstallUserCapture();
}

static std::optional<CloudIntercept::RpcResult> DispatchCloudRpc(
    const char* method, uint32_t appId, const std::vector<PB::Field>& reqBody) {
    using namespace CloudIntercept;
    if (strcmp(method, RPC_GET_CHANGELIST) == 0) {
        // At login Steam can request several managed games' manifests in a
        // row on the engine owner. Keep serving fresh shortcut account reads
        // during those waits without pumping frames or changing RPC budgets.
        ProviderDeadline accountReads(NativeShortcutAccount::GetOwnerWaitPump());
        return HandleGetChangelist(appId, reqBody);
    }
    if (strcmp(method, RPC_LAUNCH_INTENT) == 0)     return HandleLaunchIntent(appId, reqBody);
    if (strcmp(method, RPC_SUSPEND_SESSION) == 0)   return HandleSuspendSession(appId, reqBody);
    if (strcmp(method, RPC_RESUME_SESSION) == 0)    return HandleResumeSession(appId, reqBody);
    if (strcmp(method, RPC_QUOTA_USAGE) == 0)       return HandleQuotaUsage(appId, reqBody);
    if (strcmp(method, RPC_BEGIN_BATCH) == 0)       return HandleBeginBatch(appId, reqBody);
    if (strcmp(method, RPC_BEGIN_UPLOAD) == 0)      return HandleBeginFileUpload(appId, reqBody);
    if (strcmp(method, RPC_COMMIT_UPLOAD) == 0)     return HandleCommitFileUpload(appId, reqBody);
    if (strcmp(method, RPC_COMPLETE_BATCH) == 0)    return HandleCompleteBatch(appId, reqBody);
    if (strcmp(method, RPC_FILE_DOWNLOAD) == 0)     return HandleFileDownload(appId, reqBody);
    if (strcmp(method, RPC_DELETE_FILE) == 0)       return HandleDeleteFile(appId, reqBody);
    return std::nullopt;
}

static std::atomic<bool> g_initFailed{false};

static void EnsureInitialized() {
    if (g_initialized.load(std::memory_order_acquire)) return;
    if (g_initFailed.load(std::memory_order_acquire)) return;

    static std::once_flag s_initFlag;
    std::call_once(s_initFlag, []() {
        // Initialize the intercept layer (parses SLSsteam config, loginusers.vdf)
        CloudIntercept::InitLinux();

        std::string cloudRedirectRoot = XdgConfigHome() + "/CloudRedirect/";
        std::string storageRoot = cloudRedirectRoot + "storage";

        // Initialize CloudStorage with cloud provider from config.json
        std::unique_ptr<ICloudProvider> provider;
        std::string configPath = cloudRedirectRoot + "config.json";
        std::ifstream configFile(configPath);
        if (configFile) {
            std::string configStr((std::istreambuf_iterator<char>(configFile)), {});
            configFile.close();
            auto cfg = Json::Parse(configStr);
            std::string providerName = cfg["provider"].str();

            // Master kill-switch: stats_sync_enabled=false disables achievements
            // and playtime in one go. Individual toggles below can further refine
            // when the master is on (default). schema_fetch is retired (always off).
            if (cfg["stats_sync_enabled"].type == Json::Type::Bool &&
                !cfg["stats_sync_enabled"].boolean()) {
                MetadataSync::syncAchievements = false;
                MetadataSync::syncPlaytime = false;
            } else {
                // Native stats/playtime sync gates. Absent -> keep default.
                if (cfg["sync_achievements"].type == Json::Type::Bool)
                    MetadataSync::syncAchievements = cfg["sync_achievements"].boolean();
                if (cfg["sync_playtime"].type == Json::Type::Bool)
                    MetadataSync::syncPlaytime = cfg["sync_playtime"].boolean();
            }

            // Concurrency cap, not a speed knob (see g_uploadInFlightCapBytes).
            // Clamp 24..64 MB; out-of-range/absent keeps the 24 MB default.
            if (cfg["upload_inflight_mb"].type == Json::Type::Number) {
                int mb = static_cast<int>(cfg["upload_inflight_mb"].integer());
                if (mb >= 24 && mb <= 64)
                    g_uploadInFlightCapBytes.store((uint64_t)mb << 20,
                        std::memory_order_relaxed);
            }
            // Cache whether ANY stats feature is on -- hot path checks this.
            g_statsSyncEnabled.store(
                MetadataSync::syncAchievements.load(std::memory_order_relaxed) ||
                MetadataSync::syncPlaytime.load(std::memory_order_relaxed),
                std::memory_order_release);

            LOG("[Stats] Sync gates: achievements=%d, playtime=%d",
                MetadataSync::syncAchievements.load() ? 1 : 0,
                MetadataSync::syncPlaytime.load() ? 1 : 0);

            if (!providerName.empty() && providerName != "local") {
                provider = CreateCloudProvider(providerName, configStr);
                if (provider) {
                    // Resolve the credential path the same way the CLI does:
                    // config.json token_paths[provider] -> legacy token_path ->
                    // convention filename (r2_credentials.json etc). Previously
                    // this hardcoded "tokens_<provider>.json", which silently
                    // failed for R2 (r2_credentials.json) and left the app in
                    // local-only mode with no cloud sync.
                    std::string tokenPath = ResolveProviderTokenPath(
                        cloudRedirectRoot, configStr, providerName);
                    LOG("[Linux] Cloud provider '%s': resolving credentials at %s",
                        providerName.c_str(), tokenPath.c_str());
                    if (provider->Init(tokenPath)) {
                        LOG("[Linux] Cloud provider '%s' initialized (tokens: %s)",
                            provider->Name(), tokenPath.c_str());
                        if (!provider->IsAuthenticated()) {
                            LOG("[Linux] WARNING: %s configured but not authenticated -- local-only until signed in",
                                provider->Name());
                            provider.reset();
                        }
                    } else {
                        LOG("[Linux] WARNING: Cloud provider '%s' init FAILED (credentials path: %s) -- "
                            "falling back to local-only. Check the file exists and is readable.",
                            providerName.c_str(), tokenPath.c_str());
                        provider.reset();
                    }
                } else {
                    LOG("[Linux] WARNING: Unknown cloud provider '%s', falling back to local-only",
                        providerName.c_str());
                }
            }
        } else {
            LOG("[Linux] No config.json at %s -- local-only mode", configPath.c_str());
        }

        CloudStorage::Init(cloudRedirectRoot, std::move(provider));
    
        LocalStorage::Init(storageRoot);
        LocalMetadataStore::Init(storageRoot);
        PendingOpsJournal::Init(storageRoot);
        g_httpStarted = HttpServer::Start(storageRoot, CloudIntercept::GetAccountId()) &&
                        HttpServer::GetPort() != 0;

        // Stats/achievement/playtime subsystem; skipped entirely when disabled.
        if (g_statsSyncEnabled.load(std::memory_order_relaxed)) {
        // Stats sync as one account-wide blob at <accountId>/0/stats.json (appId ->
        // stats JSON), not one blob per app (a Drive round-trip per app at startup).
        StatsStore::SetCloudProvider(
            // pullAll: one download of the account blob, split into per-app entries.
            [](uint32_t accountId, std::unordered_map<uint32_t, std::string>& out) -> bool {
                if (accountId == 0) return false;
                std::vector<uint8_t> data;
                auto fetch = CloudStorage::FetchCloudMetadataStatus(
                    accountId, CloudIntercept::kAccountScopeAppId, "stats.json", data);
                if (fetch == CloudStorage::MetadataFetch::Error)
                    return false; // transient failure -> keep the existing cloud cache
                if (fetch == CloudStorage::MetadataFetch::Missing || data.empty())
                    return true;  // no account blob yet -> empty (not a failure)
                Json::Value root;
                if (!Json::ParseStrict(std::string(data.begin(), data.end()), root) ||
                    root.type != Json::Type::Object) return false;
                for (const auto& [appIdStr, appVal] : root.objVal) {
                    uint32_t appId = 0;
                    const auto end = appIdStr.data() + appIdStr.size();
                    const auto [ptr, error] = std::from_chars(appIdStr.data(), end, appId);
                    if (error != std::errc{} || ptr != end || !appId || appIdStr.front() == '0') continue;
                    out[appId] = Json::Stringify(appVal);
                }
                return true;
            },
            // pushAll: RMW-merge our snapshot onto the live blob (don't clobber
            // another device) and upload once; skip if nothing changed.
            [](uint32_t accountId, const std::unordered_map<uint32_t, std::string>& all) {
                // Detached worker: register with the in-flight drain so
                // CloudStorage::Shutdown waits for the provider read below before
                // tearing g_provider down (UAF guard).
                CloudStorage::InflightSyncScope guard;
                if (!guard.entered) return;

                if (accountId == 0) return;

                // A transient read error must not turn a new shortcut into an
                // overwrite of the account's existing stats and achievements.
                Json::Value root = Json::Object();
                std::vector<uint8_t> cur;
                const auto fetched = CloudStorage::FetchCloudMetadataStatus(
                    accountId, CloudIntercept::kAccountScopeAppId, "stats.json", cur);
                if (fetched == CloudStorage::MetadataFetch::Error) return;
                if (fetched == CloudStorage::MetadataFetch::Ok &&
                    (!Json::ParseStrict(std::string(cur.begin(), cur.end()), root) || root.type != Json::Type::Object))
                    return;

                auto resetApps = StatsStore::ConsumeResetApps(accountId);

                bool changed = false;
                for (const auto& [appId, json] : all) {
                    if (appId == 0) continue;
                    std::string key = std::to_string(appId);
                    std::string mergedEntry;
                    if (resetApps.count(appId)) {
                        mergedEntry = json;
                    } else {
                        std::string baseEntry = root.has(key)
                            ? Json::Stringify(root.objVal[key]) : std::string();
                        mergedEntry = StatsStore::MergeAppStatsJson(baseEntry, json);
                    }
                    Json::Value appVal = Json::Parse(mergedEntry);
                    if (!root.has(key) || !Json::DeepEqual(root.objVal[key], appVal)) {
                        root.objVal[key] = std::move(appVal);
                        changed = true;
                    }
                }
                if (!changed) return;

                std::string merged = Json::Stringify(root);
                CloudStorage::UploadCloudMetadataTextAsync(
                    accountId, CloudIntercept::kAccountScopeAppId, "stats.json", merged);
            },
            // pullLegacy: read one app's old per-app blob for migration into the account blob.
            [](uint32_t appId) -> std::string {
                CloudStorage::InflightSyncScope guard;
                if (!guard.entered) return std::string();
                uint32_t accountId = CloudIntercept::GetAccountId();
                if (accountId == 0) return std::string();
                std::vector<uint8_t> data;
                if (CloudStorage::DownloadCloudMetadataWithLegacyFallback(
                        accountId, appId, "stats.json", nullptr, data) && !data.empty())
                    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
                return std::string();
            },
            // pullLegacyPlaytime: read one app's first-format Playtime/<appId>.bin from cloud.
            [](uint32_t appId) -> std::string {
                CloudStorage::InflightSyncScope guard;
                if (!guard.entered) return std::string();
                uint32_t accountId = CloudIntercept::GetAccountId();
                if (accountId == 0) return std::string();
                std::vector<uint8_t> data;
                if (CloudStorage::DownloadLegacyPlaytimeBlob(accountId, appId, data))
                    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
                return std::string();
            });
        // Native stats and achievements stay namespace-only. Shortcut playtime
        // has a separate registration and name check; owned apps stay native.
        StatsHandlers::SetNamespacePredicate(
            [](uint32_t appId) { return StatsEligibility::IsLocalApp(appId); });
        StatsStore::SetNamespacePredicate(
            [](uint32_t appId) { return CloudIntercept::IsNamespaceApp(appId); });
        StatsStore::SetEligibilityPredicate(
            [](uint32_t appId) { return StatsEligibility::IsLocalApp(appId); });
        StatsStore::SetAccountIdProvider(
            []() -> uint32_t { return CloudIntercept::GetAccountId(); });
        StatsStore::Init(cloudRedirectRoot, CloudIntercept::GetSteamPath());
        StatsHandlers::Init();
        // Seed managed apps on a background thread: SeedApps does a cloud read per
        // app, which on the init thread would block Steam's userdata load. The store
        // is g_mutex-serialized so a launch racing the seed is safe.
        if (MetadataSync::syncAchievements.load(std::memory_order_relaxed) ||
            MetadataSync::syncPlaytime.load(std::memory_order_relaxed)) {
            g_seedThread = std::thread([] {
                if (!g_shuttingDown.load(std::memory_order_acquire))
                    StatsStore::SeedApps(CloudIntercept::GetNamespaceApps());
                {
                    std::lock_guard<std::mutex> lk(g_seedExitMtx);
                    g_seedExited.store(true, std::memory_order_release);
                }
                g_seedExitCv.notify_all();
            });
        }

        StatsHooks::SetProtobufHelpers(
            [](void* msg) { return SerializeMessage(msg); },
            [](void* msg, const uint8_t* data, size_t len) {
                return ParseIntoMessage(msg, data, len);
            });
        } else {
            LOG("[Stats] Stats sync disabled -- skipping StatsStore/StatsHandlers init");
        }

        // Keep a fallback for late client loading or manual login after the
        // init thread's fast activation window, even with stats disabled.
        // Background stats watcher & cross-device cloud poller (joined at shutdown).
        // - Every 5s: checks appcache/stats/UserGameStats_<acct>_<app>.bin and
        //   UserGameStatsSchema_<app>.bin for namespace apps so achievement unlocks
        //   written locally by Steam/SLSsteam are captured and backed up to cloud
        //   even if StoreUserStats2 was missed or Steam ran offline.
        // - Every 60s: pulls stats.json from cloud for cross-device achievements & playtime.
        g_cloudPollerThread = std::thread([] {
            struct FileStamp {
                time_t mtime = 0;
                off_t size = 0;
                bool exists = false;
                bool operator==(const FileStamp& o) const {
                    return exists == o.exists && mtime == o.mtime && size == o.size;
                }
                bool operator!=(const FileStamp& o) const { return !(*this == o); }
            };
            auto probeFile = [](const std::string& path) -> FileStamp {
                struct stat st{};
                if (stat(path.c_str(), &st) != 0) return {};
                return {st.st_mtime, st.st_size, true};
            };

            std::unordered_map<uint32_t, FileStamp> lastStatsStamp;
            std::unordered_map<uint32_t, FileStamp> lastSchemaStamp;
            std::unordered_set<uint32_t> seededEligible;
            FileStamp shortcuts, localConfig, appSync;
            uint32_t watcherAccountId = 0;
            int ticksSinceCloudPull = 0;

            for (;;) {
                {
                    std::unique_lock<std::mutex> lk(g_shutdownMtx);
                    g_shutdownCv.wait_for(lk, std::chrono::seconds(5), [] {
                        return g_shuttingDown.load(std::memory_order_acquire);
                    });
                }
                if (g_shuttingDown.load(std::memory_order_acquire)) break;
                NativeShortcutCloud::TryActivate();
                if (!g_statsSyncEnabled.load(std::memory_order_relaxed)) continue;

                // Watch local Steam stats/schema files and newly-eligible apps (e.g.
                // after login when SLSsteam observes CheckAppOwnership for library apps).
                if ((MetadataSync::syncAchievements.load(std::memory_order_relaxed) ||
                     MetadataSync::syncPlaytime.load(std::memory_order_relaxed)) &&
                    StatsStore::WaitForSeed(0)) {
                    std::string steamPath = CloudIntercept::GetSteamPath();
                    uint32_t accountId = CloudIntercept::GetAccountId();
                    if (!steamPath.empty() && accountId != 0) {
                        if (StatsStore::GetDiskAccountId() != accountId) {
                            StatsStore::ResetForAccountSwitch(accountId);
                            StatsStore::SeedApps({});
                        }
                        if (watcherAccountId != accountId) {
                            lastStatsStamp.clear();
                            lastSchemaStamp.clear();
                            seededEligible.clear();
                        }
                        if (MetadataSync::syncPlaytime.load(std::memory_order_relaxed)) {
                            const auto dir = steamPath + "/userdata/" + std::to_string(accountId) + "/config/";
                            const auto sc = probeFile(dir + "shortcuts.vdf");
                            const auto lc = probeFile(dir + "localconfig.vdf");
                            const auto cfg = probeFile(XdgConfigHome() + "/CloudRedirect/app-sync.json");
                            if (watcherAccountId != accountId || sc != shortcuts || lc != localConfig || cfg != appSync)
                                StatsStore::RefreshShortcutPlaytime();
                            shortcuts = sc;
                            localConfig = lc;
                            appSync = cfg;
                        }
                        watcherAccountId = accountId;

                        std::string statsDir = steamPath + "/appcache/stats/";
                        auto apps = CloudIntercept::GetNamespaceApps();
                        std::vector<uint32_t> newlyEligible;
                        for (uint32_t appId : apps) {
                            if (g_shuttingDown.load(std::memory_order_acquire)) break;
                            if (appId == 0) continue;
                            if (!StatsEligibility::IsLocalApp(appId)) continue;

                            if (!seededEligible.count(appId)) {
                                newlyEligible.push_back(appId);
                                continue;
                            }

                            if (!MetadataSync::syncAchievements.load(std::memory_order_relaxed))
                                continue;

                            std::string statsPath = statsDir + "UserGameStats_" +
                                std::to_string(accountId) + "_" + std::to_string(appId) + ".bin";
                            std::string schemaPath = statsDir + "UserGameStatsSchema_" +
                                std::to_string(appId) + ".bin";

                            FileStamp curStats = probeFile(statsPath);
                            FileStamp curSchema = probeFile(schemaPath);

                            bool statsChanged = curStats.exists && (lastStatsStamp[appId] != curStats);
                            bool schemaChanged = curSchema.exists && (lastSchemaStamp[appId] != curSchema);
                            lastStatsStamp[appId] = curStats;
                            lastSchemaStamp[appId] = curSchema;

                            if (statsChanged || schemaChanged) {
                                LOG("[Stats] Native stats file updated for app %u (stats=%d schema=%d) -> capturing unlocks",
                                    appId, statsChanged ? 1 : 0, schemaChanged ? 1 : 0);
                                StatsStore::CaptureNativeUnlocks(appId);
                                // Re-probe stats file in case CaptureNativeUnlocks exported it.
                                lastStatsStamp[appId] = probeFile(statsPath);
                            }
                        }

                        if (!newlyEligible.empty() && !g_shuttingDown.load(std::memory_order_acquire)) {
                            LOG("[Stats] Watcher detected %zu newly eligible app(s); seeding stats/achievements",
                                newlyEligible.size());
                            StatsStore::SeedApps(newlyEligible);
                            for (uint32_t appId : newlyEligible) {
                                seededEligible.insert(appId);
                                std::string statsPath = statsDir + "UserGameStats_" +
                                    std::to_string(accountId) + "_" + std::to_string(appId) + ".bin";
                                std::string schemaPath = statsDir + "UserGameStatsSchema_" +
                                    std::to_string(appId) + ".bin";
                                lastStatsStamp[appId] = probeFile(statsPath);
                                lastSchemaStamp[appId] = probeFile(schemaPath);
                            }
                        }
                    }
                }

                // Every 60s (12 x 5s): re-pull cloud stats.json for cross-device sync.
                if (++ticksSinceCloudPull >= 12) {
                    ticksSinceCloudPull = 0;
                    bool syncAch = MetadataSync::syncAchievements.load(std::memory_order_relaxed);
                    bool syncPt  = MetadataSync::syncPlaytime.load(std::memory_order_relaxed);
                    if (!syncAch && !syncPt) continue;
                    auto changed = StatsStore::RefreshFromCloud(CloudIntercept::GetNamespaceApps());
                    if (!changed.empty() && syncPt && LivePlaytime::Ready()) {
                        PB::Writer body = StatsHandlers::BuildLastPlayedNotificationBody(changed);
                        if (body.Size() > 0)
                            LivePlaytime::Queue(body.Data());
                    }
                }
            }
            // LAST action: signal shutdown that a join is now instantaneous.
            {
                std::lock_guard<std::mutex> lk(g_pollerExitMtx);
                g_pollerExited.store(true, std::memory_order_release);
            }
            g_pollerExitCv.notify_all();
        });

        // Seed apps discovered after init (a game added mid-session). The
        // startup seed runs once over the initial set, so without this a newly
        // added game gets no stats blob until the next Steam restart. A single
        // tracked worker preserves that work without creating one thread per app.
        if (StartLateDiscoveryWorker()) {
            CloudIntercept::SetNamespaceAppCallback([](uint32_t appId) {
                if (g_shuttingDown.load(std::memory_order_acquire)) return;
                if (!g_lateDiscoveryQueue.Enqueue(appId) &&
                    !g_shuttingDown.load(std::memory_order_acquire)) {
                    LOG("[Linux] late-discovered app %u was not queued (duplicate or unavailable)",
                        appId);
                }
            });
        } else {
            LOG("[Linux] late-discovery metadata refresh deferred until restart");
        }

        g_initialized.store(true, std::memory_order_release);

        LOG("[Linux] Storage initialized: root=%s, accountId=%u, namespaceApps=%zu",
            storageRoot.c_str(), CloudIntercept::GetAccountId(),
            CloudIntercept::GetNamespaceApps().size());

        // Manifest system fetches CN/manifest on-demand; no bulk startup sync.
        if (CloudStorage::IsCloudActive()) {
            LOG("[StartupSync] Cloud active; metadata will be fetched on-demand per app");
        }
    });
}

void CloudHooks::EnsureReady() {
    EnsureInitialized();
    // DoInit calls this only after InstallHooks succeeds. SetOriginals is called
    // before the vtable is patched, and lazy storage init alone isn't enough.
    g_shortcutTransportInstalled.store(
        !g_shuttingDown.load(std::memory_order_acquire) &&
        g_initialized.load(std::memory_order_acquire) && g_httpStarted &&
        g_origBYieldingSend.load(std::memory_order_acquire) &&
        g_origNotificationDirect.load(std::memory_order_acquire) &&
        g_origSyncSend2.load(std::memory_order_acquire) &&
        g_serializeToArray.load(std::memory_order_acquire) &&
        g_parseFromArray.load(std::memory_order_acquire), std::memory_order_release);
    NativeShortcutCloud::TryActivate();
}

bool CloudHooks::NativeShortcutTransportReady() noexcept {
    if (g_shuttingDown.load(std::memory_order_acquire) ||
        !g_shortcutTransportInstalled.load(std::memory_order_acquire)) return false;
    try {
        CloudStorage::InflightSyncScope guard;
        return guard.entered && CloudStorage::IsCloudActive() &&
               !g_shuttingDown.load(std::memory_order_acquire);
    } catch (...) {
        return false;
    }
}

#if defined(STM_TEST_ISOLATED_CLOUD)
// Disposable test profile only. Guard the actual fallthrough targets (including
// Steam's original-first download path), not just successfully decoded RPCs.
static BYieldingSend_t labYield;
static NotificationDirect_t labNotify;
static SyncSend2_t labRaw;

static bool NonCloudMethod(const char* name) noexcept {
    if (!name || !*name || strcasestr(name, "cloud")) return false;
    const auto* dot = std::strchr(name, '.');
    return dot && dot != name && dot[1];
}
#endif

void CloudHooks::SetOriginals(void* origSlot5, void* origSlot7, void* origSlot8) {
#if defined(STM_TEST_ISOLATED_CLOUD)
    labYield = reinterpret_cast<BYieldingSend_t>(origSlot5);
    labNotify = reinterpret_cast<NotificationDirect_t>(origSlot7);
    labRaw = reinterpret_cast<SyncSend2_t>(origSlot8);
    g_origBYieldingSend.store(+[](void* p, const char* name, void* req, void* res, int* flags) -> int {
        if (NonCloudMethod(name)) return labYield(p, name, req, res, flags);
        LOG("[IsolatedCloud] Denied outgoing slot 5: %s", name ? name : "(null)");
        return 0;
    });
    g_origNotificationDirect.store(+[](void* p, const char* name, void* req, int* flags) -> int {
        if (NonCloudMethod(name)) return labNotify(p, name, req, flags);
        LOG("[IsolatedCloud] Denied outgoing slot 7: %s", name ? name : "(null)");
        return 1;
    });
    g_origSyncSend2.store(+[](void* p, const char* name, void* req, unsigned n, void* res, int* flags) -> int {
        if (NonCloudMethod(name)) return labRaw(p, name, req, n, res, flags);
        LOG("[IsolatedCloud] Denied outgoing slot 8: %s", name ? name : "(null)");
        return 0;
    });
    LOG("[IsolatedCloud] Cloud fallthrough disabled in slots 5/7/8 until process exit");
#else
    g_origBYieldingSend.store(reinterpret_cast<BYieldingSend_t>(origSlot5), std::memory_order_release);
    g_origNotificationDirect.store(reinterpret_cast<NotificationDirect_t>(origSlot7), std::memory_order_release);
    g_origSyncSend2.store(reinterpret_cast<SyncSend2_t>(origSlot8), std::memory_order_release);
#endif
}

static bool IsCloudRpc(const char* methodName) {
    return methodName && strncmp(methodName, "Cloud.", 6) == 0;
}

using ShortcutCloudRouting::Route;
using ShortcutCloudRouting::Shortcut;
using ShortcutCloudRouting::Slot;

static bool IsShortcutCloudTraffic(const char* method) {
    return method && ShortcutCloudRouting::IsCloudTraffic(method);
}

static Shortcut IdentifyShortcut(const char* method, Slot slot, const void* body,
                                 size_t len, const int* flags) noexcept {
    // Linux slots 5/7/8 put flags[0] into the outgoing header's routing_appid.
    const auto hint = flags ? static_cast<uint32_t>(flags[0]) : 0;
    return ShortcutCloudRouting::Identify(method, slot, static_cast<const uint8_t*>(body), len, hint);
}

// The legacy extractor can truncate an unrelated varint to 32 bits. Never
// treat such a value as a managed Steam app or as proof of a shortcut.
static uint32_t LegacySteamAppId(uint32_t appId) noexcept {
    return ShortcutCloudRouting::IsShortcut(appId) ? 0 : appId;
}

static bool ShouldRedirectSteamCloud(uint32_t appId) {
    return AppSyncSettings::ShouldRedirectSteamCloud(
        appId, CloudIntercept::IsNamespaceApp(appId), StatsEligibility::HasNativeLicense(appId));
}

static ShortcutAccess::Grant AuthorizeShortcut(Shortcut shortcut) noexcept {
    if (!shortcut.dispatchable || !CloudHooks::NativeShortcutTransportReady() ||
        g_shuttingDown.load(std::memory_order_acquire)) return {};
    return NativeShortcutCloud::Authorize(CloudIntercept::GetAccountId(), shortcut.appId);
}

static int FinishShortcutReply(int* flags, int32_t result) noexcept {
    // The native changelist caller also tests the return value. A successful
    // call with an empty error body is otherwise read as a synced empty cloud.
    const bool ok = result == CloudIntercept::kEResultOK;
    if (flags) {
        flags[2] = 1;
        flags[3] = result;
    }
    return ok;
}

// A classified shortcut never reaches an original transport function, even if
// this local dispatch fails. The body ABI for raw replies isn't protobuf.
static int HandleShortcutReply(Shortcut shortcut, const char* method, const uint8_t* body,
                               size_t len, void* response, int* flags) noexcept {
    const auto grant = AuthorizeShortcut(shortcut);
    if (ShortcutCloudRouting::Select(shortcut, grant.token != 0) != Route::Dispatch)
        return FinishShortcutReply(flags, CloudIntercept::kEResultDisabled);
    const auto accountId = grant.account;
    ProviderDeadline deadline(std::chrono::seconds(10), NativeShortcutAccount::GetOwnerWaitPump());

    try {
        const auto location = NativeShortcutPaths::Resolve(accountId, shortcut.appId);
        const auto cfg = AppSyncSettings::ReadShortcutConfig(accountId, shortcut.appId);
        if (!location || !cfg || cfg.cloudAppId != grant.CloudApp() || cfg.revision != grant.revision)
            return FinishShortcutReply(flags, CloudIntercept::kEResultFail);
        ShortcutAccess::Scope scope(grant, NativeShortcutCloud::StillAuthorized, location.WirePath(),
                                    cfg.cloudKey, cfg.cloudName);
        if (response) {
            auto fields = PB::Parse(body, len);
            LocalStorage::InitApp(accountId, grant.CloudApp());
            LocalMetadataStore::InitApp(accountId, grant.CloudApp());
            auto result = DispatchCloudRpc(method, shortcut.appId, fields);
            if (result && ShortcutAccess::Valid(grant) && (result->body.Size() == 0 ||
                ParseIntoMessage(response, result->body.Data().data(), result->body.Size()))) {
                if (result->eresult != CloudIntercept::kEResultOK)
                    LOG("[ShortcutCloud] RPC result %s app=%u: %d", method, shortcut.appId, result->eresult);
                return FinishShortcutReply(flags, result->eresult);
            }
        }
        LOG("[ShortcutCloud] %s app=%u: no usable local response", method, shortcut.appId);
    } catch (...) {
        LOG("[ShortcutCloud] %s app=%u: local dispatch failed", method, shortcut.appId);
    }
    return FinishShortcutReply(flags, CloudIntercept::kEResultFail);
}

// Hook: BYieldingSendMessageAndGetReply (slot 5)
//
// 32-bit cdecl: int(void* this, const char* method, void* req, void* resp, int* flags)
// This is the primary synchronous RPC path.

extern "C" int hook_BYieldingSend(void* pThis, const char* methodName, void* request, void* response, int* flags)
{
    HookGuard guard;
    const bool cloudTraffic = IsShortcutCloudTraffic(methodName);
    const bool shuttingDown = g_shuttingDown.load(std::memory_order_acquire);
    if (shuttingDown && !cloudTraffic) {
        auto fn = g_origBYieldingSend.load(std::memory_order_acquire);
        return fn ? fn(pThis, methodName, request, response, flags) : 0;
    }
    CrashContextScope crashContext("BYieldingSend:entry", methodName, 0);
    auto origFn = g_origBYieldingSend.load(std::memory_order_acquire);
    
    // Spin-wait for originals (installed before hooks in correct order).
    for (int i = 0; !origFn && i < 1000; ++i) {
        usleep(100);
        origFn = g_origBYieldingSend.load(std::memory_order_acquire);
    }
    if (!origFn) return 0;

    // Drain queued stats work on the network thread (no-op when stats disabled).
    if (!shuttingDown && g_statsSyncEnabled.load(std::memory_order_relaxed)) {
        LivePlaytime::DrainOnNetThread();
    }

    // Native stats / playtime service methods (Player.*) ride this same path.
    // Skipped entirely when stats sync is disabled -- no init, no interception.
    if (!shuttingDown && g_statsSyncEnabled.load(std::memory_order_relaxed) &&
        methodName && g_serializeToArray && g_parseFromArray) {
        if (strcmp(methodName, StatsHandlers::RPC_GET_USER_STATS) == 0) {
            EnsureInitialized();
            if (StatsHooks::TryHandleGetUserStats(methodName, request, response, flags))
                return 1;
            return origFn(pThis, methodName, request, response, flags);
        }
        if (strcmp(methodName, StatsHandlers::RPC_GET_LAST_PLAYED) == 0) {
            EnsureInitialized();
            int result = origFn(pThis, methodName, request, response, flags);
            if (result)
                StatsHooks::MergeLastPlayedTimes(methodName, request, response);
            return result;
        }
    }

    if (!cloudTraffic) return origFn(pThis, methodName, request, response, flags);

    auto reqBytes = SerializeMessage(request);
    const auto shortcut = IdentifyShortcut(methodName, Slot::ProtoReply, reqBytes.data(), reqBytes.size(), flags);
    if (shortcut.appId) {
        CR_SetCrashContext("BYieldingSend:shortcut", methodName, shortcut.appId);
        return HandleShortcutReply(shortcut, methodName, reqBytes.data(), reqBytes.size(), response, flags);
    }

    if (shuttingDown || !IsCloudRpc(methodName) || !g_serializeToArray || !g_parseFromArray)
        return origFn(pThis, methodName, request, response, flags);

    EnsureInitialized();
    if (reqBytes.empty()) {
        return origFn(pThis, methodName, request, response, flags);
    }

    auto reqFields = PB::Parse(reqBytes.data(), reqBytes.size());
    uint32_t appId = LegacySteamAppId(CloudRpcUtils::ExtractAppId(methodName, reqFields));
    if (appId == 0) {
        return origFn(pThis, methodName, request, response, flags);
    }
    CR_SetCrashContext("BYieldingSend:app", methodName, appId);

    if (!ShouldRedirectSteamCloud(appId)) {
        return origFn(pThis, methodName, request, response, flags);
    }
    CR_SetCrashContext("BYieldingSend:namespace", methodName, appId);

    // Steam games only: call original first (yields), then patch the download URL.
    if (strcmp(methodName, CloudIntercept::RPC_FILE_DOWNLOAD) == 0) {
        LOG("[Hook] FileDownload app=%u: calling original first", appId);
        int origResult = origFn(pThis, methodName, request, response, flags);
        LOG("[Hook] FileDownload app=%u: original returned %d, patching", appId, origResult);

        auto dispatched = DispatchCloudRpc(methodName, appId, reqFields);
        if (!dispatched.has_value()) {
            return origResult;
        }
        auto& result = *dispatched;

        if (response && result.body.Size() > 0) {
            if (!ParseIntoMessage(response, result.body.Data().data(), result.body.Size())) {
                LOG("[Hook] FileDownload: ParseFromArray failed, keeping original");
                return origResult;
            }
        }
        if (flags) {
            flags[2] = 1;
            flags[3] = result.eresult;
        }
        LOG("[Hook] FileDownload app=%u: patched (eresult=%d, %zu bytes)",
            appId, result.eresult, result.body.Size());
        return 1;
    }

    uint32_t accountId = CloudIntercept::GetAccountId();
    if (accountId == 0) {
        return origFn(pThis, methodName, request, response, flags);
    }

    LocalStorage::InitApp(accountId, appId);
    CR_SetCrashContext("BYieldingSend:metadata-init", methodName, appId);
    LocalMetadataStore::InitApp(accountId, appId);

    CR_SetCrashContext("BYieldingSend:dispatch", methodName, appId);
    auto dispatched = DispatchCloudRpc(methodName, appId, reqFields);
    if (!dispatched.has_value()) {
        return origFn(pThis, methodName, request, response, flags);
    }
    auto& result = *dispatched;

    LOG("[Hook] INTERCEPT BYieldingSend %s app=%u -> %zu bytes, eresult=%d",
        methodName, appId, result.body.Size(), result.eresult);

#ifdef DEBUG_HEX_DUMP
    {
        auto& d = result.body.Data();
        std::string hex;
        for (size_t i = 0; i < d.size() && i < 64; i++) {
            char tmp[4]; snprintf(tmp, sizeof(tmp), "%02X ", d[i]);
            hex += tmp;
        }
        LOG("[Hook]   response hex: %s", hex.c_str());
    }
#endif

    // Parse response bytes into the response protobuf object
    if (response && result.body.Size() > 0) {
        CR_SetCrashContext("BYieldingSend:parse-response", methodName, appId);
        if (!ParseIntoMessage(response, result.body.Data().data(), result.body.Size())) {
            LOG("[Hook] BYieldingSend %s: ParseFromArray failed for response! Falling through.",
                methodName);
            return origFn(pThis, methodName, request, response, flags);
        }
        LOG("[Hook]   ParseFromArray succeeded");
    }

    // Flags layout: [0]=routing, [1]=mode, [2]=transport_success, [3]=eresult
    if (flags) {
        flags[2] = 1;  // transport success
        flags[3] = result.eresult;
    }

    LOG("[Hook]   returning success for %s app=%u", methodName, appId);
    return 1;  // success
}

// Hook: NotificationDirect (slot 7)
//
// Suppress cloud notifications for namespace apps and identified shortcuts.

static void RecordExitSync(uint32_t accountId, uint32_t appId, const std::vector<PB::Field>& fields) {
    if (!accountId) return;
    const auto* clientIdField = PB::FindField(fields, 2);
    const auto* completed = PB::FindField(fields, 3);
    const auto* required = PB::FindField(fields, 4);
    const uint64_t clientId = clientIdField ? clientIdField->varintVal : 0;
    PendingOpsJournal::RecordExitSyncState(accountId, appId,
        completed && completed->varintVal, required && required->varintVal, clientId);
    // ExitSyncDone is fire-and-forget. Release the session off Steam's thread.
    std::thread([accountId, appId, clientId] {
        CloudStorage::InflightSyncScope guard;
        if (guard.entered) CloudStorage::ReleaseCloudSession(accountId, appId, clientId);
    }).detach();
}

static void RecordConflict(uint32_t appId, const std::vector<PB::Field>& fields) {
    const auto* choseLocal = PB::FindField(fields, 2);
    CloudIntercept::RecordConflictResolution(appId, choseLocal && choseLocal->varintVal);
}

static void HandleShortcutNotification(Shortcut shortcut, const char* method,
                                       const std::vector<uint8_t>& body) noexcept {
    const auto grant = AuthorizeShortcut(shortcut);
    if (ShortcutCloudRouting::Select(shortcut, grant.token != 0) != Route::Dispatch) return;
    ProviderDeadline deadline(std::chrono::seconds(10), NativeShortcutAccount::GetOwnerWaitPump());
    const auto cfg = AppSyncSettings::ReadShortcutConfig(grant.account, shortcut.appId);
    if (!cfg || cfg.cloudAppId != grant.CloudApp() || cfg.revision != grant.revision) return;
    ShortcutAccess::Scope scope(grant, NativeShortcutCloud::StillAuthorized, {}, cfg.cloudKey, cfg.cloudName);
    try {
        auto fields = PB::Parse(body.data(), body.size());
        if (strcmp(method, CloudIntercept::RPC_EXIT_SYNC) == 0)
            CloudIntercept::HandleShortcutExitSync(grant.account, shortcut.appId, fields);
        else if (strcmp(method, CloudIntercept::RPC_CONFLICT) == 0)
            RecordConflict(shortcut.appId, fields);
    } catch (...) {
        LOG("[ShortcutCloud] %s app=%u: local notification failed", method, shortcut.appId);
    }
}

extern "C" int hook_NotificationDirect(void* pThis, const char* methodName, void* body, int* flags)
{
    HookGuard guard;
    const bool cloudTraffic = IsShortcutCloudTraffic(methodName);
    const bool shuttingDown = g_shuttingDown.load(std::memory_order_acquire);
    if (shuttingDown && !cloudTraffic) {
        auto fn = g_origNotificationDirect.load(std::memory_order_acquire);
        return fn ? fn(pThis, methodName, body, flags) : 0;
    }
    CrashContextScope crashContext("NotificationDirect:entry", methodName, 0);
    auto origFn = g_origNotificationDirect.load(std::memory_order_acquire);
    for (int i = 0; !origFn && i < 1000; ++i) {
        usleep(100);
        origFn = g_origNotificationDirect.load(std::memory_order_acquire);
    }
    if (!origFn) return 0;

    if (!cloudTraffic) return origFn(pThis, methodName, body, flags);

    auto bodyBytes = SerializeMessage(body);
    const auto shortcut = IdentifyShortcut(methodName, Slot::Notification, bodyBytes.data(), bodyBytes.size(), flags);
    if (shortcut.appId) {
        CR_SetCrashContext("NotificationDirect:shortcut", methodName, shortcut.appId);
        HandleShortcutNotification(shortcut, methodName, bodyBytes);
        return 1;  // consume locally; never call the original notification transport
    }

    if (shuttingDown || !IsCloudRpc(methodName)) return origFn(pThis, methodName, body, flags);

    const auto fields = PB::Parse(bodyBytes.data(), bodyBytes.size());
    const auto* appField = PB::FindField(fields, 1);
    const uint32_t appId = appField ? LegacySteamAppId(static_cast<uint32_t>(appField->varintVal)) : 0;
    CR_SetCrashContext("NotificationDirect:checked", methodName, appId);
    if (appId == 0 || !ShouldRedirectSteamCloud(appId)) {
        LOG("[Hook-Notif] %s: not a managed Steam game, passing through", methodName);
        return origFn(pThis, methodName, body, flags);
    }

    // ExitSyncDone: let Steam process it (updates remotecache.vdf CN).
    if (strcmp(methodName, CloudIntercept::RPC_EXIT_SYNC) == 0) {
        CR_SetCrashContext("NotificationDirect:exit-sync", methodName, appId);
        RecordExitSync(CloudIntercept::GetAccountId(), appId, fields);
        LOG("[Hook-Notif] %s app=%u: letting Steam process internally", methodName, appId);
        return origFn(pThis, methodName, body, flags);
    }

    // ConflictResolution: parse chose_local_files so HandleLaunchIntent
    // knows whether to skip pre-restore (user chose "keep local files").
    if (strcmp(methodName, CloudIntercept::RPC_CONFLICT) == 0) {
        RecordConflict(appId, fields);
    }

    // Suppress other Cloud notifications for namespace apps
    LOG("[Hook-Notif] SUPPRESSED %s app=%u (notification not sent to server)", methodName, appId);
    return 1;
}

// Hook: SyncSend2 (slot 8)
//
// 32-bit cdecl: int(void* this, const char* method, void* buf, uint32_t bufLen, void* resp, int* flags)
// Buffer-based variant -- raw protobuf bytes are directly available.

extern "C" int hook_SyncSend2(void* pThis, const char* methodName, void* buf, unsigned int bufLen, void* response, int* flags)
{
    HookGuard guard;
    const bool cloudTraffic = IsShortcutCloudTraffic(methodName);
    const bool shuttingDown = g_shuttingDown.load(std::memory_order_acquire);
    if (shuttingDown && !cloudTraffic) {
        auto fn = g_origSyncSend2.load(std::memory_order_acquire);
        return fn ? fn(pThis, methodName, buf, bufLen, response, flags) : 0;
    }
    CrashContextScope crashContext("SyncSend2:entry", methodName, 0);
    auto origFn = g_origSyncSend2.load(std::memory_order_acquire);
    for (int i = 0; !origFn && i < 1000; ++i) {
        usleep(100);
        origFn = g_origSyncSend2.load(std::memory_order_acquire);
    }
    if (!origFn) return 0;
    
    if (cloudTraffic) {
        const auto shortcut = IdentifyShortcut(methodName, Slot::RawReply, buf, bufLen, flags);
        if (shortcut.appId) {
            CR_SetCrashContext("SyncSend2:shortcut", methodName, shortcut.appId);
            // The raw/Web API reply slot does not take a protobuf message object.
            // Don't parse into its response or let it contact Steam for a shortcut.
            return FinishShortcutReply(flags, CloudIntercept::kEResultDisabled);
        }
    }

    if (shuttingDown || !IsCloudRpc(methodName) || !buf || bufLen == 0)
        return origFn(pThis, methodName, buf, bufLen, response, flags);

    EnsureInitialized();

    auto reqFields = PB::Parse(static_cast<const uint8_t*>(buf), bufLen);
    uint32_t appId = LegacySteamAppId(CloudRpcUtils::ExtractAppId(methodName, reqFields));

    if (appId == 0) {
        return origFn(pThis, methodName, buf, bufLen, response, flags);
    }
    CR_SetCrashContext("SyncSend2:app", methodName, appId);

    if (!ShouldRedirectSteamCloud(appId)) {
        return origFn(pThis, methodName, buf, bufLen, response, flags);
    }
    CR_SetCrashContext("SyncSend2:namespace", methodName, appId);

    uint32_t accountId = CloudIntercept::GetAccountId();
    if (accountId == 0) {
        return origFn(pThis, methodName, buf, bufLen, response, flags);
    }

    LocalStorage::InitApp(accountId, appId);
    CR_SetCrashContext("SyncSend2:metadata-init", methodName, appId);
    LocalMetadataStore::InitApp(accountId, appId);

    CR_SetCrashContext("SyncSend2:dispatch", methodName, appId);
    auto dispatched = DispatchCloudRpc(methodName, appId, reqFields);
    if (!dispatched.has_value()) {
        return origFn(pThis, methodName, buf, bufLen, response, flags);
    }
    auto& result = *dispatched;

    LOG("[Hook] INTERCEPT SyncSend2 %s app=%u -> %zu bytes, eresult=%d",
        methodName, appId, result.body.Size(), result.eresult);

    if (response && result.body.Size() > 0 && g_parseFromArray) {
        CR_SetCrashContext("SyncSend2:parse-response", methodName, appId);
        if (!ParseIntoMessage(response, result.body.Data().data(), result.body.Size())) {
            LOG("[Hook] SyncSend2 %s: ParseFromArray failed", methodName);
            return origFn(pThis, methodName, buf, bufLen, response, flags);
        }
    }

    // Flags layout (from IDA): [0]=routing, [1]=mode, [2]=transport_success, [3]=eresult
    if (flags) {
        flags[2] = 1;  // transport success
        flags[3] = result.eresult;
    }

    return 1;
}

void CloudHooks::BeginShutdown() {
    g_shuttingDown.store(true, std::memory_order_release);
    g_shortcutTransportInstalled.store(false, std::memory_order_release);
    NativeShortcutCloud::Stop();
    g_shutdownCv.notify_all();
    CloudIntercept::SetNamespaceAppCallback({});
    g_lateDiscoveryQueue.Stop();
    GamesPlayedHook::Remove();
    if (g_statsSyncEnabled.load(std::memory_order_relaxed)) {
        LivePlaytime::DrainOnNetThread();
    }
    LivePlaytime::RemoveUserCapture();
    for (int i = 0; i < 300 && g_hookRefCount.load(std::memory_order_acquire) > 0; ++i)
        usleep(10000); // 10ms, up to 3s total

    // Join the poller before statics are destroyed. Wait bounded on its exit
    // signal: join() if it reached its end (instant), else detach if wedged in
    // curl rather than hang Steam's shutdown. See g_cloudPollerThread.
    if (g_cloudPollerThread.joinable()) {
        {
            std::unique_lock<std::mutex> lk(g_pollerExitMtx);
            g_pollerExitCv.wait_for(lk, std::chrono::seconds(5),
                [] { return g_pollerExited.load(std::memory_order_acquire); });
        }
        if (g_pollerExited.load(std::memory_order_acquire)) {
            g_cloudPollerThread.join();
        } else {
            LOG("[CloudHooks] poller wedged in network call -- detaching");
            g_cloudPollerThread.detach();
        }
    }

    // Same bounded-join discipline for the background seed thread.
    if (g_seedThread.joinable()) {
        {
            std::unique_lock<std::mutex> lk(g_seedExitMtx);
            g_seedExitCv.wait_for(lk, std::chrono::seconds(5),
                [] { return g_seedExited.load(std::memory_order_acquire); });
        }
        if (g_seedExited.load(std::memory_order_acquire)) {
            g_seedThread.join();
        } else {
            LOG("[CloudHooks] seed wedged in network call -- detaching");
            g_seedThread.detach();
        }
    }

    // The late-discovery worker normally exits immediately when its queue is
    // stopped. If its one active item is wedged in provider I/O, retain the
    // existing bounded-shutdown policy used by the seed and poller threads.
    if (g_lateDiscoveryStarted.load(std::memory_order_acquire) &&
        g_lateDiscoveryThread.joinable()) {
        {
            std::unique_lock<std::mutex> lk(g_lateDiscoveryExitMtx);
            g_lateDiscoveryExitCv.wait_for(lk, std::chrono::seconds(5),
                [] { return g_lateDiscoveryExited.load(std::memory_order_acquire); });
        }
        if (g_lateDiscoveryExited.load(std::memory_order_acquire)) {
            g_lateDiscoveryThread.join();
        } else {
            LOG("[CloudHooks] late-discovery worker wedged in network call -- detaching");
            g_lateDiscoveryThread.detach();
        }
    }

    if (g_statsSyncEnabled.load(std::memory_order_relaxed) &&
        g_initialized.load(std::memory_order_acquire)) {
        StatsStore::RefreshShortcutPlaytime();
        StatsHandlers::Shutdown();
    }
}
