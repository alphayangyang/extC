/* A reservation can be protected or handed to a task. Its cleanup record
 * must remain accessible even while no page of the mapping is readable. */
typedef struct ExtcMapping {
    struct ExtcMapping *next;
    uint8_t *base;
    uint64_t bytes;
} ExtcMapping;

static void extc_unmap(void *record) {
    ExtcMapping *m = record;
    (void)extc_plate_release(m->base, m->bytes);
}
static inline uint8_t *extc_reserve_mapping(uint64_t bytes) {
    uint8_t *base = extc_plate_reserve(bytes);
    if (!base || !extc_storage) return base;
    ExtcMapping *m = extc_owned(1, sizeof *m, false);
    if (!m) {
        (void)extc_plate_release(base, bytes);
        return NULL;
    }
    m->base = base;
    m->bytes = bytes;
    extc_on_discard(m, extc_unmap);
    extc_lock_storage();
    m->next = extc_storage->mappings;
    extc_storage->mappings = m;
    extc_unlock_storage();
    return base;
}
static inline int32_t extc_release_mapping(uint8_t *base, uint64_t bytes) {
    if (!extc_storage) return extc_plate_release(base, bytes);
    extc_lock_storage();
    ExtcMapping **at = &extc_storage->mappings;
    while (*at && (*at)->base != base) at = &(*at)->next;
    ExtcMapping *m = *at;
    if (!m || m->bytes != bytes || extc_plate_release(base, bytes)) {
        extc_unlock_storage();
        return -1;
    }
    *at = m->next;
    extc_unlock_storage();
    extc_disown(m);
    return 0;
}
