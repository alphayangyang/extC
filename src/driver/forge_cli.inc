/** @file forge_cli.inc
 * @brief Route project commands to the installed driver without changing single-file builds.
 */

/** @brief Explicit file builds keep their original interface unless Forge is requested. */
static bool forgeCommand(int argc, char **argv) {
    if (argc < 2) return false;
    const char *cmd = argv[1];
    static const char *const commands[] = {
        "new", "add", "pack", "bind", "abi", "lock", "fetch", "vendor", "check", "test", "bench", "query", "serve"
    };
    for (size_t i = 0; i < sizeof commands / sizeof *commands; ++i)
        if (!strcmp(cmd, commands[i])) return true;
    if (strcmp(cmd, "build") && strcmp(cmd, "run")) return false;

    const char *dir = ".";
    bool direct = false;
    for (int i = 2; i < argc && strcmp(argv[i], "--"); ++i) {
        const char *s = argv[i];
        if (!strncmp(s, "--native-contract=", 18)) return true;
        if (!strcmp(s, "--forge") || !strcmp(s, "--why") || !strcmp(s, "--json") || !strcmp(s, "--graph") ||
            !strcmp(s, "--manifest") || !strncmp(s, "--manifest=", 11) || !strcmp(s, "--plan") ||
            !strcmp(s, "--locked") || !strcmp(s, "--offline") || !strcmp(s, "--fresh") ||
            !strcmp(s, "--units") || !strncmp(s, "--units=", 8) || !strcmp(s, "--project") ||
            !strncmp(s, "--project=", 10) || !strcmp(s, "--cc") || !strncmp(s, "--cc=", 5))
            return true;
        if (!strcmp(s, "-I") || !strcmp(s, "-o") || !strcmp(s, "--ccflag") ||
            !strcmp(s, "-l") || !strcmp(s, "-L") || !strcmp(s, "--target-cc") ||
            !strcmp(s, "--host-cc") || !strcmp(s, "-j") || !strcmp(s, "--jobs")) {
            ++i;
        } else if (*s != '-') {
            if (!pathIsDir(s)) direct = true;
            else dir = s;
        } else if (!strcmp(s, "--backend") || !strncmp(s, "--backend=", 10)) {
            direct = true;
        }
    }
    if (direct) return false;
    char path[4096];
    int n = snprintf(path, sizeof path, "%s/packages.toml", dir);
    if (n < 0 || (size_t)n >= sizeof path) return false;
    FILE *f = hostOpen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

/** @brief Locate the installed command next to the running compiler. */
static int forgeCommandRun(int argc, char **argv) {
    char binary[32768], script[sizeof binary + 32];
    int n = hostExecutable(binary, sizeof binary);
    if (n <= 0 || (size_t)n >= sizeof binary) {
        fprintf(stderr, "extc: cannot locate the compiler for project commands\n");
        return 2;
    }
    binary[n] = 0;
    const char *external = getenv("EXTC_FORGE");
    if (external && !*external) external = NULL;
    if (external && !hostAbsolute(external)) {
        fprintf(stderr, "extc: EXTC_FORGE must name an absolute executable path\n");
        return 2;
    }
    snprintf(script, sizeof script, "%s.forge/native", binary);
    FILE *tool = hostOpen(external ? external : script, "rb");
    if (external && !tool) {
        fprintf(stderr, "extc: cannot open EXTC_FORGE %s\n", external);
        return 2;
    }
    if (tool) {
        fclose(tool);
        char **args = calloc((size_t)argc + 3, sizeof *args);
        if (!args) return 1;
        args[0] = external ? (char *)external : script;
        args[1] = "--driver-v1";
        args[2] = binary;
        for (int i = 1; i < argc; ++i) args[i+2] = argv[i];
        int status = runCmd(args);
        free(args);
        return status < 0 ? 1 : status;
    }
    snprintf(script, sizeof script, "%s.forge/forge.py", binary);
    FILE *f = hostOpen(script, "rb");
    if (!f) {
        fprintf(stderr, "extc: missing project driver %s (install the compiler with its tools)\n", script);
        return 2;
    }
    fclose(f);
    char **args = calloc((size_t)argc + 5, sizeof *args);
    if (!args) return 1;
#ifdef _WIN32
    args[0] = "python";
#else
    args[0] = "python3";
#endif
    args[1] = "-I";
    args[2] = "-B";
    args[3] = script;
    args[4] = binary;
    for (int i = 1; i < argc; ++i) args[i+4] = argv[i];
    int status = runCmd(args);
    free(args);
    return status < 0 ? 1 : status;
}
