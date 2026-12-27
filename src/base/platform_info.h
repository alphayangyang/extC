#ifndef EXTC_PLATFORM_INFO_H
#define EXTC_PLATFORM_INFO_H
/* Keep each tuple together. The C compiler selecting it may be different
 * from the compiler which built extc. Capabilities describe the ABI only. */
#define EXTC_WIN_ABI "windows", "win64", "coff", 1, 0
#define EXTC_MAC_ABI "macos", "darwin", "mach-o", 0, 1
#define EXTC_LINUX_ABI "linux", "sysv", "elf", 0, 1
#define EXTC_UNKNOWN_ABI "unknown", "unknown", "unknown", 0, 0
#define EXTC_PLATFORM_TYPE typedef struct ExtcPlatform { \
    const char *os, *abi, *object; int wideArgs, posix; \
    const char *cpu, *endian; unsigned pointerBytes, pointerAlign, longBytes; \
} ExtcPlatform;
#define EXTC_TEXT_INNER(...) #__VA_ARGS__
#define EXTC_TEXT(...) EXTC_TEXT_INNER(__VA_ARGS__)

#ifdef EXTC_DRIVER
EXTC_PLATFORM_TYPE
static const ExtcPlatform hostPlatform = {
#if defined(_WIN32)
    EXTC_WIN_ABI,
#elif defined(__APPLE__)
    EXTC_MAC_ABI,
#elif defined(__linux__)
    EXTC_LINUX_ABI,
#else
    EXTC_UNKNOWN_ABI,
#endif
#if defined(__x86_64__) || defined(_M_X64)
    "x86_64",
#elif defined(__aarch64__) || defined(_M_ARM64)
    "aarch64",
#else
    "unknown",
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    "big",
#else
    "little",
#endif
    sizeof(void *), _Alignof(void *), sizeof(long)
};
/* Build-time programs execute locally, even when their output is cross-compiled. */
static const ExtcPlatform *const runnerPlatform = &hostPlatform;
#else
static const char targetPlatformC[] =
    "#ifndef EXTC_PLATFORM_TYPE_DEFINED\n#define EXTC_PLATFORM_TYPE_DEFINED\n"
    EXTC_TEXT(EXTC_PLATFORM_TYPE) "\n#endif\n"
    "const ExtcPlatform *extc_target_platform(void) {\n"
    "    static const ExtcPlatform target = {\n"
    "#if defined(_WIN32)\n" EXTC_TEXT(EXTC_WIN_ABI) ",\n"
    "#elif defined(__APPLE__)\n" EXTC_TEXT(EXTC_MAC_ABI) ",\n"
    "#elif defined(__linux__)\n" EXTC_TEXT(EXTC_LINUX_ABI) ",\n"
    "#else\n" EXTC_TEXT(EXTC_UNKNOWN_ABI) ",\n#endif\n"
    "#if defined(__x86_64__) || defined(_M_X64)\n\"x86_64\",\n"
    "#elif defined(__aarch64__) || defined(_M_ARM64)\n\"aarch64\",\n"
    "#else\n\"unknown\",\n#endif\n"
    "#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__\n\"big\",\n"
    "#else\n\"little\",\n#endif\n"
    "    sizeof(void *), _Alignof(void *), sizeof(long)};\n"
    "    return &target;\n}\n";
#endif
#endif
