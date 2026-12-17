// Standalone test: compile this TU alone with C++20 and -pthread. An optional
// path to the stock steamui.so verifies the static anchors without loading it.
#include "../src/platform/linux/native_shortcut_launch.h"

#if defined(__linux__) && defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

namespace {
bool failReseal = false;
int TestMprotect(void* page, size_t length, int protection) noexcept {
    if (failReseal && protection == PROT_READ) {
        failReseal = false;
        errno = EACCES;
        return -1;
    }
    return mprotect(page, length, protection);
}
} // namespace

#define mprotect TestMprotect
#endif
#include "../src/platform/linux/native_shortcut_launch.cpp"
#undef mprotect

#if defined(__linux__) && defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX

namespace {

void Check(bool pass, const char* message) {
    if (!pass) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

void CheckStockFile(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st{};
    Check(fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0x28ca000, "open stock ELF");
    const size_t size = st.st_size;
    auto* file = static_cast<const unsigned char*>(mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
    close(fd);
    Check(file != MAP_FAILED, "map stock ELF read-only");
    const Profile* matched = nullptr;
    for (const auto& candidate : kProfiles) {
        if (std::memcmp(file + 0x2a8, candidate.buildNote.data(), candidate.buildNote.size()) == 0) {
            matched = &candidate;
            break;
        }
    }
    Check(matched != nullptr, "stock GNU build ID matches a known profile");
    const auto& p = *matched;
    const auto matchBytes = [file](uintptr_t offset, const unsigned char* bytes, size_t n) {
        return !std::memcmp(file + offset, bytes, n);
    };
    Check(matchBytes(p.predicate - 0x1000, kOriginal, sizeof(kOriginal)) &&
          matchBytes(p.taskEntryRva - 0x1000, kTaskEntry, sizeof(kTaskEntry)) &&
          matchBytes(p.taskReadRva - 0x1000, kTaskRead, sizeof(kTaskRead)) &&
          matchBytes(p.stageGateRva - 0x1000, p.stageGate.data(), p.stageGate.size()) &&
          matchBytes(p.returnPc - 2 - 0x1000, p.alternate.data(), p.alternate.size()),
          "stock Play and original predicate instructions");

    Check(matchBytes(p.detailsObjectRva - 0x1000, p.detailsObject.data(), p.detailsObject.size()) &&
          matchBytes(p.detailsFillRva - 0x1000, p.detailsFill.data(), p.detailsFill.size()) &&
          matchBytes(p.detailsGateRva - 0x1000, p.detailsGate.data(), p.detailsGate.size()) &&
          matchBytes(p.detailsReturnPc - 5 - 0x1000, kDetailsCall, sizeof(kDetailsCall)) &&
          matchBytes(p.availabilityRva - 0x1000, p.availability.data(), p.availability.size()),
          "stock GetAppDetails frame, predicate and availability");
    Elf64_Ehdr elf;
    std::memcpy(&elf, file, sizeof(elf));
    Check(!std::memcmp(elf.e_ident, ELFMAG, SELFMAG) && elf.e_shentsize == sizeof(Elf64_Shdr) &&
          elf.e_shoff <= size && elf.e_shnum <= (size - elf.e_shoff) / sizeof(Elf64_Shdr), "ELF section headers");
    std::array<unsigned, 2> hits{};
    for (size_t i = 0; i < elf.e_shnum; ++i) {
        Elf64_Shdr section;
        std::memcpy(&section, file + elf.e_shoff + i * sizeof(section), sizeof(section));
        if (section.sh_type != SHT_RELA || !(section.sh_flags & SHF_ALLOC)) continue;
        Check(section.sh_entsize == sizeof(Elf64_Rela) && section.sh_size % sizeof(Elf64_Rela) == 0 &&
              section.sh_offset <= size && section.sh_size <= size - section.sh_offset, "ELF RELA section");
        for (size_t j = 0; j < section.sh_size; j += sizeof(Elf64_Rela)) {
            const auto offset = section.sh_offset + j;
            Elf64_Rela rela;
            std::memcpy(&rela, file + offset, sizeof(rela));
            if (rela.r_info != ELF64_R_INFO(0, R_X86_64_RELATIVE) ||
                rela.r_addend != static_cast<Elf64_Sxword>(p.predicate)) continue;
            size_t index = 0;
            while (index < p.tables.size() && p.tables[index].Slot() != rela.r_offset) ++index;
            Check(index < p.tables.size() && offset == p.tables[index].rela, "only the two expected predicate relocations");
            ++hits[index];
        }
    }
    for (size_t i = 0; i < hits.size(); ++i) {
        const auto& table = p.tables[i];
        uintptr_t addend, offsetToTop, typeInfo, getter;
        std::memcpy(&addend, file + table.Slot() - 0x2000, sizeof(addend));
        std::memcpy(&offsetToTop, file + table.addressPoint - 0x2010, sizeof(offsetToTop));
        std::memcpy(&typeInfo, file + table.addressPoint - 0x2008, sizeof(typeInfo));
        std::memcpy(&getter, file + table.addressPoint - 0x2000 + 0x140, sizeof(getter));
        Check(hits[i] == 1 && addend == p.predicate && offsetToTop == 0 && typeInfo == table.typeInfo &&
              getter == table.typeGetter && table.Slot() - table.addressPoint == 0x190, "stock vtable address point and slot");
    }
    munmap(const_cast<unsigned char*>(file), size);
}

constexpr const Profile& kMockProfile = kProfiles[0];

struct MockImage {
    static constexpr size_t Size = 0x2bb0000;
    static constexpr uintptr_t TextStart = 0x17e5000;
    static constexpr uintptr_t TextEnd = 0x1ad6000;
    static constexpr uintptr_t RelaEnd = 0x1e3000;
    static constexpr uintptr_t VtableStart = 0x2baa000;
    static constexpr uintptr_t OtherCaller = 0x1819000;
    uintptr_t base;

    MockImage() {
        const auto reserve = mmap(nullptr, Size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        Check(reserve != MAP_FAILED, "reserve mock image");
        base = reinterpret_cast<uintptr_t>(reserve);
        const int fd = memfd_create("steamui-launch-mock", MFD_CLOEXEC);
        Check(fd >= 0 && ftruncate(fd, Size) == 0, "create mock file");
        const auto map = [&](uintptr_t begin, uintptr_t end, uintptr_t delta) {
            Check(mmap(At(begin), end - begin, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED,
                       fd, begin - delta) == At(begin), "map mock segment");
        };
        map(0, RelaEnd, 0);
        map(TextStart, TextEnd, 0x1000);
        map(VtableStart, Size, 0x2000);
        close(fd);

        Elf64_Ehdr elf{};
        std::memcpy(elf.e_ident, ELFMAG, SELFMAG);
        elf.e_ident[EI_CLASS] = ELFCLASS64;
        elf.e_ident[EI_DATA] = ELFDATA2LSB;
        elf.e_type = ET_DYN;
        elf.e_machine = EM_X86_64;
        Put(0, elf);
        PutBytes(0x2a8, kMockProfile.buildNote.data(), kMockProfile.buildNote.size());
        Put(kMockProfile.predicate, kOriginal);
        Put(kMockProfile.taskEntryRva, kTaskEntry);
        Put(kMockProfile.taskReadRva, kTaskRead);
        PutBytes(kMockProfile.stageGateRva, kMockProfile.stageGate.data(), kMockProfile.stageGate.size());
        PutBytes(kMockProfile.returnPc - 2, kMockProfile.alternate.data(), kMockProfile.alternate.size());
        PutBytes(kMockProfile.detailsObjectRva, kMockProfile.detailsObject.data(), kMockProfile.detailsObject.size());
        PutBytes(kMockProfile.detailsFillRva, kMockProfile.detailsFill.data(), kMockProfile.detailsFill.size());
        PutBytes(kMockProfile.detailsGateRva, kMockProfile.detailsGate.data(), kMockProfile.detailsGate.size());
        Put(kMockProfile.detailsReturnPc - 5, kDetailsCall);
        PutBytes(kMockProfile.availabilityRva, kMockProfile.availability.data(), kMockProfile.availability.size());
        for (const auto& table : kMockProfile.tables) {
            Put(table.rela, Elf64_Rela{table.Slot(), ELF64_R_INFO(0, R_X86_64_RELATIVE),
                                       static_cast<Elf64_Sxword>(kMockProfile.predicate)});
            Put(table.addressPoint - 8, base + table.typeInfo);
            Put(table.addressPoint + 0x140, base + table.typeGetter);
            Put(table.Slot(), base + kMockProfile.predicate);
        }

        // Invoke the stock call rdx at its real RVA, with a synthetic task in
        // RBX. Both stock branch targets simply return the predicate's AL.
        const unsigned char caller[] = {0xf3, 0x0f, 0x1e, 0xfa, 0x53, 0x48, 0x89, 0xf3};
        const unsigned char exit[] = {0x5b, 0xc3};
        const unsigned char call[] = {0xff, 0xd2};
        const uintptr_t altRva = kMockProfile.returnPc - 2;
        Put(altRva - sizeof(caller), caller);
        // je target of kMockProfile.alternate: altRva + 10 + int32(-0x107) = 0x1818ebb
        int32_t jeDisp = 0;
        std::memcpy(&jeDisp, kMockProfile.alternate.data() + 6, sizeof(jeDisp));
        Put(altRva + kMockProfile.alternate.size() + jeDisp, exit);
        Put(altRva + kMockProfile.alternate.size(), exit);
        Put(OtherCaller, caller);
        Put(OtherCaller + sizeof(caller), call);
        Put(OtherCaller + sizeof(caller) + sizeof(call), exit);

        Protect(0, RelaEnd, PROT_READ);
        Protect(TextStart, TextEnd, PROT_READ | PROT_EXEC);
        Protect(VtableStart, Size, PROT_READ);
    }

    ~MockImage() { munmap(At(0), Size); }
    void* At(uintptr_t rva) const { return reinterpret_cast<void*>(base + rva); }
    void Protect(uintptr_t begin, uintptr_t end, int prot) {
        Check(mprotect(At(begin), end - begin, prot) == 0, "change mock protection");
    }
    template<class T> void Put(uintptr_t rva, const T& value) { std::memcpy(At(rva), &value, sizeof(T)); }
    void PutBytes(uintptr_t rva, const void* src, size_t len) { std::memcpy(At(rva), src, len); }
    void SetSlot(size_t i, uintptr_t value) {
        const auto slot = kMockProfile.tables[i].Slot();
        const auto page = slot & ~uintptr_t(0xfff);
        Protect(page, page + 0x1000, PROT_READ | PROT_WRITE);
        __atomic_store_n(static_cast<uintptr_t*>(At(slot)), value, __ATOMIC_RELEASE);
        Protect(page, page + 0x1000, PROT_READ);
    }
};

constexpr uint32_t kEligible = 0xf0000001u;
unsigned tested = 0;
unsigned originals = 0;
uint32_t lastApp = 0;
uint32_t nativeType = 0x40000000;

bool EligibleShortcut(uint32_t app) noexcept {
    ++tested;
    lastApp = app;
    return app == kEligible;
}
uint32_t NativeType(const void*) noexcept {
    ++originals;
    return nativeType;
}

void CheckRollback() {
    // Run the injected failure in its own process: an attempted publication
    // consumes the one-shot hook even when it has to roll back.
    const auto child = fork();
    Check(child >= 0, "fork rollback fixture");
    if (child == 0) {
        MockImage image;
        failReseal = true;
        Check(!NativeShortcutLaunch::Install(image.base, EligibleShortcut) && !failReseal,
              "fail installation if a patched page cannot be resealed");
        for (const auto& table : kMockProfile.tables)
            Check(Load(image.base + table.Slot()) == image.base + kMockProfile.predicate, "roll back both slots");
        Check(MappedImage(image.base, kMockProfile), "rollback restores original page permissions");
        NativeShortcutLaunch::Stop();
        _exit(0);
    }
    int status;
    Check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "rollback fixture passed");
}

void CheckMock() {
    using NativeShortcutLaunch::Install;
    using NativeShortcutLaunch::Stop;
    MockImage image;
    const auto original = image.base + kMockProfile.predicate;
    const auto slot = [&](size_t i) { return Load(image.base + kMockProfile.tables[i].Slot()); };
    Check(!Install(0, EligibleShortcut) && !Install(image.base + 1, EligibleShortcut) &&
          !Install(image.base, nullptr), "reject missing base or eligibility and unaligned base");
    image.Protect(0, 0x1000, PROT_READ | PROT_WRITE);
    Check(!Install(image.base, EligibleShortcut), "reject mapping permissions");
    image.Put(0x2a8 + kMockProfile.buildNote.size() - 1, uint8_t{0});
    image.Protect(0, 0x1000, PROT_READ);
    Check(!Install(image.base, EligibleShortcut), "reject wrong build ID");
    image.Protect(0, 0x1000, PROT_READ | PROT_WRITE);
    image.PutBytes(0x2a8, kMockProfile.buildNote.data(), kMockProfile.buildNote.size());
    image.Protect(0, 0x1000, PROT_READ);
    image.Protect(MockImage::TextStart, MockImage::TextEnd, PROT_READ | PROT_WRITE);
    image.Put(kMockProfile.returnPc + 2, uint8_t{0xe9});
    image.Protect(MockImage::TextStart, MockImage::TextEnd, PROT_READ | PROT_EXEC);
    Check(!Install(image.base, EligibleShortcut), "reject prior lab patch even with the stock build ID");
    image.Protect(MockImage::TextStart, MockImage::TextEnd, PROT_READ | PROT_WRITE);
    image.PutBytes(kMockProfile.returnPc - 2, kMockProfile.alternate.data(), kMockProfile.alternate.size());
    image.Protect(MockImage::TextStart, MockImage::TextEnd, PROT_READ | PROT_EXEC);
    image.SetSlot(1, original + 16);
    Check(!Install(image.base, EligibleShortcut) && slot(0) == original && slot(1) == original + 16,
          "reject an unexpected native slot without changing either slot");
    image.SetSlot(1, original);
    Check(Install(image.base, EligibleShortcut, EligibleShortcut), "install both verified slots");
    const auto entry = slot(0);
    Check(entry != original && slot(1) == entry && MappedImage(image.base, kMockProfile), "both pointers replaced and pages resealed");
    Check(!Install(image.base, EligibleShortcut), "reject a second installation");

    using Caller = bool (*)(const void*, const void*, uintptr_t);
    const auto play = reinterpret_cast<Caller>(image.At(kMockProfile.returnPc - 10));
    const auto elsewhere = reinterpret_cast<Caller>(image.At(MockImage::OtherCaller));
    std::array<uintptr_t, 0x148 / sizeof(uintptr_t)> funcs{};
    funcs[0x140 / sizeof(uintptr_t)] = reinterpret_cast<uintptr_t>(&NativeType);
    const auto* vtable = funcs.data();
    struct Task { unsigned char padding[0x354]; uint32_t app; } task{{}, kEligible};
    const auto* invalidTask = reinterpret_cast<const void*>(uintptr_t{1});
    Check(elsewhere(&vtable, invalidTask, entry) && tested == 0, "wrong PC passes through without reading RBX");
    nativeType = 1;
    Check(!play(&vtable, invalidTask, entry) && tested == 0, "native false passes through without reading RBX");
    nativeType = 0x40000000;
    Check(play(&vtable, nullptr, entry) && tested == 0, "a null task fails closed");
    task.app = 17;
    Check(play(&vtable, &task, entry) && tested == 0, "ordinary AppID passes through");
    task.app = kEligible + 1;
    Check(play(&vtable, &task, entry) && tested == 1 && lastApp == task.app, "unregistered or ineligible shortcut passes through");
    task.app = kEligible;
    Check(!play(&vtable, &task, entry) && tested == 2 && lastApp == task.app && originals == 6,
          "only an eligible native shortcut at the Play return PC changes true to false");

    std::array<unsigned char, 0x1a00> frame{};
    auto* top = frame.data() + frame.size();
    auto* info = top - kMockProfile.infoOff;
    std::memcpy(top - kMockProfile.storedOff, &info, sizeof(info));
    std::memcpy(info, &kEligible, sizeof(kEligible));
    uint32_t requestedReg = 0;
    const auto details = [&] {
        return cr_native_shortcut_launch_dispatch(&vtable, image.base + kMockProfile.detailsReturnPc,
                                                  nullptr, top, requestedReg);
    };
    const auto before = frame;
    Check(details() && frame == before, "mismatched requested ID never changes the temporary details");
    if (kMockProfile.requestedOff)
        std::memcpy(top - kMockProfile.requestedOff, &kEligible, sizeof(kEligible));
    else
        requestedReg = kEligible;
    auto expected = frame;
    std::memcpy(expected.data() + expected.size() - kMockProfile.infoOff + kMockProfile.quotaOff,
                &NativeShortcutUfs::kQuota, 8);
    std::memcpy(expected.data() + expected.size() - kMockProfile.infoOff + kMockProfile.filesOff,
                &NativeShortcutUfs::kMaxFiles, 4);
    Check(details() && frame == expected, "preserve shortcut predicate, settings and status; only supply the live UFS quota");
    Check(details() && frame == expected && tested == 3, "do not replace an existing quota");
    image.SetSlot(1, original + 16);
    Stop();
    Stop();
    Check(slot(0) == original && slot(1) == original + 16 && MappedImage(image.base, kMockProfile),
          "restore owned slot and leave a third party's slot alone");
    Check(play(&vtable, invalidTask, entry) && tested == 3 && originals == 10,
          "cached wrapper delegates after stop without reading the task");
    Check(!Install(image.base, EligibleShortcut), "stop is permanent");
}

} // namespace

int main(int argc, char** argv) {
    Check(argc <= 2, "use zero arguments or the path to the stock steamui.so");
    if (argc == 2) CheckStockFile(argv[1]);
    CheckRollback();
    CheckMock();
    std::puts(argc == 2 ? "SteamUI static anchors and mock launch hook passed" : "Mock launch hook passed");
}
#else
int main() {
    const auto eligible = +[](uint32_t) noexcept { return true; };
    const bool supported = NativeShortcutLaunch::Install(0x1000, eligible);
    NativeShortcutLaunch::Stop();
    return supported ? 1 : 0;
}
#endif
