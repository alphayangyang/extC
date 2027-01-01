/* Each thread and nested program invocation has its own restore stack. */
typedef struct ExtcTerminal {
    struct ExtcTerminal *previous;
    int fd;
    ExtcMode mode;
} ExtcTerminal;
static _Thread_local ExtcTerminal *extc_terminal;
static _Thread_local bool extc_terminal_worker;
static void extc_terminal_restore(void);

static inline void extc_raw_enter(int32_t fd, const uint8_t *bytes, int64_t length) {
    if (!bytes || length < (int64_t)sizeof(ExtcMode)) trap_text(__FILE__, __LINE__, "invalid terminal snapshot");
    ExtcTerminal *t = extc_rt_malloc(sizeof *t);
    if (!t) {
        (void)extc_terminal_set(fd, 0, bytes);
        trap_text(__FILE__, __LINE__, "out of memory");
    }
    memcpy(&t->mode, bytes, sizeof t->mode);
    t->fd = fd;
    t->previous = extc_terminal;
    extc_terminal = t;
    /* A standalone library call has no program or worker epilogue. */
    static _Thread_local bool registered;
    if (!extc_boundary && !extc_terminal_worker && !registered) {
        if (atexit(extc_terminal_restore)) {
            extc_terminal_restore();
            trap_text(__FILE__, __LINE__, "cannot register terminal cleanup");
        }
        registered = true;
    }
}
static inline int32_t extc_raw_leave(void) {
    ExtcTerminal *t = extc_terminal;
    if (!t) return 0;
    int rc = extc_mode_set(t->fd, 0, &t->mode);
    if (!rc) {
        extc_terminal = t->previous;
        extc_rt_free(t);
    }
    return rc;
}
static void extc_terminal_restore(void) {
    while (extc_terminal) {
        ExtcTerminal *t = extc_terminal;
        if (extc_raw_leave()) {
            extc_terminal = t->previous;
            extc_rt_free(t);
        }
    }
}
