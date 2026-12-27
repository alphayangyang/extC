/* The owning Arena outlives copies of the channel handle. */
typedef struct {
    Live link;
    ExtcMutex mutex;
    ExtcCond readable, writable;
    unsigned char *data;
    size_t capacity, width, head, count;
    bool unbounded, closed;
#ifdef EXTC_CHANNEL_WAKE
    ExtcWake wake;
#endif
    void (*release)(void *);
} Channel;

EXTC_MIR_LOCAL inline void channel_signal(Channel *c, bool readable) {
#ifdef EXTC_CHANNEL_WAKE
    extc_wake_set(&c->wake, readable);
#else
    (void)c; (void)readable;
#endif
}
EXTC_MIR_LOCAL inline size_t channel_slot(Channel *c, size_t offset) {
    size_t remaining = c->capacity - c->head;
    return (offset < remaining ? c->head + offset : offset - remaining) * c->width;
}
EXTC_MIR_LOCAL inline void channel_discard(void *p) {
    Channel *c = p;
#ifdef EXTC_CHANNEL_WAKE
    extc_wake_destroy(&c->wake);
#endif
    extc_cond_destroy(&c->writable);
    extc_cond_destroy(&c->readable);
    extc_mutex_destroy(&c->mutex);
}
EXTC_MIR_LOCAL inline void channel_drop(Live *link) {
    Channel *c = (Channel *)link;
    if (c->release) while (c->count) c->release(c->data + channel_slot(c, --c->count));
    channel_discard(c);
    extc_disown(c->data);
    extc_disown(c);
}
EXTC_MIR_LOCAL inline uint8_t *channel_new(Arena *a, int64_t limit, size_t width, void (*release)(void *),
                                    const char *file, int line) {
    uint64_t capacity = limit > 0 ? (uint64_t)limit : 4;
    if (!width || capacity > SIZE_MAX / width) trap_text(file, line, "channel capacity overflow");
    Channel *c = extc_owned(1, sizeof *c, true);
    if (!c) trap_text(file, line, "out of memory");
    c->data = extc_owned(1, (size_t)capacity * width, false);
    if (!c->data) { extc_disown(c); trap_text(file, line, "out of memory"); }
    if (extc_mutex_init(&c->mutex)) goto fail;
    if (extc_cond_init(&c->readable)) goto drop_mutex;
    if (extc_cond_init(&c->writable)) goto drop_readable;
    c->width = width;
    c->unbounded = limit <= 0;
    c->capacity = (size_t)capacity;
#ifdef EXTC_CHANNEL_WAKE
    extc_wake_init(&c->wake);
#endif
    extc_on_discard(c, channel_discard);
    c->release = release;
    link_live(&a->live, &c->link, channel_drop);
    return (uint8_t *)c;
drop_readable:
    extc_cond_destroy(&c->readable);
drop_mutex:
    extc_mutex_destroy(&c->mutex);
fail:
    extc_disown(c->data);
    extc_disown(c);
    trap_text(file, line, "could not initialize channel");
}
EXTC_MIR_LOCAL inline bool channel_grow(Channel *c) {
    if (c->capacity > SIZE_MAX / c->width / 2) return false;
    size_t bytes = c->capacity * c->width;
    unsigned char *p = extc_owned(1, 2 * bytes, false);
    if (!p) return false;
    size_t begin = c->head * c->width;
    memcpy(p, c->data + begin, bytes - begin);
    memcpy(p + bytes - begin, c->data, begin);
    extc_disown(c->data);
    c->data = p;
    c->capacity *= 2;
    c->head = 0;
    return true;
}
EXTC_MIR_LOCAL inline void channel_wait(Channel *c, ExtcCond *cond) {
    /* Ordinary transitions signal immediately. Check for cancellation
       even if no other participant will ever touch this queue. */
    extc_cond_wait(cond, &c->mutex, 20);
}
EXTC_MIR_LOCAL inline bool channel_send(Channel *c, void *v, const char *file, int line) {
    extc_mutex_lock(&c->mutex);
    while (!c->closed && !c->unbounded && c->count == c->capacity && !task_stopping())
        channel_wait(c, &c->writable);
    if (c->closed || (!c->unbounded && c->count == c->capacity)) {
        extc_mutex_unlock(&c->mutex);
        if (c->release) c->release(v);
        return false;
    }
    if (c->count == c->capacity && !channel_grow(c)) {
        extc_mutex_unlock(&c->mutex);
        if (c->release) c->release(v);
        trap_text(file, line, "channel capacity overflow");
    }
    memcpy(c->data + channel_slot(c, c->count), v, c->width);
    if (!c->count++) channel_signal(c, true);
    extc_cond_signal(&c->readable);
    extc_mutex_unlock(&c->mutex);
    return true;
}
EXTC_MIR_LOCAL inline bool channel_recv(Channel *c, void *out, bool wait) {
    extc_mutex_lock(&c->mutex);
    while (wait && !c->count && !c->closed && !task_stopping())
        channel_wait(c, &c->readable);
    bool take = c->count != 0;
    if (take) {
        memcpy(out, c->data + c->head * c->width, c->width);
        if (++c->head == c->capacity) c->head = 0;
        if (!--c->count && !c->closed) channel_signal(c, false);
        extc_cond_signal(&c->writable);
    }
    extc_mutex_unlock(&c->mutex);
    return take;
}
EXTC_MIR_LOCAL inline void channel_close(Channel *c) {
    extc_mutex_lock(&c->mutex);
    if (!c->closed) {
        c->closed = true;
        if (!c->count) channel_signal(c, true);
        extc_cond_broadcast(&c->readable);
        extc_cond_broadcast(&c->writable);
    }
    extc_mutex_unlock(&c->mutex);
}
#ifdef EXTC_CHANNEL_WAKE
EXTC_MIR_LOCAL inline int64_t channel_fd(Channel *c) {
    extc_mutex_lock(&c->mutex);
    int64_t fd = extc_wake_open(&c->wake, c->count || c->closed);
    extc_mutex_unlock(&c->mutex);
    return fd;
}
#endif
