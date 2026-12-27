#ifndef EXTC_ENTRY_H
#define EXTC_ENTRY_H
#include <stdint.h>

/* Link MIR-generated C with -DEXTC_NO_MAIN. Zero-initialize one runtime per
 * active call. Argument strings are borrowed UTF-8 for the duration of the call. */
#ifndef EXTC_ENTRY_TYPES
#define EXTC_ENTRY_TYPES
typedef struct ExtcRuntime { void *activation; } ExtcRuntime;
typedef struct ExtcArgs { int argc; const char *const *argv; } ExtcArgs;
#endif
#ifndef EXTC_PLATFORM_TYPE_DEFINED
#define EXTC_PLATFORM_TYPE_DEFINED
typedef struct ExtcPlatform {
    const char *os, *abi, *object;
    int wideArgs, posix;
    const char *cpu, *endian;
    unsigned pointerBytes, pointerAlign, longBytes;
} ExtcPlatform;
#endif
#ifdef __cplusplus
extern "C" {
#endif
const ExtcPlatform *extc_target_platform(void);
/* A checked MIR trap prints its diagnostic and returns 1, the same status as
 * an explicit return of 1. The runtime can then be reused. No user cleanup
 * hooks are unwound. This boundary does not intercept foreign exit/abort. */
int32_t extc_program_main(ExtcRuntime *runtime, ExtcArgs args);
#ifdef __cplusplus
}
#endif
#endif
