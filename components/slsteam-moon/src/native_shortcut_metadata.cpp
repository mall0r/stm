#include "native_shortcut_metadata.hpp"

#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
#include <atomic>
#include <cstring>
#include <limits>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {

using namespace NativeShortcutMetadata;
using OriginalUfs = const void* (*)(void*, uint32_t);
using OriginalQuota = uint64_t (*)(void*, uint32_t, uint32_t, const char*, uint64_t);
using OriginalFileLimit = int32_t (*)(void*, uint32_t, uint32_t, const char*, int32_t);

struct Profile {
    uintptr_t ufsRva;
    uintptr_t quotaRva;
    uintptr_t limitRva;
    unsigned char buildId[20];
};

constexpr Profile kProfiles[] = {
    {
        0x11a9fe0, 0x116ae60, 0x116ada0,
        {0x59, 0x23, 0x1c, 0x09, 0x66, 0xe5, 0x7d, 0x25, 0xc8, 0x29,
         0xdc, 0xab, 0xf8, 0x94, 0x50, 0xfc, 0xa5, 0x3f, 0x9b, 0x37},
    },
    {
        0x108a8a0, 0x104fde0, 0x104fd20,
        {0x92, 0xe5, 0xae, 0xd0, 0x5c, 0x3e, 0x82, 0x89, 0x96, 0xe0,
         0xc7, 0xc9, 0x7a, 0x9b, 0x2a, 0xad, 0x41, 0x80, 0x2d, 0xf9},
    },
};
static_assert((kProfiles[0].limitRva >> 12) == (kProfiles[0].quotaRva >> 12));
static_assert((kProfiles[1].limitRva >> 12) == (kProfiles[1].quotaRva >> 12));
constexpr unsigned char kLimitEntry[] = {0x55, 0x53, 0x44, 0x89, 0xc3, 0x48, 0x83, 0xec, 0x08};
constexpr unsigned char kUfsEntry[] = {0x55, 0x89, 0xf5, 0x53, 0x48, 0x83, 0xec, 0x08};
constexpr unsigned char kQuotaEntry[] = {0x55, 0x53, 0x4c, 0x89, 0xc3, 0x48, 0x83, 0xec, 0x08};

constinit std::atomic<uintptr_t> g_base{0};
constinit std::atomic<BorrowUfs> g_borrow{nullptr};
constinit std::atomic<ReadQuota> g_quota{nullptr};
constinit std::atomic_flag g_seen = ATOMIC_FLAG_INIT;
OriginalUfs g_originalUfs = nullptr;
OriginalQuota g_originalQuota = nullptr;
OriginalFileLimit g_originalLimit = nullptr;

const void* UfsEntry(void* cache, uint32_t app) {
    if (app & 0x80000000u) {
        if (const auto borrow = g_borrow.load(std::memory_order_acquire))
            if (const auto* tree = borrow(app)) return tree;
    }
    return g_originalUfs(cache, app);
}

uint64_t QuotaEntry(void* cache, uint32_t app, uint32_t section, const char* key, uint64_t fallback) {
    if ((app & 0x80000000u) && section == 10 && key &&
        (std::strcmp(key, "quota") == 0 || std::strcmp(key, "maxnumfiles") == 0)) {
        if (const auto quota = g_quota.load(std::memory_order_acquire)) {
            uint64_t value;
            if (quota(app, section, key, &value)) return value;
        }
    }
    return g_originalQuota(cache, app, section, key, fallback);
}

// AutoCloud's file admission check uses the signed 32-bit accessor, not
// the wide accessor used when reporting quota. A zero limit drops every file.
int32_t LimitEntry(void* cache, uint32_t app, uint32_t section, const char* key, int32_t fallback) {
    if ((app & 0x80000000u) && section == 10 && key && std::strcmp(key, "maxnumfiles") == 0) {
        if (const auto quota = g_quota.load(std::memory_order_acquire)) {
            uint64_t value;
            if (quota(app, section, key, &value) && value <= INT32_MAX) return static_cast<int32_t>(value);
        }
    }
    return g_originalLimit(cache, app, section, key, fallback);
}

// The loader already mapped this ELF. Match a supported image and verify that
// every compared instruction is inside a file-backed executable PT_LOAD.
const Profile* MatchProfile(uintptr_t base) noexcept {
    if (!base) return nullptr;
    const auto* elf = reinterpret_cast<const ElfW(Ehdr)*>(base);
    if (std::memcmp(elf->e_ident, ELFMAG, SELFMAG) != 0 || elf->e_ident[EI_CLASS] != ELFCLASS64 ||
        elf->e_ident[EI_DATA] != ELFDATA2LSB || elf->e_type != ET_DYN || elf->e_machine != EM_X86_64 ||
        elf->e_phoff != sizeof(ElfW(Ehdr)) || elf->e_phentsize != sizeof(ElfW(Phdr)) ||
        !elf->e_phnum || elf->e_phnum > 16) return nullptr;
    const auto* phdr = reinterpret_cast<const ElfW(Phdr)*>(base + elf->e_phoff);
    const auto inLoad = [&](uintptr_t addr, size_t size, unsigned flags) {
        for (size_t i = 0; i < elf->e_phnum; ++i) {
            const auto& ph = phdr[i];
            if (ph.p_type == PT_LOAD && ph.p_vaddr <= addr && (ph.p_flags & flags) == flags &&
                addr - ph.p_vaddr <= ph.p_filesz && size <= ph.p_filesz - (addr - ph.p_vaddr)) return true;
        }
        return false;
    };
    constexpr uintptr_t kNote = 0x2a8;
    constexpr unsigned char kNoteHead[] = {4, 0, 0, 0, 20, 0, 0, 0, NT_GNU_BUILD_ID, 0, 0, 0, 'G', 'N', 'U', 0};
    if (!inLoad(kNote, sizeof(kNoteHead) + sizeof(Profile::buildId), PF_R) ||
        std::memcmp(reinterpret_cast<const void*>(base + kNote), kNoteHead, sizeof(kNoteHead)) != 0)
        return nullptr;
    for (const auto& profile : kProfiles) {
        if (std::memcmp(reinterpret_cast<const void*>(base + kNote + sizeof(kNoteHead)),
                        profile.buildId, sizeof(profile.buildId)) != 0)
            continue;
        if (inLoad(profile.ufsRva, sizeof(kUfsEntry), PF_R | PF_X) &&
            std::memcmp(reinterpret_cast<const void*>(base + profile.ufsRva), kUfsEntry, sizeof(kUfsEntry)) == 0 &&
            inLoad(profile.limitRva, sizeof(kLimitEntry), PF_R | PF_X) &&
            std::memcmp(reinterpret_cast<const void*>(base + profile.limitRva), kLimitEntry, sizeof(kLimitEntry)) == 0 &&
            inLoad(profile.quotaRva, sizeof(kQuotaEntry), PF_R | PF_X) &&
            std::memcmp(reinterpret_cast<const void*>(base + profile.quotaRva), kQuotaEntry, sizeof(kQuotaEntry)) == 0)
            return &profile;
        return nullptr;
    }
    return nullptr;
}

[[maybe_unused]] bool Compatible(uintptr_t base) noexcept {
    return MatchProfile(base) != nullptr;
}

bool Relative(uintptr_t at, uintptr_t target, int32_t& disp) noexcept {
    const auto distance = static_cast<int64_t>(target) - static_cast<int64_t>(at + 5);
    if (distance < INT32_MIN || distance > INT32_MAX) return false;
    disp = static_cast<int32_t>(distance);
    return true;
}

void AbsoluteJump(unsigned char* where, uintptr_t to) noexcept {
    // RIP-indirect tail jump preserves both argument registers and flags.
    static constexpr unsigned char op[] = {0xff, 0x25, 0, 0, 0, 0};
    std::memcpy(where, op, sizeof(op));
    std::memcpy(where + sizeof(op), &to, sizeof(to));
}

// No MAP_FIXED: an occupied range never replaces a neighboring mapping.
unsigned char* ReserveNear(uintptr_t base, const Profile& profile, size_t pageSize) noexcept {
    constexpr uintptr_t step = 0x4000000;
    for (uintptr_t i = 1; i <= 16 && base > i * step; ++i) {
        auto* result = mmap(reinterpret_cast<void*>(base - i * step), pageSize,
                            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (result == MAP_FAILED) continue;
        int32_t ufs, quota;
        const auto addr = reinterpret_cast<uintptr_t>(result);
        if (Relative(base + profile.ufsRva, addr, ufs) && Relative(base + profile.quotaRva, addr + 32, quota))
            return static_cast<unsigned char*>(result);
        munmap(result, pageSize);
    }
    return nullptr;
}

struct Site {
    unsigned char* address;
    const unsigned char* original;
    size_t length;
    int32_t disp;
    void Write() const noexcept {
        address[0] = 0xe9;
        std::memcpy(address + 1, &disp, sizeof(disp));
        std::memset(address + 5, 0x90, length - 5);
    }
};

bool Arm(uintptr_t base) noexcept {
    const auto* profile = MatchProfile(base);
    if (!profile) return false;
    const long page = sysconf(_SC_PAGESIZE);
    if (page != 4096) return false;
    auto* buffer = ReserveNear(base, *profile, page);
    if (!buffer) return false;
    Site ufs{reinterpret_cast<unsigned char*>(base + profile->ufsRva), kUfsEntry, sizeof(kUfsEntry), 0};
    Site quota{reinterpret_cast<unsigned char*>(base + profile->quotaRva), kQuotaEntry, sizeof(kQuotaEntry), 0};
    Site limit{reinterpret_cast<unsigned char*>(base + profile->limitRva), kLimitEntry, sizeof(kLimitEntry), 0};
    const auto fail = [&] { munmap(buffer, page); return false; };
    if (!Relative(base + profile->ufsRva, reinterpret_cast<uintptr_t>(buffer), ufs.disp) ||
        !Relative(base + profile->quotaRva, reinterpret_cast<uintptr_t>(buffer + 32), quota.disp) ||
        !Relative(base + profile->limitRva, reinterpret_cast<uintptr_t>(buffer + 128), limit.disp)) return fail();
    AbsoluteJump(buffer, reinterpret_cast<uintptr_t>(&UfsEntry));
    AbsoluteJump(buffer + 32, reinterpret_cast<uintptr_t>(&QuotaEntry));
    AbsoluteJump(buffer + 128, reinterpret_cast<uintptr_t>(&LimitEntry));
    // Whole position-independent instructions only. Resume before Steam's first
    // RIP-relative access so it still refers to its own original globals.
    std::memcpy(buffer + 64, ufs.original, ufs.length);
    AbsoluteJump(buffer + 64 + ufs.length, base + profile->ufsRva + ufs.length);
    std::memcpy(buffer + 96, quota.original, quota.length);
    AbsoluteJump(buffer + 96 + quota.length, base + profile->quotaRva + quota.length);
    std::memcpy(buffer + 160, limit.original, limit.length);
    AbsoluteJump(buffer + 160 + limit.length, base + profile->limitRva + limit.length);
    if (mprotect(buffer, page, PROT_READ | PROT_EXEC) != 0) return fail();
    auto* ufsPage = reinterpret_cast<void*>((base + profile->ufsRva) & ~uintptr_t(page - 1));
    auto* quotaPage = reinterpret_cast<void*>((base + profile->quotaRva) & ~uintptr_t(page - 1));
    // Steam's first mapping is not callable yet. Never do these writes from a
    // late preload or after both Steam libraries have been discovered by polling.
    if (mprotect(ufsPage, page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return fail();
    if (mprotect(quotaPage, page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        mprotect(ufsPage, page, PROT_READ | PROT_EXEC);
        return fail();
    }
    g_originalUfs = reinterpret_cast<OriginalUfs>(buffer + 64);
    g_originalQuota = reinterpret_cast<OriginalQuota>(buffer + 96);
    g_originalLimit = reinterpret_cast<OriginalFileLimit>(buffer + 160);
    ufs.Write();
    quota.Write();
    limit.Write();
    const bool resealedUfs = mprotect(ufsPage, page, PROT_READ | PROT_EXEC) == 0;
    const bool resealedQuota = mprotect(quotaPage, page, PROT_READ | PROT_EXEC) == 0;
    if (!resealedUfs || !resealedQuota) {
        // Nothing can use the detours yet. Restore any still-writable entry;
        // a resealed entry can safely retain its stock-only trampoline.
        if (!resealedUfs) {
            std::memcpy(ufs.address, ufs.original, ufs.length);
            mprotect(ufsPage, page, PROT_READ | PROT_EXEC);
        }
        if (!resealedQuota) {
            std::memcpy(quota.address, quota.original, quota.length);
            std::memcpy(limit.address, limit.original, limit.length);
            mprotect(quotaPage, page, PROT_READ | PROT_EXEC);
        }
        return false;
    }
    g_base.store(base, std::memory_order_release);
    return true;
}

} // namespace
#endif

namespace NativeShortcutMetadata {

bool ObserveFirstClientMapping(const link_map& image) noexcept {
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    if (g_seen.test_and_set(std::memory_order_acq_rel)) return false;
    return Arm(image.l_addr);
#else
    (void)image;
    return false;
#endif
}

void ObserveClientClose(const link_map& image) noexcept {
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    const auto base = g_base.load(std::memory_order_acquire);
    if (base && image.l_addr == base) {
        g_base.store(0, std::memory_order_release);
        g_borrow.store(nullptr, std::memory_order_release);
        g_quota.store(nullptr, std::memory_order_release);
    }
#else
    (void)image;
#endif
}

extern "C" bool slsteam_shortcut_metadata_v1(uintptr_t steamclientBase, BorrowUfs borrow, ReadQuota quota) noexcept {
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    if (!steamclientBase || g_base.load(std::memory_order_acquire) != steamclientBase || !!borrow != !!quota)
        return false;
    g_borrow.store(borrow, std::memory_order_release);
    g_quota.store(quota, std::memory_order_release);
    return true;
#else
    (void)steamclientBase;
    (void)borrow;
    (void)quota;
    return false;
#endif
}

} // namespace NativeShortcutMetadata
