#pragma once

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace MappedScan {

struct Range {
    uintptr_t start;
    uintptr_t end;
};

// Enumerate readable VMAs from /proc/self/maps intersecting [base, base + size),
// clamped to that window. Steam's loader can leave unmapped gaps between PT_LOAD
// segments (e.g. between RELRO and .data), so scanning the raw [base, base+size)
// span directly faults with SIGSEGV if a pattern scan reaches the gap.
inline std::vector<Range> ReadableRanges(uintptr_t base, size_t size) {
    std::vector<Range> ranges;
    if (!base || !size) return ranges;

    const uintptr_t limit = (size > UINTPTR_MAX - base) ? UINTPTR_MAX : base + size;
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return ranges;

    char line[1024];
    while (std::fgets(line, sizeof(line), f)) {
        uintptr_t start = 0;
        uintptr_t end = 0;
        char perms[5] = {};
        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s", &start, &end, perms) == 3 &&
            perms[0] == 'r' && end > base && start < limit) {
            const uintptr_t lo = std::max(start, base);
            const uintptr_t hi = std::min(end, limit);
            if (hi > lo) {
                if (!ranges.empty() && ranges.back().end == lo) {
                    ranges.back().end = hi;
                } else {
                    ranges.push_back({lo, hi});
                }
            }
        }
        if (!std::strchr(line, '\n')) {
            int ch;
            do { ch = std::fgetc(f); } while (ch != '\n' && ch != EOF);
        }
    }
    std::fclose(f);
    return ranges;
}

inline bool IsReadable(uintptr_t addr, size_t len) {
    if (!addr || !len || len > UINTPTR_MAX - addr) return false;
    const auto ranges = ReadableRanges(addr, len);
    return ranges.size() == 1 && ranges[0].start == addr && ranges[0].end == addr + len;
}

inline void* FindBytes(uintptr_t base, size_t size, const uint8_t* pattern, size_t len) {
    if (!pattern || !len || size < len) return nullptr;
    const auto ranges = ReadableRanges(base, size);
    const uint8_t first = pattern[0];
    for (const auto& r : ranges) {
        if (r.end - r.start < len) continue;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(r.start);
        const uint8_t* last = reinterpret_cast<const uint8_t*>(r.end) - len;
        while (p <= last) {
            const uint8_t* hit = static_cast<const uint8_t*>(
                std::memchr(p, first, static_cast<size_t>(last - p) + 1));
            if (!hit) break;
            if (std::memcmp(hit, pattern, len) == 0)
                return const_cast<uint8_t*>(hit);
            p = hit + 1;
        }
    }
    return nullptr;
}

inline void* FindMasked(uintptr_t base, size_t size,
                        const uint8_t* bytes, const uint8_t* mask, size_t len) {
    if (!bytes || !mask || !len || size < len) return nullptr;

    size_t anchor = len;
    for (size_t i = 0; i < len; ++i) {
        if (mask[i]) {
            anchor = i;
            break;
        }
    }

    const auto ranges = ReadableRanges(base, size);
    for (const auto& r : ranges) {
        if (r.end - r.start < len) continue;
        const uint8_t* start = reinterpret_cast<const uint8_t*>(r.start);
        const uint8_t* last = reinterpret_cast<const uint8_t*>(r.end) - len;
        if (anchor == len) return const_cast<uint8_t*>(start);

        const uint8_t* p = start;
        while (p <= last) {
            const uint8_t* hit = static_cast<const uint8_t*>(
                std::memchr(p + anchor, bytes[anchor], static_cast<size_t>(last - p) + 1));
            if (!hit) break;
            const uint8_t* cand = hit - anchor;
            bool match = true;
            for (size_t i = 0; i < len; ++i) {
                if (mask[i] && cand[i] != bytes[i]) {
                    match = false;
                    break;
                }
            }
            if (match) return const_cast<uint8_t*>(cand);
            p = cand + 1;
        }
    }
    return nullptr;
}

} // namespace MappedScan
