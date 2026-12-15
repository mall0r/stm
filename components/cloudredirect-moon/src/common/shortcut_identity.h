#pragma once

#include "sha256_hmac.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace ShortcutIdentity {

inline constexpr uint32_t kMinCloudId = 0x80000000u;
inline constexpr uint32_t kMaxCloudId = 0xFFFFFFFEu; // 0xFFFFFFFF is CloudProviderBase::kNoAppId
inline constexpr size_t kMaxKeyBytes = 256;
inline constexpr size_t kMaxNameBytes = 256;

inline constexpr bool IsValidCloudId(uint32_t id) noexcept {
    return id >= kMinCloudId && id <= kMaxCloudId;
}

inline bool IsValidKey(std::string_view key) noexcept {
    if (key.empty() || key.size() > kMaxKeyBytes) return false;
    if (key.front() == ' ' || key.back() == ' ') return false;
    bool prevSpace = false;
    for (const unsigned char c : key) {
        if (c < 0x20 || c == 0x7F) return false;
        if (c == ' ') {
            if (prevSpace) return false;
            prevSpace = true;
        } else {
            prevSpace = false;
        }
    }
    return true;
}

inline bool IsValidDisplayName(std::string_view name) noexcept {
    if (name.size() > kMaxNameBytes) return false;
    for (const unsigned char c : name) {
        if (c < 0x20 || c == 0x7F) return false;
    }
    return true;
}

// Locale-independent UTF-8 normalization (must match Lumen's cloudgames.lua bit-for-bit).
// - Strips trademark symbols (TM, (R), (C)) and apostrophes (', `, curly quotes)
// - Lowercases ASCII A-Z and Latin-1 accented uppercase letters (U+00C0..U+00D6, U+00D8..U+00DE)
// - Maps ASCII punctuation/whitespace and UTF-8 dashes/quotes/NBSP to collapsed single spaces
// - Preserves all other UTF-8 multibyte letters (Portuguese, CJK, Cyrillic, etc.)
inline std::string NormalizeKey(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    bool pendingSpace = false;

    const auto emitByte = [&](unsigned char b) {
        if (pendingSpace && !out.empty()) out.push_back(' ');
        pendingSpace = false;
        out.push_back(static_cast<char>(b));
    };

    for (size_t i = 0; i < name.size();) {
        const unsigned char b0 = static_cast<unsigned char>(name[i]);

        // 3-byte UTF-8 punctuation / trademark symbols
        if (b0 == 0xE2 && i + 2 < name.size()) {
            const unsigned char b1 = static_cast<unsigned char>(name[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(name[i + 2]);
            // ™ (E2 84 A2), ‘ (E2 80 98), ’ (E2 80 99) -> strip
            if ((b1 == 0x84 && b2 == 0xA2) ||
                (b1 == 0x80 && (b2 == 0x98 || b2 == 0x99))) {
                i += 3;
                continue;
            }
            // – (E2 80 93), — (E2 80 94), “ (E2 80 9C), ” (E2 80 9D) -> separator
            if (b1 == 0x80 && (b2 == 0x93 || b2 == 0x94 || b2 == 0x9C || b2 == 0x9D)) {
                if (!out.empty()) pendingSpace = true;
                i += 3;
                continue;
            }
        }

        // 2-byte UTF-8 symbols & Latin-1 uppercase accented letters
        if (b0 == 0xC2 && i + 1 < name.size()) {
            const unsigned char b1 = static_cast<unsigned char>(name[i + 1]);
            // ® (C2 AE), © (C2 A9) -> strip
            if (b1 == 0xAE || b1 == 0xA9) {
                i += 2;
                continue;
            }
            // NBSP (C2 A0) -> separator
            if (b1 == 0xA0) {
                if (!out.empty()) pendingSpace = true;
                i += 2;
                continue;
            }
        }
        if (b0 == 0xC3 && i + 1 < name.size()) {
            const unsigned char b1 = static_cast<unsigned char>(name[i + 1]);
            // À-Ö (C3 80..96), Ø-Þ (C3 98..9E) -> lowercase (+0x20)
            if ((b1 >= 0x80 && b1 <= 0x96) || (b1 >= 0x98 && b1 <= 0x9E)) {
                emitByte(0xC3);
                out.push_back(static_cast<char>(b1 + 0x20));
                i += 2;
                continue;
            }
        }

        // ASCII
        if (b0 < 0x80) {
            if (b0 >= 'A' && b0 <= 'Z') {
                emitByte(static_cast<unsigned char>(b0 + ('a' - 'A')));
            } else if ((b0 >= 'a' && b0 <= 'z') || (b0 >= '0' && b0 <= '9')) {
                emitByte(b0);
            } else if (b0 == '\'' || b0 == '`') {
                // strip apostrophe
            } else {
                if (!out.empty()) pendingSpace = true;
            }
            ++i;
            continue;
        }

        // Other UTF-8 multibyte bytes preserved as-is
        emitByte(b0);
        ++i;
    }

    return out;
}

inline uint32_t DeriveCloudId(std::string_view normalizedKey) {
    if (!IsValidKey(normalizedKey)) return 0;
    std::string input;
    input.reserve(16 + normalizedKey.size());
    input.append("stm-shortcut-v1:");
    input.append(normalizedKey);
    const auto digest = crypto::Sha256(input);
    const uint32_t raw = (static_cast<uint32_t>(digest[0]) << 24) |
                         (static_cast<uint32_t>(digest[1]) << 16) |
                         (static_cast<uint32_t>(digest[2]) << 8) |
                         static_cast<uint32_t>(digest[3]);
    return kMinCloudId | (raw % 0x7FFFFFFFu);
}

inline uint32_t DeriveCloudIdFromName(std::string_view name) {
    return DeriveCloudId(NormalizeKey(name));
}

} // namespace ShortcutIdentity
