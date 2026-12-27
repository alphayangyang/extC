#ifndef EXTC_WIN_ARGS_H
#define EXTC_WIN_ARGS_H
/* This macro also becomes generated C via EXTC_TEXT. Keep null arguments
 * independent of the build host's spelling of NULL and Windows exit codes
 * independent of the build host's EXIT_FAILURE. */
#define EXTC_ARG_NULL ((void *)0)
#define EXTC_WINDOWS_MAIN(invoke) \
int main(void) { \
    int count = 0, rc = 1; \
    WCHAR **wide = CommandLineToArgvW(GetCommandLineW(), &count); \
    if (!wide) return rc; \
    char **args = calloc((size_t)count + 1, sizeof *args); \
    if (args) { \
        int i = 0; \
        for (; i < count; ++i) { \
            int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, EXTC_ARG_NULL, 0, EXTC_ARG_NULL, EXTC_ARG_NULL); \
            if (!bytes || !(args[i] = malloc((size_t)bytes))) break; \
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, args[i], bytes, EXTC_ARG_NULL, EXTC_ARG_NULL); \
        } \
        if (i == count) rc = invoke(count, args); \
        for (int j = 0; j < count; ++j) free(args[j]); \
        free(args); \
    } \
    LocalFree(wide); \
    return rc; \
}
#endif
