/* Fixture for make test-audit-tier0: a stand-in libtier0_s.so (-DTIER0_LIB)
 * and the program that links it, so it lives in the base namespace. */
#ifdef TIER0_LIB
#include <cstdlib>
extern "C" {
void* Plat_Alloc(int size) { return std::malloc(static_cast<size_t>(size)); }
void Plat_Free(void* p) { std::free(p); }
void* Plat_Realloc(void* p, int size) { return std::realloc(p, static_cast<size_t>(size)); }
}
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cstdio>
#include <dlfcn.h>
extern "C" {
void* Plat_Alloc(int size);
void Plat_Free(void* p);
}
int main()
{
	Plat_Free(Plat_Alloc(1));
	std::printf("main %p\n", dlsym(RTLD_DEFAULT, "Plat_Alloc"));
	return 0;
}
#endif
