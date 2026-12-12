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
constexpr uintptr_t kPredicate = 0x16e3140;
constexpr uintptr_t kReturnPc = 0x17153ba;
constexpr uintptr_t kDetailsReturnPc = 0x19c5abb;
constexpr size_t kTaskAppId = 0x354;
constexpr uintptr_t kShortcutSlot = 0x190;

// The two R_X86_64_RELATIVE relocations with addend 0x16e3140 in the stock
// file's .rela.dyn. The addresses below are Itanium vtable address points,
// not the start of the RTTI header. This build does not use RELR here.
struct Table {
    uintptr_t addressPoint;
    uintptr_t typeInfo;
    uintptr_t typeGetter;
    uintptr_t rela;
    constexpr uintptr_t Slot() const noexcept { return addressPoint + kShortcutSlot; }
};
constexpr std::array kTables{
    Table{0x28c46a0, 0x28c3f48, 0x18bf680, 0x1d9258},
    Table{0x28c8fd0, 0x28c8fa8, 0x170f470, 0x1e5138},
};
constexpr unsigned char kBuildNote[] = {
    4, 0, 0, 0, 20, 0, 0, 0, NT_GNU_BUILD_ID, 0, 0, 0, 'G', 'N', 'U', 0,
    0xa2, 0x9b, 0x84, 0x66, 0xe7, 0x2f, 0x38, 0x6c, 0x53, 0x5c,
    0xf9, 0x6e, 0x69, 0x7b, 0x8c, 0xc4, 0x09, 0x56, 0xe9, 0x68,
};
constexpr unsigned char kTaskEntry[] = {
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x55, 0x53, 0x48, 0x89, 0xfb,
}; // mov rbx, rdi
constexpr unsigned char kTaskRead[] = {0x8b, 0xb3, 0x54, 0x03, 0x00, 0x00};
constexpr unsigned char kOriginal[] = {
    0x48, 0x83, 0xec, 0x08, 0x48, 0x8b, 0x07, 0xff, 0x90, 0x40, 0x01, 0x00, 0x00,
    0x3d, 0x00, 0x00, 0x00, 0x40, 0x0f, 0x94, 0xc0, 0x48, 0x83, 0xc4, 0x08, 0xc3,
};
constexpr unsigned char kStageGate[] = {
    0x31, 0xd2, 0xbe, 0x1c, 0x00, 0x00, 0x00, 0x48, 0x89, 0xdf, 0xe8, 0x42, 0xd5, 0xff, 0xff,
    0x49, 0x8b, 0x04, 0x24, 0x48, 0x8d, 0x0d, 0x87, 0xde, 0xfc, 0xff, 0x4c, 0x89, 0xe7,
    0x48, 0x8b, 0x90, 0x90, 0x01, 0x00, 0x00, 0x48, 0x39, 0xca, 0x0f, 0x85, 0xec, 0x00, 0x00, 0x00,
    0xff, 0x90, 0x40, 0x01, 0x00, 0x00, 0x3d, 0x00, 0x00, 0x00, 0x40, 0x0f, 0x84, 0xeb, 0x00, 0x00, 0x00,
};
constexpr unsigned char kAlternate[] = {0xff, 0xd2, 0x84, 0xc0, 0x0f, 0x84, 0x1b, 0xff, 0xff, 0xff};

// The shortcut arm of GetAppDetails zeroes the two UFS fields in a
// temporary app-info copy. Supply only these, before Steam tests availability
// and calls its own IsCloudEnabledForApp, quota and status methods.
constexpr unsigned char kDetailsObject[] = {0x48, 0x8d, 0x85, 0x70, 0xe7, 0xff, 0xff, 0x48, 0x89, 0xc6};
constexpr unsigned char kDetailsFill[] = {0x48, 0x89, 0x85, 0x88, 0xe6, 0xff, 0xff, 0xe8, 0xfa, 0x18, 0xf8, 0xff};
constexpr unsigned char kDetailsGate[] = {
    0x49, 0x8b, 0x16, 0x48, 0x8d, 0x0d, 0x6f, 0xfe, 0xd1, 0xff, 0x48, 0x8b, 0x82, 0x90, 1, 0, 0,
    0x48, 0x39, 0xc8, 0x0f, 0x85, 0xd5, 0x27, 0, 0,
};
constexpr unsigned char kDetailsCall[] = {0x4c, 0x89, 0xf7, 0xff, 0xd0, 0x84, 0xc0, 0x49, 0x8b, 0x16};
constexpr unsigned char kAvailability[] = {0x48, 0x83, 0xbf, 0x10, 1, 0, 0, 0, 0x74, 0x0b, 0x8b, 0x87, 0x18, 1, 0, 0};

struct Span {
    uintptr_t begin, end, fileDelta;
    const char* permissions;
};
constexpr Span VtableSpan(Table table) noexcept {
    return {table.addressPoint - 16, table.Slot() + sizeof(uintptr_t), 0x2000, "r--p"};
}
constexpr std::array kSpans{
    Span{0, kTables.back().rela + sizeof(Elf64_Rela), 0, "r--p"},
    Span{kPredicate, kReturnPc - 2 + sizeof(kAlternate), 0x1000, "r-xp"},
    Span{0x1939e10, kDetailsReturnPc - 5 + sizeof(kDetailsCall), 0x1000, "r-xp"},
    VtableSpan(kTables[0]), VtableSpan(kTables[1]),
};

// Require the stock PT_LOAD offsets and protections, all backed by the same
// inode. This also works when SteamUI is not visible to dl_iterate_phdr.
bool MappedImage(uintptr_t base) noexcept {
    struct Identity { unsigned major, minor; uint64_t inode; };
    std::array<Identity, kSpans.size()> found{};
    FILE* maps = std::fopen("/proc/self/maps", "r");
    if (!maps) return false;
    char line[4096];
    while (std::fgets(line, sizeof(line), maps)) {
        uintptr_t start, end, offset;
        char perms[5]{};
        Identity file{};
        if (std::sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s %" SCNxPTR " %x:%x %" SCNu64,
                        &start, &end, perms, &offset, &file.major, &file.minor, &file.inode) == 7 && file.inode) {
            for (size_t i = 0; i < kSpans.size(); ++i) {
                const auto& span = kSpans[i];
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

bool Verify(uintptr_t base) noexcept {
    if (!base || base % kPageSize || base > UINTPTR_MAX - kSpans.back().end ||
        sysconf(_SC_PAGESIZE) != kPageSize || !MappedImage(base)) return false;

    Elf64_Ehdr elf;
    std::memcpy(&elf, reinterpret_cast<const void*>(base), sizeof(elf));
    if (std::memcmp(elf.e_ident, ELFMAG, SELFMAG) || elf.e_ident[EI_CLASS] != ELFCLASS64 ||
        elf.e_ident[EI_DATA] != ELFDATA2LSB || elf.e_type != ET_DYN || elf.e_machine != EM_X86_64)
        return false;

    const auto matches = [base]<size_t N>(uintptr_t rva, const unsigned char (&bytes)[N]) {
        return std::memcmp(reinterpret_cast<const void*>(base + rva), bytes, N) == 0;
    };
    if (!matches(0x2a8, kBuildNote) || !matches(kPredicate, kOriginal) ||
        !matches(0x1714de0, kTaskEntry) || !matches(0x1714e14, kTaskRead) ||
        !matches(0x171529f, kStageGate) || !matches(kReturnPc - 2, kAlternate) ||
        !matches(0x19c2db9, kDetailsObject) || !matches(0x19c2e5a, kDetailsFill) ||
        !matches(0x19c32c7, kDetailsGate) || !matches(kDetailsReturnPc - 5, kDetailsCall) ||
        !matches(0x1939e12, kAvailability)) return false;

    for (const auto& table : kTables) {
        Elf64_Rela rela;
        std::memcpy(&rela, reinterpret_cast<const void*>(base + table.rela), sizeof(rela));
        if (rela.r_offset != table.Slot() || rela.r_info != ELF64_R_INFO(0, R_X86_64_RELATIVE) ||
            rela.r_addend != kPredicate || Load(base + table.addressPoint - 16) != 0 ||
            Load(base + table.addressPoint - 8) != base + table.typeInfo ||
            Load(base + table.addressPoint + 0x140) != base + table.typeGetter ||
            Load(base + table.Slot()) != base + kPredicate) return false;
    }
    return true;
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
constinit std::mutex g_mutex;
Eligible g_eligible = nullptr; // protected by g_mutex, including callback execution
Eligible g_details = nullptr;

void SupplyDetails(void* frame, Eligible ready) noexcept {
    if (!frame || !ready) return;
    auto* top = static_cast<unsigned char*>(frame);
    auto* info = top - 0x1890;
    void* stored;
    uint32_t requested, id, files;
    uint64_t quota;
    std::memcpy(&stored, top - 0x1978, sizeof(stored));
    std::memcpy(&requested, top - 0x195c, sizeof(requested));
    std::memcpy(&id, info, sizeof(id));
    std::memcpy(&quota, info + 0x110, sizeof(quota));
    std::memcpy(&files, info + 0x118, sizeof(files));
    if (stored != info || id != requested || !(id & 0x80000000u) || quota || files || !ready(id)) return;
    quota = NativeShortcutUfs::kQuota;
    files = NativeShortcutUfs::kMaxFiles;
    std::memcpy(info + 0x110, &quota, sizeof(quota));
    std::memcpy(info + 0x118, &files, sizeof(files));
}
std::array<Slot, kTables.size()> g_slots{};
bool g_stopped = false;

} // namespace

extern "C" __attribute__((visibility("hidden")))
bool cr_native_shortcut_launch_entry(const void*) noexcept;

extern "C" __attribute__((used, visibility("hidden")))
bool cr_native_shortcut_launch_dispatch(const void* app, uintptr_t returnPc, const void* task, void* frame) noexcept {
    const auto original = g_original.load(std::memory_order_acquire);
    const bool result = reinterpret_cast<Predicate>(original)(app);
    if (!result) return false;
    if (returnPc == original + (kDetailsReturnPc - kPredicate)) {
        const std::lock_guard lock(g_mutex);
        SupplyDetails(frame, g_details);
        return result; // preserve the real shortcut type in all UI code
    }
    if (returnPc != original + (kReturnPc - kPredicate) || !task) return result;

    const std::lock_guard lock(g_mutex);
    if (!g_eligible) return result;
    uint32_t appId;
    std::memcpy(&appId, static_cast<const unsigned char*>(task) + kTaskAppId, sizeof(appId));
    return !(appId & 0x80000000u) || !g_eligible(appId);
}

// Preserve SysV's first argument, stack alignment and return address. RBX is
// the launch task only at the verified call site, and isn't dereferenced here.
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
    if (g_stopped || g_slots.front().address || !Verify(verifiedUiBase)) return false;
    for (size_t i = 0; i < kTables.size(); ++i) g_slots[i].address = verifiedUiBase + kTables[i].Slot();

    for (auto& slot : g_slots) {
        if (!slot.SetWritable(true)) {
            Restore();
            return false;
        }
    }
    const auto original = verifiedUiBase + kPredicate;
    // Never clear this pointer: a native caller can already have loaded our
    // entry even if install rolls back or Stop has restored the slot.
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
