#pragma once

#include "rpc_handlers.h"

#include <charconv>
#include <string_view>

namespace ShortcutCloudRouting {

enum class Slot { None, ProtoReply, RawReply, Notification };
enum class Route { Steam, Block, Dispatch };

inline constexpr bool IsShortcut(uint32_t appId) noexcept {
    return (appId & 0x80000000u) != 0;
}

inline bool IsCloudTraffic(std::string_view method) noexcept {
    return method.starts_with("Cloud.") || method.starts_with("CloudClient.") ||
           method == CloudIntercept::RPC_SYNC_STATS;
}

struct Schema {
    uint32_t appField = 0;
    Slot handledBy = Slot::None;
};

inline Schema GetSchema(std::string_view method) noexcept {
    using namespace CloudIntercept;
    if (method == RPC_COMMIT_UPLOAD) return {2, Slot::ProtoReply};
    if (method == RPC_GET_CHANGELIST || method == RPC_LAUNCH_INTENT ||
        method == RPC_SUSPEND_SESSION || method == RPC_RESUME_SESSION ||
        method == RPC_QUOTA_USAGE || method == RPC_BEGIN_BATCH || method == RPC_BEGIN_UPLOAD ||
        method == RPC_COMPLETE_BATCH || method == RPC_FILE_DOWNLOAD || method == RPC_DELETE_FILE)
        return {1, Slot::ProtoReply};
    if (method == RPC_EXIT_SYNC || method == RPC_CONFLICT) return {1, Slot::Notification};

    // Known fields on methods we don't implement. Other integer fields may be
    // client IDs, UGC IDs, timestamps, etc.; don't guess an app ID for them.
    if (method == "Cloud.CompleteAppUploadBatch#1" || method == "CloudClient.NotifyAppStateChange#1" ||
        method == "Cloud.BeginHTTPUpload#1" || method == "Cloud.BeginUGCUpload#1" ||
        method == "Cloud.GetSingleFileInfo#1" || method == "Cloud.ShareFile#1" ||
        method == "Cloud.EnumerateUserFiles#1" || method == RPC_SYNC_STATS)
        return {1};
    if (method == "Cloud.CommitHTTPUpload#1" || method == "Cloud.CommitUGCUpload#1" ||
        method == "Cloud.GetFileDetails#1" || method == "Cloud.Delete#1")
        return {2};
    return {};
}

struct Shortcut {
    uint32_t appId = 0;
    bool dispatchable = false;
};

inline Route Select(Shortcut shortcut, bool authorized) noexcept {
    if (!shortcut.appId) return Route::Steam;
    return shortcut.dispatchable && authorized ? Route::Dispatch : Route::Block;
}

inline uint32_t DecimalId(std::string_view text) noexcept {
    if (text.empty()) return 0;
    uint32_t value = 0;
    const auto end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    return ec == std::errc{} && ptr == end ? value : 0;
}

// The transfer notification has no appid field, but our own HTTP URLs carry
// the account and app ID as fixed path components, before the encoded filename.
inline uint32_t LoopbackTransferApp(std::string_view host, std::string_view path) noexcept {
    if (!host.starts_with("127.0.0.1:")) return 0;
    const auto port = DecimalId(host.substr(10));
    if (!port || port > 65535) return 0;
    if (path.starts_with("/upload/")) path.remove_prefix(8);
    else if (path.starts_with("/download/")) path.remove_prefix(10);
    else return 0;
    const auto accountEnd = path.find('/');
    if (accountEnd == path.npos || !DecimalId(path.substr(0, accountEnd))) return 0;
    path.remove_prefix(accountEnd + 1);
    const auto appEnd = path.find('/');
    return appEnd != path.npos && appEnd + 1 < path.size() ? DecimalId(path.substr(0, appEnd)) : 0;
}

// Retain positive shortcut evidence even if the rest of the wire message is
// malformed. PB::Parse is intentionally lenient, so don't use its partial
// result to authorize dispatch. A transport hint may quarantine, never authorize.
inline Shortcut Identify(std::string_view method, Slot slot, const uint8_t* data, size_t size,
                         uint32_t routingAppId = 0) noexcept {
    if (!IsCloudTraffic(method)) return {};
    Shortcut shortcut{IsShortcut(routingAppId) ? routingAppId : 0, false};
    const Schema schema = GetSchema(method);
    const bool transfer = method == CloudIntercept::RPC_TRANSFER_REPORT;
    if (!data || (!schema.appField && !transfer)) return shortcut;

    auto consumeVarint = [&data, &size](uint64_t& value) {
        const size_t n = PB::DecodeVarint(data, size, value);
        if (!n || (n == 10 && data[9] > 1)) return false;
        data += n;
        size -= n;
        return true;
    };
    uint32_t bodyAppId = 0;
    bool seen = false, ambiguous = false;
    std::string_view host, path;
    while (size) {
        uint64_t tag = 0, value = 0;
        if (!consumeVarint(tag) || tag < 8 || (tag >> 3) > 0x1fffffffu) return shortcut;
        const auto field = tag >> 3;
        const auto wire = tag & 7;
        if (wire == PB::Varint) {
            if (!consumeVarint(value)) return shortcut;
            if (field == schema.appField && value <= UINT32_MAX) {
                bodyAppId = static_cast<uint32_t>(value);
                if (IsShortcut(bodyAppId) && !shortcut.appId) shortcut.appId = bodyAppId;
            }
        } else {
            if (wire == PB::Fixed32) value = 4;
            else if (wire == PB::Fixed64) value = 8;
            else if (wire != PB::LengthDelimited || !consumeVarint(value)) return shortcut;
            if (value > size) return shortcut;
            if (transfer && wire == PB::LengthDelimited && (field == 1 || field == 2)) {
                (field == 1 ? host : path) = {reinterpret_cast<const char*>(data), static_cast<size_t>(value)};
                const auto appId = LoopbackTransferApp(host, path);
                if (IsShortcut(appId) && !shortcut.appId) shortcut.appId = appId;
            }
            data += static_cast<size_t>(value);
            size -= static_cast<size_t>(value);
        }
        if (field == schema.appField) {
            ambiguous |= seen || wire != PB::Varint || value > UINT32_MAX;
            seen = true;
        }
    }

    shortcut.dispatchable = IsShortcut(bodyAppId) && bodyAppId == shortcut.appId &&
                            !ambiguous && slot != Slot::None && slot == schema.handledBy;
    return shortcut;
}

} // namespace ShortcutCloudRouting
