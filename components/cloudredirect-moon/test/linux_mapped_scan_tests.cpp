#include "mapped_scan.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace {

void Check(bool ok, const char* msg) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::exit(1);
    }
}

} // namespace

int main() {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t total = page * 3;
    auto* raw = static_cast<uint8_t*>(
        mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Check(raw != MAP_FAILED, "mmap 3 pages");

    // Simulate a PT_LOAD gap in the middle page (like steamclient.so 0x3675000..0x3676000).
    Check(mprotect(raw + page, page, PROT_NONE) == 0, "create PROT_NONE gap page");

    const uintptr_t base = reinterpret_cast<uintptr_t>(raw);
    const auto ranges = MappedScan::ReadableRanges(base, total);
    Check(ranges.size() == 2, "two readable ranges around PROT_NONE gap");
    Check(ranges[0].start == base && ranges[0].end == base + page, "first readable range");
    Check(ranges[1].start == base + 2 * page && ranges[1].end == base + 3 * page, "second readable range");

    Check(MappedScan::IsReadable(base, page), "first page readable");
    Check(!MappedScan::IsReadable(base + page, 8), "gap page not readable");
    Check(!MappedScan::IsReadable(base, total), "span crossing gap not readable");
    Check(MappedScan::IsReadable(base + 2 * page, page), "third page readable");

    static const uint8_t kMissing[] = {0xDE, 0xAD, 0xBE, 0xEF, 0x42, 0x99};
    static const uint8_t kMaskAll[] = {1, 1, 1, 1, 1, 1};
    Check(MappedScan::FindBytes(base, total, kMissing, sizeof(kMissing)) == nullptr,
          "FindBytes misses cleanly across PROT_NONE gap without SIGSEGV");
    Check(MappedScan::FindMasked(base, total, kMissing, kMaskAll, sizeof(kMissing)) == nullptr,
          "FindMasked misses cleanly across PROT_NONE gap without SIGSEGV");

    static const uint8_t kSecondPagePat[] = {0x53, 0x48, 0x89, 0xFB, 0x11, 0x22};
    static const uint8_t kSecondPageMask[] = {1, 0, 1, 1, 0, 1};
    std::memcpy(raw + 2 * page + 137, kSecondPagePat, sizeof(kSecondPagePat));

    Check(MappedScan::FindBytes(base, total, kSecondPagePat, sizeof(kSecondPagePat)) == raw + 2 * page + 137,
          "FindBytes finds pattern after gap");
    static const uint8_t kWildQuery[] = {0x53, 0x00, 0x89, 0xFB, 0x00, 0x22};
    Check(MappedScan::FindMasked(base, total, kWildQuery, kSecondPageMask, sizeof(kWildQuery)) == raw + 2 * page + 137,
          "FindMasked finds wildcarded pattern after gap");

    // Leading wildcard anchor case
    static const uint8_t kLeadWildBytes[] = {0x00, 0x48, 0x89, 0xFB};
    static const uint8_t kLeadWildMask[] = {0, 1, 1, 1};
    Check(MappedScan::FindMasked(base, total, kLeadWildBytes, kLeadWildMask, sizeof(kLeadWildBytes)) == raw + 2 * page + 137,
          "FindMasked handles leading wildcard");

    munmap(raw, total);
    std::puts("MappedScan: PASS");
    return 0;
}
