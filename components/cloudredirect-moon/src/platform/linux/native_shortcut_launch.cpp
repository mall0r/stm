#include "native_shortcut_launch.h"
#include "native_shortcut_ufs.h"

#if defined(__linux__) && defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <elf.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {

using Eligible = bool (*)(uint32_t) noexcept;
using Predicate = bool (*)(const void*) noexcept;

constexpr uintptr_t kPageSize = 0x1000;
constexpr size_t kTaskAppId = 0x354;
constexpr uintptr_t kShortcutSlot = 0x190;

// The two R_X86_64_RELATIVE relocations with addend `predicate` in the stock
// file's .rela.dyn. The addresses below are Itanium vtable address points,
// not the start of the RTTI header. These builds do not use RELR here.
struct Table {
    uintptr_t addressPoint;
    uintptr_t typeInfo;
    uintptr_t typeGetter;
    uintptr_t rela;
    constexpr uintptr_t Slot() const noexcept { return addressPoint + kShortcutSlot; }
};

constexpr unsigned char kTaskEntry[] = {
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x55, 0x53, 0x48, 0x89, 0xfb,
}; // mov rbx, rdi
constexpr unsigned char kTaskRead[] = {0x8b, 0xb3, 0x54, 0x03, 0x00, 0x00};
constexpr unsigned char kOriginal[] = {
    0x48, 0x83, 0xec, 0x08, 0x48, 0x8b, 0x07, 0xff, 0x90, 0x40, 0x01, 0x00, 0x00,
    0x3d, 0x00, 0x00, 0x00, 0x40, 0x0f, 0x94, 0xc0, 0x48, 0x83, 0xc4, 0x08, 0xc3,
};
constexpr unsigned char kDetailsCall[] = {0x4c, 0x89, 0xf7, 0xff, 0xd0, 0x84, 0xc0, 0x49, 0x8b, 0x16};

struct Profile {
    uintptr_t predicate;
    uintptr_t returnPc;
    uintptr_t detailsReturnPc;
    uintptr_t taskEntryRva;
    uintptr_t taskReadRva;
    uintptr_t stageGateRva;
    uintptr_t detailsObjectRva;
    uintptr_t detailsFillRva;
    uintptr_t detailsGateRva;
    uintptr_t availabilityRva;
    uintptr_t availabilitySpanBegin;
    // Temporary GetAppDetails frame layout. requestedOff == 0 means the
    // requested AppID stays in callee-saved %r13d (passed as requestedReg).
    size_t infoOff;
    size_t storedOff;
    size_t requestedOff;
    size_t quotaOff;
    size_t filesOff;
    std::array<Table, 2> tables;
    std::array<unsigned char, 36> buildNote;
    std::array<unsigned char, 62> stageGate;
    std::array<unsigned char, 10> alternate;
    std::array<unsigned char, 10> detailsObject;
    std::array<unsigned char, 12> detailsFill;
    std::array<unsigned char, 26> detailsGate;
    std::array<unsigned char, 16> availability;
};

constexpr std::array<Profile, 2> kProfiles{{
    // SteamRT64 649409cc (Dec 16, 2026)
    {
        0x17e5fe0, 0x1818fba, 0x1ad52ae,
        0x1818be0, 0x1818c14, 0x1818e7d,
        0x1ad2b7e, 0x1ad2b8e, 0x1ad2c76,
        0x1a436e2, 0x1a436e0,
        0x1890, 0x1960, 0, 0x108, 0x110,
        {{
            Table{0x2baa360, 0x2ba9ba8, 0x19c6840, 0x1d70e8},
            Table{0x2baec50, 0x2baec28, 0x1813220, 0x1e2de8},
        }},
        {
            4, 0, 0, 0, 20, 0, 0, 0, NT_GNU_BUILD_ID, 0, 0, 0, 'G', 'N', 'U', 0,
            0x64, 0x94, 0x09, 0xcc, 0x06, 0x9f, 0x57, 0xfe, 0xac, 0x08,
            0x71, 0x2c, 0xb9, 0x60, 0x7a, 0x0c, 0x16, 0xd7, 0xa4, 0xd3,
        },
        {
            0x31, 0xd2, 0xbe, 0x1b, 0x00, 0x00, 0x00, 0x48, 0x89, 0xdf, 0xe8, 0x04, 0xd7, 0xff, 0xff,
            0x49, 0x8b, 0x04, 0x24, 0x48, 0x8d, 0x0d, 0x49, 0xd1, 0xfc, 0xff, 0x4c, 0x89, 0xe7,
            0x48, 0x8b, 0x90, 0x90, 0x01, 0x00, 0x00, 0x48, 0x39, 0xca, 0x0f, 0x85, 0x0e, 0x01, 0x00, 0x00,
            0xff, 0x90, 0x40, 0x01, 0x00, 0x00, 0x3d, 0x00, 0x00, 0x00, 0x40, 0x0f, 0x84, 0x07, 0x01, 0x00, 0x00,
        },
        {0xff, 0xd2, 0x84, 0xc0, 0x0f, 0x84, 0xf9, 0xfe, 0xff, 0xff},
        {0x48, 0x8d, 0x85, 0x70, 0xe7, 0xff, 0xff, 0x44, 0x89, 0xee},
        {0x48, 0x89, 0x85, 0xa0, 0xe6, 0xff, 0xff, 0xe8, 0x76, 0x04, 0xfe, 0xff},
        {
            0x49, 0x8b, 0x16, 0x48, 0x8d, 0x0d, 0x60, 0x33, 0xd1, 0xff, 0x48, 0x8b, 0x82, 0x90, 1, 0, 0,
            0x48, 0x39, 0xc8, 0x0f, 0x85, 0x19, 0x26, 0, 0,
        },
        {0x48, 0x83, 0xbf, 0x08, 1, 0, 0, 0, 0x74, 0x0b, 0x8b, 0x87, 0x10, 1, 0, 0},
    },
    // SteamRT64 a29b8466 (previous build)
    {
        0x16e3140, 0x17153ba, 0x19c5abb,
        0x1714de0, 0x1714e14, 0x171529f,
        0x19c2db9, 0x19c2e5a, 0x19c32c7,
        0x1939e12, 0x1939e10,
        0x1890, 0x1978, 0x195c, 0x110, 0x118,
        {{
            Table{0x28c46a0, 0x28c3f48, 0x18bf680, 0x1d9258},
            Table{0x28c8fd0, 0x28c8fa8, 0x170f470, 0x1e5138},
        }},
        {
            4, 0, 0, 0, 20, 0, 0, 0, NT_GNU_BUILD_ID, 0, 0, 0, 'G', 'N', 'U', 0,
            0xa2, 0x9b, 0x84, 0x66, 0xe7, 0x2f, 0x38, 0x6c, 0x53, 0x5c,
            0xf9, 0x6e, 0x69, 0x7b, 0x8c, 0xc4, 0x09, 0x56, 0xe9, 0x68,
        },
        {
            0x31, 0xd2, 0xbe, 0x1c, 0x00, 0x00, 0x00, 0x48, 0x89, 0xdf, 0xe8, 0x42, 0xd5, 0xff, 0xff,
            0x49, 0x8b, 0x04, 0x24, 0x48, 0x8d, 0x0d, 0x87, 0xde, 0xfc, 0xff, 0x4c, 0x89, 0xe7,
            0x48, 0x8b, 0x90, 0x90, 0x01, 0x00, 0x00, 0x48, 0x39, 0xca, 0x0f, 0x85, 0xec, 0x00, 0x00, 0x00,
            0xff, 0x90, 0x40, 0x01, 0x00, 0x00, 0x3d, 0x00, 0x00, 0x00, 0x40, 0x0f, 0x84, 0xeb, 0x00, 0x00, 0x00,
        },
        {0xff, 0xd2, 0x84, 0xc0, 0x0f, 0x84, 0x1b, 0xff, 0xff, 0xff},
        {0x48, 0x8d, 0x85, 0x70, 0xe7, 0xff, 0xff, 0x48, 0x89, 0xc6},
        {0x48, 0x89, 0x85, 0x88, 0xe6, 0xff, 0xff, 0xe8, 0xfa, 0x18, 0xf8, 0xff},
        {
            0x49, 0x8b, 0x16, 0x48, 0x8d, 0x0d, 0x6f, 0xfe, 0xd1, 0xff, 0x48, 0x8b, 0x82, 0x90, 1, 0, 0,
            0x48, 0x39, 0xc8, 0x0f, 0x85, 0xd5, 0x27, 0, 0,
        },
        {0x48, 0x83, 0xbf, 0x10, 1, 0, 0, 0, 0x74, 0x0b, 0x8b, 0x87, 0x18, 1, 0, 0},
    },
}};

struct Span {
    uintptr_t begin, end, fileDelta;
    const char* permissions;
};
constexpr Span VtableSpan(Table table) noexcept {
    return {table.addressPoint - 16, table.Slot() + sizeof(uintptr_t), 0x2000, "r--p"};
}
constexpr std::array<Span, 5> SpansFor(const Profile& profile) noexcept {
    return {
        Span{0, profile.tables.back().rela + sizeof(Elf64_Rela), 0, "r--p"},
        Span{profile.predicate, profile.returnPc - 2 + profile.alternate.size(), 0x1000, "r-xp"},
        Span{profile.availabilitySpanBegin, profile.detailsReturnPc - 5 + sizeof(kDetailsCall), 0x1000, "r-xp"},
        VtableSpan(profile.tables[0]),
        VtableSpan(profile.tables[1]),
    };
}

// Require the stock PT_LOAD offsets and protections, all backed by the same
// inode. This also works when SteamUI is not visible to dl_iterate_phdr.
bool MappedImage(uintptr_t base, const Profile& profile) noexcept {
    const auto spans = SpansFor(profile);
    if (base > UINTPTR_MAX - spans.back().end) return false;
    struct Identity { unsigned major, minor; uint64_t inode; };
    std::array<Identity, 5> found{};
    FILE* maps = std::fopen("/proc/self/maps", "r");
    if (!maps) return false;
    char line[4096];
    while (std::fgets(line, sizeof(line), maps)) {
        uintptr_t start, end, offset;
        char perms[5]{};
        Identity file{};
        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s %" SCNxPTR " %x:%x %" SCNu64,
                        &start, &end, perms, &offset, &file.major, &file.minor, &file.inode) == 7 && file.inode) {
            for (size_t i = 0; i < spans.size(); ++i) {
                const auto& span = spans[i];
                const auto begin = base + span.begin;
                const auto expectedOffset = span.begin - span.fileDelta;
                if (start <= begin && base + span.end <= end && offset <= expectedOffset &&
                    begin - start == expectedOffset - offset && !std::strcmp(perms, span.permissions))
                    found[i] = file;
            }
        }
        // A pathname may exceed the buffer; never parse a continuation as a VMA.
        if (!std::strchr(line, '\n')) {
            int ch;
            do { ch = std::fgetc(maps); } while (ch != '\n' && ch != EOF);
        }
    }
    std::fclose(maps);
    for (const auto& file : found) {
        if (!file.inode || file.inode != found[0].inode ||
            file.major != found[0].major || file.minor != found[0].minor) return false;
    }
    return true;
}

static_assert(__atomic_always_lock_free(sizeof(uintptr_t), nullptr));
uintptr_t Load(uintptr_t address) noexcept {
    return __atomic_load_n(reinterpret_cast<const uintptr_t*>(address), __ATOMIC_ACQUIRE);
}

bool VerifyProfile(uintptr_t base, const Profile& profile) noexcept {
    if (!MappedImage(base, profile)) return false;

    Elf64_Ehdr elf;
    std::memcpy(&elf, reinterpret_cast<const void*>(base), sizeof(elf));
    if (std::memcmp(elf.e_ident, ELFMAG, SELFMAG) || elf.e_ident[EI_CLASS] != ELFCLASS64 ||
        elf.e_ident[EI_DATA] != ELFDATA2LSB || elf.e_type != ET_DYN || elf.e_machine != EM_X86_64)
        return false;

    const auto matchesBytes = [base](uintptr_t rva, const unsigned char* bytes, size_t n) {
        return std::memcmp(reinterpret_cast<const void*>(base + rva), bytes, n) == 0;
    };
    if (!matchesBytes(0x2a8, profile.buildNote.data(), profile.buildNote.size()) ||
        !matchesBytes(profile.predicate, kOriginal, sizeof(kOriginal)) ||
        !matchesBytes(profile.taskEntryRva, kTaskEntry, sizeof(kTaskEntry)) ||
        !matchesBytes(profile.taskReadRva, kTaskRead, sizeof(kTaskRead)) ||
        !matchesBytes(profile.stageGateRva, profile.stageGate.data(), profile.stageGate.size()) ||
        !matchesBytes(profile.returnPc - 2, profile.alternate.data(), profile.alternate.size()) ||
        !matchesBytes(profile.detailsObjectRva, profile.detailsObject.data(), profile.detailsObject.size()) ||
        !matchesBytes(profile.detailsFillRva, profile.detailsFill.data(), profile.detailsFill.size()) ||
        !matchesBytes(profile.detailsGateRva, profile.detailsGate.data(), profile.detailsGate.size()) ||
        !matchesBytes(profile.detailsReturnPc - 5, kDetailsCall, sizeof(kDetailsCall)) ||
        !matchesBytes(profile.availabilityRva, profile.availability.data(), profile.availability.size()))
        return false;

    for (const auto& table : profile.tables) {
        Elf64_Rela rela;
        std::memcpy(&rela, reinterpret_cast<const void*>(base + table.rela), sizeof(rela));
        if (rela.r_offset != table.Slot() || rela.r_info != ELF64_R_INFO(0, R_X86_64_RELATIVE) ||
            rela.r_addend != static_cast<Elf64_Sxword>(profile.predicate) ||
            Load(base + table.addressPoint - 16) != 0 ||
            Load(base + table.addressPoint - 8) != base + table.typeInfo ||
            Load(base + table.addressPoint + 0x140) != base + table.typeGetter ||
            Load(base + table.Slot()) != base + profile.predicate) return false;
    }
    return true;
}

const Profile* Verify(uintptr_t base) noexcept {
    if (!base || base % kPageSize || sysconf(_SC_PAGESIZE) != kPageSize) return nullptr;
    for (const auto& profile : kProfiles) {
        if (VerifyProfile(base, profile)) return &profile;
    }
    return nullptr;
}

struct Slot {
    uintptr_t address = 0;
    bool writable = false;
    bool patched = false;

    bool SetWritable(bool enable) noexcept {
        if (writable == enable) return true;
        auto* page = reinterpret_cast<void*>(address & ~(kPageSize - 1));
        if (mprotect(page, kPageSize, PROT_READ | (enable ? PROT_WRITE : 0)) != 0) return false;
        writable = enable;
        return true;
    }

    bool Replace(uintptr_t expected, uintptr_t desired) const noexcept {
        return __atomic_compare_exchange_n(reinterpret_cast<uintptr_t*>(address), &expected, desired,
                                           false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
};

constinit std::atomic<uintptr_t> g_original{0};
constinit std::atomic<const Profile*> g_profile{nullptr};
constinit std::mutex g_mutex;
Eligible g_eligible = nullptr; // protected by g_mutex, including callback execution
Eligible g_details = nullptr;

// The shortcut arm of GetAppDetails zeroes the two UFS fields in a
// temporary app-info copy. Supply only these, before Steam tests availability
// and calls its own IsCloudEnabledForApp, quota and status methods.
void SupplyDetails(const Profile& profile, void* frame, uint32_t requestedReg, Eligible ready) noexcept {
    if (!frame || !ready) return;
    auto* top = static_cast<unsigned char*>(frame);
    auto* info = top - profile.infoOff;
    void* stored;
    uint32_t requested = requestedReg;
    uint32_t id, files;
    uint64_t quota;
    std::memcpy(&stored, top - profile.storedOff, sizeof(stored));
    if (profile.requestedOff) std::memcpy(&requested, top - profile.requestedOff, sizeof(requested));
    std::memcpy(&id, info, sizeof(id));
    std::memcpy(&quota, info + profile.quotaOff, sizeof(quota));
    std::memcpy(&files, info + profile.filesOff, sizeof(files));
    if (stored != info || id != requested || !(id & 0x80000000u) || quota || files || !ready(id)) return;
    quota = NativeShortcutUfs::kQuota;
    files = NativeShortcutUfs::kMaxFiles;
    std::memcpy(info + profile.quotaOff, &quota, sizeof(quota));
    std::memcpy(info + profile.filesOff, &files, sizeof(files));
}
std::array<Slot, 2> g_slots{};
bool g_stopped = false;

} // namespace

extern "C" __attribute__((visibility("hidden")))
bool cr_native_shortcut_launch_entry(const void*) noexcept;

extern "C" __attribute__((used, visibility("hidden")))
bool cr_native_shortcut_launch_dispatch(const void* app, uintptr_t returnPc, const void* task,
                                        void* frame, uint32_t requestedReg) noexcept {
    const auto original = g_original.load(std::memory_order_acquire);
    const auto* profile = g_profile.load(std::memory_order_acquire);
    const bool result = reinterpret_cast<Predicate>(original)(app);
    if (!result || !profile) return result;
    if (returnPc == original + (profile->detailsReturnPc - profile->predicate)) {
        const std::lock_guard lock(g_mutex);
        SupplyDetails(*profile, frame, requestedReg, g_details);
        return result; // preserve the real shortcut type in all UI code
    }
    if (returnPc != original + (profile->returnPc - profile->predicate) || !task) return result;

    const std::lock_guard lock(g_mutex);
    if (!g_eligible) return result;
    uint32_t appId;
    std::memcpy(&appId, static_cast<const unsigned char*>(task) + kTaskAppId, sizeof(appId));
    return !(appId & 0x80000000u) || !g_eligible(appId);
}

// Preserve SysV's first argument, stack alignment and return address. RBX is
// the launch task only at the verified call site, and isn't dereferenced here.
// R13D holds the requested AppID in the Dec 16, 2026 GetAppDetails frame.
asm(".pushsection .text\n"
    ".p2align 4\n"
    ".globl cr_native_shortcut_launch_entry\n"
    ".hidden cr_native_shortcut_launch_entry\n"
    ".type cr_native_shortcut_launch_entry,@function\n"
    "cr_native_shortcut_launch_entry:\n"
    ".cfi_startproc\n"
    "endbr64\n"
    "movq (%rsp), %rsi\n"
    "movq %rbx, %rdx\n"
    "movq %rbp, %rcx\n"
    "movl %r13d, %r8d\n"
    "jmp cr_native_shortcut_launch_dispatch\n"
    ".cfi_endproc\n"
    ".size cr_native_shortcut_launch_entry, .-cr_native_shortcut_launch_entry\n"
    ".popsection\n");

namespace {

uintptr_t Entry() noexcept {
    return reinterpret_cast<uintptr_t>(&cr_native_shortcut_launch_entry);
}

void Restore() noexcept {
    const auto original = g_original.load(std::memory_order_relaxed);
    for (auto& slot : g_slots) {
        if (slot.patched) {
            if (Load(slot.address) != Entry()) {
                slot.patched = false;
            } else if (slot.SetWritable(true)) {
                // A third party may have changed it after the load; never clobber it.
                slot.Replace(Entry(), original);
                slot.patched = false;
            }
        }
        slot.SetWritable(false);
    }
}

} // namespace
#endif

namespace NativeShortcutLaunch {

bool Install(uintptr_t verifiedUiBase, bool (*eligible)(uint32_t) noexcept,
             bool (*details)(uint32_t) noexcept) noexcept {
#if defined(__linux__) && defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    if (!eligible) return false;
    const std::lock_guard lock(g_mutex);
    if (g_stopped || g_slots.front().address) return false;
    const auto* profile = Verify(verifiedUiBase);
    if (!profile) return false;
    for (size_t i = 0; i < profile->tables.size(); ++i) g_slots[i].address = verifiedUiBase + profile->tables[i].Slot();

    for (auto& slot : g_slots) {
        if (!slot.SetWritable(true)) {
            Restore();
            return false;
        }
    }
    const auto original = verifiedUiBase + profile->predicate;
    // Never clear these pointers: a native caller can already have loaded our
    // entry even if install rolls back or Stop has restored the slot.
    g_profile.store(profile, std::memory_order_release);
    g_original.store(original, std::memory_order_release);
    for (auto& slot : g_slots) {
        slot.patched = slot.Replace(original, Entry());
        if (!slot.patched) {
            Restore();
            return false;
        }
    }
    for (auto& slot : g_slots) {
        if (!slot.SetWritable(false)) {
            Restore();
            return false;
        }
    }
    for (const auto& slot : g_slots) {
        if (Load(slot.address) != Entry()) {
            Restore();
            return false;
        }
    }
    g_eligible = eligible;
    g_details = details;
    return true;
#else
    (void)verifiedUiBase;
    (void)eligible;
    (void)details;
    return false;
#endif
}

void Stop() noexcept {
#if defined(__linux__) && defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    const std::lock_guard lock(g_mutex);
    g_stopped = true;
    g_eligible = nullptr;
    g_details = nullptr;
    Restore();
#endif
}

} // namespace NativeShortcutLaunch
