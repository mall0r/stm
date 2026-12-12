// Test-only auditor for the library-only, network-isolated ABI probe. It does
// not load an account, bind a CloudRedirect consumer, or change Steam data.
#include "../src/native_shortcut_metadata.hpp"

#include <cstring>
#include <link.h>
#include <unistd.h>

extern "C" unsigned int la_version(unsigned int version) {
    return version >= LAV_CURRENT ? LAV_CURRENT : 0;
}

extern "C" unsigned int la_objopen(link_map* map, Lmid_t ns, uintptr_t*) {
    if (map && ns == LM_ID_BASE && map->l_name && std::strcmp(map->l_name, "/stock/steamclient.so") == 0) {
        if (!NativeShortcutMetadata::ObserveFirstClientMapping(*map)) _exit(2);
        const char line[] = "Early Steam metadata loader probe: PASS (no consumer bound)\n";
        if (write(STDOUT_FILENO, line, sizeof(line) - 1) < 0) _exit(3);
    }
    return LA_FLG_BINDFROM | LA_FLG_BINDTO;
}

extern "C" uintptr_t la_symbind64(Elf64_Sym* symbol, unsigned int, uintptr_t*, uintptr_t* definingObject,
                                     unsigned int*, const char* name) {
    if (!symbol) return 0;
    const auto* object = definingObject ? reinterpret_cast<const link_map*>(*definingObject) : nullptr;
    if (object && object->l_name && std::strcmp(object->l_name, "/probe/cloud_redirect.so") == 0 &&
        name && std::strcmp(name, "slsteam_shortcut_metadata_v1") == 0)
        return reinterpret_cast<uintptr_t>(&NativeShortcutMetadata::slsteam_shortcut_metadata_v1);
    return symbol->st_value;
}

extern "C" unsigned int la_objclose(uintptr_t* cookie) {
    if (cookie && *cookie) NativeShortcutMetadata::ObserveClientClose(*reinterpret_cast<const link_map*>(*cookie));
    return 0;
}
