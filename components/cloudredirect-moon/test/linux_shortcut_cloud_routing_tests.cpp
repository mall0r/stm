#include "shortcut_cloud_routing.h"

#include <cstdio>

int main() {
    using namespace CloudIntercept;
    using namespace ShortcutCloudRouting;
    constexpr uint32_t shortcutApp = 0xf0000001u;
    constexpr uint32_t otherShortcut = 0xf0000002u;
    constexpr uint32_t steamApp = 440;
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s\n", name);
            ++failures;
        }
    };
    auto identify = [](const char* method, Slot slot, const PB::Writer& body, uint32_t hint = 0) {
        return Identify(method, slot, body.Data().data(), body.Size(), hint);
    };
    auto blocked = [&](Shortcut id, const char* name) {
        check(Select(id, true) == Route::Block && Select(id, false) == Route::Block, name);
    };

    PB::Writer shortcut, steam;
    shortcut.WriteVarint(1, shortcutApp);
    steam.WriteVarint(1, steamApp);
    for (const char* method : {RPC_GET_CHANGELIST, RPC_LAUNCH_INTENT, RPC_QUOTA_USAGE,
                               RPC_BEGIN_BATCH, RPC_BEGIN_UPLOAD, RPC_COMPLETE_BATCH,
                               RPC_FILE_DOWNLOAD, RPC_DELETE_FILE, RPC_SUSPEND_SESSION,
                               RPC_RESUME_SESSION}) {
        const auto local = identify(method, Slot::ProtoReply, shortcut);
        check(local.appId == shortcutApp && Select(local, true) == Route::Dispatch, method);
        check(Select(local, false) == Route::Block, "disabled/unready/shutdown never selects Steam");
        blocked(identify(method, Slot::RawReply, shortcut), "raw/Web API reply is never passed through or parsed");
        check(Select(identify(method, Slot::ProtoReply, steam), true) == Route::Steam,
              "ordinary Steam apps keep the existing hook path");
    }
    PB::Writer commit;
    commit.WriteVarint(1, 1);  // transfer_succeeded, not appid
    commit.WriteVarint(2, shortcutApp);
    check(Select(identify(RPC_COMMIT_UPLOAD, Slot::ProtoReply, commit), true) == Route::Dispatch,
          "commit upload uses field 2");
    blocked(identify(RPC_COMMIT_UPLOAD, Slot::RawReply, commit), "raw commit uses field 2 too");
    blocked(identify("Cloud.GetFileDetails#1", Slot::ProtoReply, commit), "known unsupported method uses field 2");

    for (const char* method : {RPC_EXIT_SYNC, RPC_CONFLICT}) {
        const auto notification = identify(method, Slot::Notification, shortcut);
        check(Select(notification, true) == Route::Dispatch, method);
        check(Select(notification, false) == Route::Block, "unauthorized notification is consumed");
        blocked(identify(method, Slot::ProtoReply, shortcut), "known notification in the wrong slot");
    }
    for (const char* method : {"Cloud.CompleteAppUploadBatch#1", "CloudClient.NotifyAppStateChange#1", RPC_SYNC_STATS}) {
        blocked(identify(method, Slot::Notification, shortcut), method);
        check(Select(identify(method, Slot::Notification, steam), false) == Route::Steam,
              "Steam app telemetry and notifications keep their prior path");
    }
    PB::Writer report;
    report.WriteString(1, "127.0.0.1:12345");
    report.WriteString(2, "/download/77/4026531841/save.dat");
    blocked(identify(RPC_TRANSFER_REPORT, Slot::Notification, report), "shortcut loopback transfer report");
    report = {};
    report.WriteString(1, "127.0.0.1:12345");
    report.WriteString(2, "/upload/77/440/4026531841");
    check(Select(identify(RPC_TRANSFER_REPORT, Slot::Notification, report), true) == Route::Steam,
          "high-bit-looking filename is not an app ID");

    for (const Slot slot : {Slot::ProtoReply, Slot::RawReply, Slot::Notification}) {
        blocked(identify("Cloud.FutureMethod#1", slot, {}, shortcutApp), "unknown method with shortcut routing hint");
        blocked(identify(RPC_GET_CHANGELIST, slot, {}, shortcutApp), "missing body with shortcut routing hint");
        blocked(identify(RPC_GET_CHANGELIST, slot, steam, shortcutApp), "Steam body doesn't override shortcut routing hint");
    }
    check(Select(identify(RPC_GET_CHANGELIST, Slot::ProtoReply, shortcut, shortcutApp), true) == Route::Dispatch,
          "consistent routing hint doesn't prevent dispatch");
    blocked(identify(RPC_GET_CHANGELIST, Slot::ProtoReply, shortcut, otherShortcut), "conflicting shortcut IDs block");
    check(Select(identify("Cloud.FutureMethod#1", Slot::ProtoReply, shortcut), true) == Route::Steam,
          "unknown schema doesn't treat its first integer as appid");
    check(Select(identify("Player.GetLastPlayedTimes#1", Slot::ProtoReply, shortcut, shortcutApp), true) == Route::Steam,
          "unrelated services ignore shortcut hints");

    auto malformed = shortcut.Data();
    malformed.push_back(0x80);  // truncated trailing tag
    blocked(Identify(RPC_FILE_DOWNLOAD, Slot::ProtoReply, malformed.data(), malformed.size()),
            "malformed request retains shortcut evidence without dispatch");
    auto duplicate = steam;
    duplicate.WriteVarint(1, shortcutApp);
    blocked(identify(RPC_FILE_DOWNLOAD, Slot::ProtoReply, duplicate), "later duplicate cannot hide a shortcut");
    duplicate = shortcut;
    duplicate.WriteVarint(1, steamApp);
    blocked(identify(RPC_FILE_DOWNLOAD, Slot::ProtoReply, duplicate), "earlier duplicate cannot hide a shortcut");
    PB::Writer unrelated;
    unrelated.WriteVarint(1, (1ULL << 32) | shortcutApp);
    unrelated.WriteVarint(2, shortcutApp);
    check(Select(identify(RPC_GET_CHANGELIST, Slot::ProtoReply, unrelated), true) == Route::Steam,
          "oversized app field and unrelated CN cannot alias a shortcut");
    unrelated = {};
    unrelated.WriteFixed32(1, shortcutApp);
    check(Select(identify(RPC_GET_CHANGELIST, Slot::ProtoReply, unrelated), true) == Route::Steam,
          "appid requires the schema's wire type");
    check(Select(identify("Cloud.ClientLogUploadCheck#1", Slot::Notification, shortcut), true) == Route::Steam,
          "a high-bit client ID is not an app ID");
    return failures ? 1 : 0;
}
