/* Demand-driven target C providers. These declarations select implementations
 * only. Analysis uses the independently verified signature and effect masks. */
#include "mir_c.h"
#include "runtime_inputs.h"
#include "coroutine.h"
#include "rt_clock.inc"
#include "os.h"
#include "memfind.h"
#include "plate.h"
#include "bufrt.h"
#include "rt_terminal.inc"
#include "rt_mode.inc"
#include "rt_file_open.inc"
#include "rt_files.inc"
#include "rt_process.inc"
#include "rt_path.inc"
#include <string.h>

/** @brief Enable accounting only for the explicit runtime query. */
bool mirDynamicStats(MirModule *m) {
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirDecl *d = mirDecl(m, j);
        const MirBoundary *c = d->boundary;
        const MirType *t = mirType(m, d->returnType);
        if (c && !c->body && !c->exported && c->library && !strcmp(c->library, "extc") &&
            c->symbol && !strcmp(c->symbol, "extc_dyn_liveSlots") && !d->parameterTypes.len &&
            t && t->kind == MT_BUILTIN && !strcmp(t->name, "i64")) return true;
    }
    return false;
}

/** @brief Select target fragments using explicit library imports. */
void mirEmitRuntime(MirModule *m, Buf *out, MirRuntime *rt) {
#ifdef __linux__
    if (m->runnerSlots)
        bufPrintf(out, "#include <string.h>\nstatic void extc_ct_check_peak(void) " EXTC_SOURCE_CHECK_PEAK,
                  EXTC_CT_MEMORY_EXIT);
#endif
    bool plate = false, event = false, clock = false, dns = false, terminal = false;
    bool openOnly = false, dimensions = false, files = false, path = false, process = false;
    bool file = false, env = false, sigpipe = false, wait = false, search = false, copy = false, storage = false;
    for (size_t j = 0; j < m->declarations.len; j++) {
        const MirBoundary *c = mirDecl(m, j)->boundary;
        if (!c || !c->library || !c->symbol) continue;
        if (!strcmp(c->library, "extc-heap") && !strcmp(c->symbol, "extc_memCopy")) copy = true;
        if (!strcmp(c->library, "extc-vm")) plate = true;
        if (!strcmp(c->library, "extc-buf")) storage = true;
        if (!strcmp(c->library, "extc-time")) clock = true;
        if (!strcmp(c->library, "extc-mem")) search = true;
        if (!strcmp(c->library, "libc"))
            terminal |= !strcmp(c->symbol, "tcgetattr") || !strcmp(c->symbol, "tcsetattr") ||
                        !strcmp(c->symbol, "cfmakeraw");
        if (strcmp(c->library, "extc-runtime")) continue;
        const char *s = c->symbol;
        process |= !strncmp(s, "extc_proc_", 10);
        files |= !strncmp(s, "extc_fs_", 8);
        path |= !strncmp(s, "extc_path_", 10);
        event |= !strncmp(s, "extc_epoll_", 11) || !strncmp(s, "extc_sock_", 10) ||
                 !strncmp(s, "extc_unix_", 10) || !strncmp(s, "extc_tcp_", 9);
        rt->raw |= !strcmp(s, "extc_raw_enter") || !strcmp(s, "extc_raw_leave");
        dns |= !strcmp(s, "extc_dns_lookup");
        dimensions |= !strcmp(s, "extc_term_size");
        if (!strcmp(s, "extc_file_open_at") || !strcmp(s, "extc_file_open_cstr")) {
            openOnly = true;
            continue;
        }
        file |= !strncmp(s, "extc_file_", 10) || !strcmp(s, "extc_sendfile") ||
                !strcmp(s, "extc_http_date") || !strcmp(s, "extc_http_parse_date");
        env |= !strcmp(s, "extc_os_envGet");
        wait |= !strcmp(s, "extc_os_waitReadable");
        sigpipe |= !strcmp(s, "extc_os_sigpipe");
    }
    if (dimensions) osEmitDimensions(out);
    if (sigpipe) osSigpipeEmitRuntime(out);
    if (terminal || rt->raw) bufPutn(out, (const char *)extc_rt_mode, extc_rt_mode_len);
    if (rt->raw) bufPutn(out, (const char *)extc_rt_terminal, extc_rt_terminal_len);
    if (file || env || search || copy) bufPuts(out, "#include <string.h>\n");
    if (file || openOnly || env || clock || files) {
        bufPuts(out, "#define extc_die exit\n#define EXTC_NORETURN _Noreturn\n" EXTC_SOURCE_MODE "\n");
        if (env || clock) {
            bufPuts(out, EXTC_SOURCE_ALLOWED "\n");
            bufPuts(out, m->runnerSlots ? EXTC_SOURCE_FORBID(
                "    snprintf(extc_ct_reason, sizeof extc_ct_reason, \"build-time code cannot %s (--comptime-allow=%s)\", what, flag);\n")
                "\n" : EXTC_SOURCE_FORBID("") "\n");
        }
        if (file || openOnly) {
            if (file) {
                bufPuts(out, EXTC_SOURCE_INBUILDDIR "\n");
            } else {
                /* Do not pull HTTP dates and Linux sendfile into ordinary std::fs programs. */
                bufPutn(out, (const char *)extc_rt_file_open, extc_rt_file_open_len);
                bufPuts(out, EXTC_SOURCE_BUILD_PATH "\n");
            }
            bufPuts(out, EXTC_SOURCE_MANIFEST "\n" EXTC_SOURCE_CHECKOPEN "\n" EXTC_SOURCE_NOTEOPEN "\n");
        }
        bufPuts(out, "#undef EXTC_NORETURN\n#undef extc_die\n");
    }
    if (path) bufPutn(out, (const char *)extc_rt_path, extc_rt_path_len);
    if (process) bufPutn(out, (const char *)extc_rt_process, extc_rt_process_len);
    if (files) bufPutn(out, (const char *)extc_rt_files, extc_rt_files_len);
    if (storage) bufRtEmitRuntime(m->arena, out, rt->threads, 0);
    if (plate) plateRtEmitRuntime(out, storage);
    if (clock) bufPutn(out, (const char *)extc_rt_clock, extc_rt_clock_len);
    rt->events = event;
    if (dns) dnsEmitRuntime(m->arena, out);
    if (file) fileLayerEmitRuntime(m->arena, out);
    if (env) osEnvEmitRuntime(out);
    rt->wait = wait;
    if (copy) plateEmitMemCopy(m->arena, out);
    if (search) memfindEmitRuntime(m->arena, out);
    rt->clock = clock;
    rt->pool = storage;
    rt->plate = plate;
}
