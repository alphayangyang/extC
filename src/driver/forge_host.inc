/** @file forge_host.inc
 * @brief Reuse host objects on value-cache misses in a locked Forge job.
 */

/** @brief Additional include paths can change resolution without modifying
 * any previously observed file. Preserve the single-file compiler policy. */
static bool forgeHostOverrides(void) {
    return forgePlanning() && (getenv("CPATH") || getenv("C_INCLUDE_PATH") ||
        getenv("GCC_EXEC_PREFIX") || getenv("COMPILER_PATH") || getenv("LIBRARY_PATH"));
}

/** @brief Give the host helper only the generated MIR command with no
 * user-supplied options. Unsupported platforms and toolchains keep the
 * original command. A failed cache transaction cannot publish a value. */
static int forgeHostBuild(Arena *arena, char *const argv[], const char *manifest, bool *useCache) {
#if defined(__linux__)
    const char *dir = getenv("EXTC_FORGE_HOST_DIR");
    if (forgePlanning() && dir && dir[0] == '/' && *useCache) {
        char binary[32768];
        int n = hostExecutable(binary, sizeof binary);
        if (n <= 0 || (size_t)n >= sizeof binary) return runCmd(argv);
        binary[n] = 0;
        const char *selected = getenv("EXTC_FORGE");
        if (selected && !*selected) selected = NULL;
        if (selected && !hostAbsolute(selected)) return runCmd(argv);
        char *driver = selected ? (char *)selected : arenaPrintf(arena, "%s.forge/native", binary);
        if (access(driver, X_OK)) return runCmd(argv);
        size_t count = 0;
        while (argv[count]) ++count;
        char **args = arenaAlloc(arena, (count + 4) * sizeof *args);
        args[0] = driver;
        args[1] = "--host-object";
        args[2] = (char *)manifest;
        memcpy(args + 3, argv, (count + 1) * sizeof *args);
        Buf event;
        bufInit(&event, arena);
        int status = runCapture(args, &event);
        const char *text = bufCstr(&event);
        if (!status && event.len == 65 && (text[0] == 'H' || text[0] == 'B') &&
            strspn(text + 1, "0123456789abcdef") == 64) {
            forgeEvent(text[0] == 'H' ? "ct-object-hit" : "ct-object-built", text + 1);
            return 0;
        }
        if (status != 77) *useCache = false;
    }
#else
    (void)arena;
    (void)manifest;
    (void)useCache;
#endif
    return runCmd(argv);
}
