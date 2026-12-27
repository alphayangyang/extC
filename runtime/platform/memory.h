/* Commit before first use and after decommit. Discard preserves access.
 * Neither discard nor decommit promises zero-filled bytes on reuse. */
#ifndef EXTC_VM_H
#define EXTC_VM_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
/* Only a subset of the private interface is needed in each product. */
#if defined(__GNUC__) || defined(__clang__)
#define EXTC_VM_INLINE static inline __attribute__((unused))
#else
#define EXTC_VM_INLINE static inline
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
EXTC_VM_INLINE size_t extc_page_size(void) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
}
EXTC_VM_INLINE size_t extc_alloc_granularity(void) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwAllocationGranularity;
}
EXTC_VM_INLINE void *extc_vm_reserve(size_t n) {
    return VirtualAlloc(NULL, n, MEM_RESERVE, PAGE_NOACCESS);
}
EXTC_VM_INLINE bool extc_vm_commit(void *p, size_t n) {
    return VirtualAlloc(p, n, MEM_COMMIT, PAGE_READWRITE) != NULL;
}
EXTC_VM_INLINE void *extc_vm_pool_reserve(size_t n) { return extc_vm_reserve(n); }
EXTC_VM_INLINE bool extc_vm_pool_commit(void *p, size_t n) { return extc_vm_commit(p, n); }
EXTC_VM_INLINE bool extc_vm_protect(void *p, size_t n, int mode) {
    DWORD old, flags = mode == 0 ? PAGE_NOACCESS : mode == 1 ? PAGE_READONLY : PAGE_READWRITE;
    return VirtualProtect(p, n, flags, &old) != 0;
}
EXTC_VM_INLINE bool extc_vm_discard(void *p, size_t n) {
    return VirtualAlloc(p, n, MEM_RESET, PAGE_READWRITE) != NULL;
}
EXTC_VM_INLINE bool extc_vm_decommit(void *p, size_t n) {
    return VirtualFree(p, n, MEM_DECOMMIT) != 0;
}
EXTC_VM_INLINE bool extc_vm_release(void *base, size_t n) {
    (void)n;
    return VirtualFree(base, 0, MEM_RELEASE) != 0;
}
#else
#include <sys/mman.h>
#if defined(__linux__) && !defined(MADV_DONTNEED)
/* Strict C11 hides the Linux advice constants and prototype. */
#include <asm/mman.h>
extern int madvise(void *, size_t, int);
#endif
/* Classic C units also declare read and write with byte-pointer types. */
extern int getpagesize(void);
EXTC_VM_INLINE size_t extc_page_size(void) {
    int n = getpagesize();
    return n > 0 ? (size_t)n : 0;
}
EXTC_VM_INLINE size_t extc_alloc_granularity(void) { return extc_page_size(); }
/* Anonymous writable memory is demand-paged. Avoid a protection change
 * and a separate VMA for every buddy allocation. */
EXTC_VM_INLINE void *extc_vm_map(size_t n, int prot) {
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#endif
    void *p = mmap(NULL, n, prot, flags, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
EXTC_VM_INLINE bool extc_vm_protect(void *p, size_t n, int mode) {
    int flags = mode == 0 ? PROT_NONE : mode == 1 ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect(p, n, flags) == 0;
}
EXTC_VM_INLINE void *extc_vm_reserve(size_t n) { return extc_vm_map(n, PROT_NONE); }
EXTC_VM_INLINE bool extc_vm_commit(void *p, size_t n) { return extc_vm_protect(p, n, 2); }
EXTC_VM_INLINE void *extc_vm_pool_reserve(size_t n) { return extc_vm_map(n, PROT_READ | PROT_WRITE); }
EXTC_VM_INLINE bool extc_vm_pool_commit(void *p, size_t n) { (void)p; (void)n; return true; }
EXTC_VM_INLINE bool extc_vm_discard(void *p, size_t n) {
    return madvise(p, n, MADV_DONTNEED) == 0;
}
EXTC_VM_INLINE bool extc_vm_decommit(void *p, size_t n) { return extc_vm_discard(p, n); }
EXTC_VM_INLINE bool extc_vm_release(void *base, size_t n) { return munmap(base, n) == 0; }
#endif

EXTC_VM_INLINE void extc_vm_huge(void *p, size_t n) {
#ifdef MADV_HUGEPAGE
    (void)madvise(p, n, MADV_HUGEPAGE);
#else
    (void)p; (void)n;
#endif
}

EXTC_VM_INLINE bool extc_vm_round(uint64_t n, size_t page, size_t *out) {
    if (!page || n > SIZE_MAX - (page - 1)) return false;
    *out = n ? ((size_t)n + page - 1) / page * page : page;
    return true;
}

/* Only pages wholly contained in the dead interval may be discarded. */
EXTC_VM_INLINE size_t extc_vm_interior(uintptr_t start, size_t n, size_t page, size_t *skip) {
    if (!page || n > UINTPTR_MAX - start) return 0;
    *skip = (page - start % page) % page;
    return n > *skip ? (n - *skip) / page * page : 0;
}
#endif
