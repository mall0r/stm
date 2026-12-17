// Exercise the loader handoff against synthetic executable entries, not a
// live Steam process. Also accepts a stock steamclient.so for static checks.
#include "../src/native_shortcut_metadata.cpp"

#include <cstdio>

#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>

namespace {

void Check(bool ok, const char* msg) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", msg); std::exit(1); }
}

template<size_t N>
void Put(unsigned char* bytes, size_t offset, const unsigned char (&data)[N]) {
    std::memcpy(bytes + offset, data, N);
}

constexpr uint32_t app = 0xf0000001u;
constexpr uintptr_t fakeTree = 0x1234;

const void* Borrow(uint32_t id) noexcept {
    return id == app ? reinterpret_cast<void*>(fakeTree) : nullptr;
}

bool Quota(uint32_t id, uint32_t section, const char* key, uint64_t* value) noexcept {
    if (id != app || section != 10) return false;
    if (std::strcmp(key, "maxnumfiles") == 0) { *value = 4; return true; }
    if (std::strcmp(key, "quota") != 0) return false;
    *value = 1024;
    return true;
}

void CheckFile(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st{};
    Check(fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0x11aa000, "open stock ELF read-only");
    const auto* file = static_cast<const unsigned char*>(mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0));
    close(fd);
    Check(file != MAP_FAILED, "map stock ELF read-only");
    const Profile* matched = nullptr;
    for (const auto& p : kProfiles) {
        if (std::memcmp(file + 0x2b8, p.buildId, sizeof(p.buildId)) == 0) {
            matched = &p;
            break;
        }
    }
    Check(matched != nullptr, "stock client GNU build ID matches a supported profile");
    Check(std::memcmp(file + matched->ufsRva - 0x1000, kUfsEntry, sizeof(kUfsEntry)) == 0 &&
          std::memcmp(file + matched->quotaRva - 0x1000, kQuotaEntry, sizeof(kQuotaEntry)) == 0,
          "stock client UFS and byte quota anchors");
    Check(std::memcmp(file + matched->limitRva - 0x1000, kLimitEntry, sizeof(kLimitEntry)) == 0,
          "stock file count accessor anchor");
    munmap(const_cast<unsigned char*>(file), st.st_size);
}

} // namespace
#endif

int main(int argc, char** argv) {
#if defined(__x86_64__) && UINTPTR_MAX == UINT64_MAX
    if (argc > 1) CheckFile(argv[1]);
    const auto& profile = kProfiles[0];
    const size_t length = profile.ufsRva + 0x1000;
    auto* bytes = static_cast<unsigned char*>(mmap(nullptr, length, PROT_READ | PROT_WRITE,
                                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Check(bytes != MAP_FAILED, "reserve synthetic ELF");
    ElfW(Ehdr) header{};
    std::memcpy(header.e_ident, ELFMAG, SELFMAG);
    header.e_ident[EI_CLASS] = ELFCLASS64;
    header.e_ident[EI_DATA] = ELFDATA2LSB;
    header.e_type = ET_DYN;
    header.e_machine = EM_X86_64;
    header.e_phoff = sizeof(header);
    header.e_phentsize = sizeof(ElfW(Phdr));
    header.e_phnum = 1;
    std::memcpy(bytes, &header, sizeof(header));
    ElfW(Phdr) phdr{};
    phdr.p_type = PT_LOAD;
    phdr.p_flags = PF_R | PF_X;
    phdr.p_filesz = phdr.p_memsz = length;
    std::memcpy(bytes + sizeof(header), &phdr, sizeof(phdr));

    const unsigned char note[] = {4, 0, 0, 0, 20, 0, 0, 0, NT_GNU_BUILD_ID, 0, 0, 0, 'G', 'N', 'U', 0};
    Put(bytes, 0x2a8, note);
    Put(bytes, 0x2a8 + sizeof(note), profile.buildId);
    const auto base = reinterpret_cast<uintptr_t>(bytes);
    Check(!Compatible(base), "same build note without the expected code is rejected");
    Put(bytes, profile.ufsRva, kUfsEntry);
    Put(bytes, profile.quotaRva, kQuotaEntry);
    Check(!Compatible(base), "reject a client without the file count accessor");
    Put(bytes, profile.limitRva, kLimitEntry);
    const unsigned char ufsResume[] = {0x48, 0x89, 0xf8, 0x48, 0x83, 0xc4, 0x08, 0x5b, 0x5d, 0xc3};
    const unsigned char quotaResume[] = {0x48, 0x89, 0xd8, 0x48, 0x83, 0xc4, 0x08, 0x5b, 0x5d, 0xc3};
    Put(bytes, profile.ufsRva + sizeof(kUfsEntry), ufsResume);
    Put(bytes, profile.quotaRva + sizeof(kQuotaEntry), quotaResume);
    Put(bytes, profile.limitRva + sizeof(kLimitEntry), quotaResume);
    Check(mprotect(bytes, length, PROT_READ | PROT_EXEC) == 0, "seal synthetic executable image");
    link_map image{};
    image.l_addr = base;
    Check(!NativeShortcutMetadata::slsteam_shortcut_metadata_v1(base, Borrow, Quota), "reject callbacks before early loader hook");
    Check(NativeShortcutMetadata::ObserveFirstClientMapping(image), "arm all three exact entries in one early mapping");
    const auto ufs = reinterpret_cast<OriginalUfs>(base + profile.ufsRva);
    const auto quota = reinterpret_cast<OriginalQuota>(base + profile.quotaRva);
    const auto limit = reinterpret_cast<OriginalFileLimit>(base + profile.limitRva);
    Check(limit(nullptr, app, 10, "maxnumfiles", -1) == -1, "preserve signed file limit before binding");
    int stockTree = 0;
    Check(ufs(&stockTree, app) == &stockTree && quota(nullptr, app, 10, "quota", 9) == 9,
          "the detours preserve stock behavior until the handoff is bound");
    Check(!NativeShortcutMetadata::slsteam_shortcut_metadata_v1(base + 4096, Borrow, Quota) &&
          !NativeShortcutMetadata::slsteam_shortcut_metadata_v1(base, Borrow, nullptr), "reject wrong module and partial handoff");
    Check(NativeShortcutMetadata::slsteam_shortcut_metadata_v1(base, Borrow, Quota), "bind metadata callbacks");
    Check(ufs(&stockTree, app) == reinterpret_cast<void*>(fakeTree) && quota(nullptr, app, 10, "quota", 9) == 1024,
          "route shortcut UFS and quota through the registered consumer");
    Check(limit(nullptr, app, 10, "maxnumfiles", 0) == 4 && limit(nullptr, app, 10, "quota", -7) == -7 &&
          limit(nullptr, app + 1, 10, "maxnumfiles", 5) == 5 && limit(nullptr, 440, 10, "maxnumfiles", 9) == 9,
          "only selected shortcuts receive the 32-bit maxnumfiles value");
    Check(ufs(&stockTree, 440) == &stockTree && ufs(&stockTree, app + 1) == &stockTree &&
          quota(nullptr, 440, 10, "quota", 9) == 9 && quota(nullptr, app, 10, "appidredirect", 9) == 9 &&
          quota(nullptr, app, 9, "quota", 9) == 9, "preserve ordinary games, unselected shortcuts, unrelated keys and sections");
    Check(NativeShortcutMetadata::slsteam_shortcut_metadata_v1(base, nullptr, nullptr) &&
          ufs(&stockTree, app) == &stockTree && quota(nullptr, app, 10, "quota", 9) == 9 &&
                    limit(nullptr, app, 10, "maxnumfiles", -1) == -1, "unbind restores stock answers");
    NativeShortcutMetadata::ObserveClientClose(image);
    Check(!NativeShortcutMetadata::slsteam_shortcut_metadata_v1(base, Borrow, Quota) &&
          !NativeShortcutMetadata::ObserveFirstClientMapping(image), "cannot bind a closed or re-used image");
    munmap(bytes, length);
    std::puts("Native shortcut metadata: PASS");
#else
    (void)argc;
    (void)argv;
    if (NativeShortcutMetadata::slsteam_shortcut_metadata_v1(1, nullptr, nullptr)) return 1;
#endif
    return 0;
}
