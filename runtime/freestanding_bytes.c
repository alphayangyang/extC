/* Optional for targets without compiler-provided byte routines. Compile once
 * with -ffreestanding, without LTO, and link only if the platform needs it.
 * The address model for memmove is flat. */
#include <stddef.h>
#include <stdint.h>

#if __STDC_HOSTED__
#error "compile freestanding_bytes.c with -ffreestanding"
#endif

void *memset(void *dest, int value, size_t count) {
    unsigned char *d = dest;
    for (size_t i = 0; i < count; ++i) d[i] = (unsigned char)value;
    return dest;
}

void *memcpy(void *restrict dest, const void *restrict src, size_t count) {
    unsigned char *d = dest;
    const unsigned char *s = src;
    for (size_t i = 0; i < count; ++i) d[i] = s[i];
    return dest;
}

void *memmove(void *dest, const void *src, size_t count) {
    unsigned char *d = dest;
    const unsigned char *s = src;
    if ((uintptr_t)d > (uintptr_t)s && (uintptr_t)d - (uintptr_t)s < count) {
        while (count) { --count; d[count] = s[count]; }
    } else {
        for (size_t i = 0; i < count; ++i) d[i] = s[i];
    }
    return dest;
}

int memcmp(const void *lhs, const void *rhs, size_t count) {
    const unsigned char *a = lhs, *b = rhs;
    for (size_t i = 0; i < count; ++i)
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    return 0;
}
