/* MIR G4. One non-moving pool per allocation layout. gc_layout and gc_trace are
 * supplied by the typed layout. Only the mutator advances this region. */
#ifndef EXTC_MIR_GC_FLOOR
#define EXTC_MIR_GC_FLOOR 1048576u
#endif
#ifndef EXTC_MIR_GC_BATCH
#define EXTC_MIR_GC_BATCH 256
#endif
#ifndef EXTC_MIR_GC_EVERY
#define EXTC_MIR_GC_EVERY 64
#endif
#if EXTC_MIR_GC_BATCH < 1 || EXTC_MIR_GC_BATCH > 256 || EXTC_MIR_GC_EVERY < 1 || EXTC_MIR_GC_FLOOR < 1
#error "invalid MIR collector quota"
#endif

enum { GC_SLAB = 1024, GC_SWEEP = 512 };
typedef struct GcEdge GcEdge;
struct GcEdge {
    const void *field;
    const void *value;
    GcEdge *sibling;      /* same source slot, at most eight fields */
    GcEdge *next, **back; /* target region's incoming list */
};
typedef struct GcSlot GcSlot;
typedef struct GcSlab GcSlab;
/* A slot points to one of its slab's two colors. Color and ownership
 * share one word. Each slot can enter the grey stack only once per round,
 * so the slab can reserve all pending indices without allocating in a barrier. */
typedef struct { GcSlab *slab; } GcColor;
/* Payload immediately follows the aligned header. A dead payload holds
 * the free link and owner. Live payloads have their emitted C type. */
struct GcSlot { _Alignas(uint64_t) GcColor *tag; };
typedef struct { GcSlot *next; GcSlab *former; } GcFree;
typedef struct { GcSlab *head; GcSlot *free; } GcPool;
struct GcSlab {
    size_t pool, stride, capacity;
    unsigned char *slots;
    GcSlab *next, *greyNext;
    struct GcRegion *owner;
    GcEdge **edges;
    GcColor colors[2];
    size_t used, pending;
    uint16_t stack[GC_SLAB];

};
struct GcRegion {
    GcSlab *slabs, *cursor, *grey;
    Arena *arena;
    GcEdge *incoming, *seed, *spare;
    GcPool pools[GC_POOLS];
    GcSlot *partial;
    size_t offset, bytes, liveBytes;
    size_t index, occupied, traced, trigger, credit, pressureAt, tick;
    enum { GC_IDLE, GC_MARK, GC_RECLAIM } phase;
    bool color;
#ifdef EXTC_MIR_GC_STATS
    size_t peakBytes, reserved, scanned, maxScan, segments, allocated;
    size_t rounds, released, reused, peak, steps, forced, barriers, roots, slabsMade, links, unlinks, seeded, deferred;
#endif
};

static inline GcSlot *gc_header(const void *p) {
    return (GcSlot *)((unsigned char *)p - sizeof(GcSlot));
}

/* A single layout has a compile-time stride, so shading needs no
 * variable division. All pools still share one marking algorithm. */
static inline size_t gc_stride(size_t size) {
    size_t align = _Alignof(GcSlot);
    size_t payload = size < sizeof(GcFree) ? sizeof(GcFree) : size;
    return sizeof(GcSlot) + (payload + align - 1) / align * align;
}

static inline size_t gc_pool(const GcSlab *slab) {
    return GC_POOLS == 1 ? 0 : slab->pool;
}

static inline size_t gc_step(const GcSlab *slab) {
    return GC_POOLS == 1 ? gc_stride(gc_layout[0].size) : slab->stride;
}

static inline GcSlot *gc_at(GcSlab *slab, size_t index) {
    return (GcSlot *)(slab->slots + index * gc_step(slab));
}

static inline size_t gc_index(GcSlab *slab, const GcSlot *slot) {
    return ((const unsigned char *)slot - slab->slots) / gc_step(slab);
}

static inline void gc_shade(const void *p) {
    if (!p) return;
    GcSlot *slot = gc_header(p);
    GcSlab *slab = slot->tag->slab;
    struct GcRegion *g = slab->owner;
    GcColor *tag = &slab->colors[g->color];
    if (slot->tag == tag) return;
    slot->tag = tag;
    if (!slab->pending) {
        slab->greyNext = g->grey;
        g->grey = slab;
    }
    slab->stack[slab->pending++] = (uint16_t)gc_index(slab, slot);
}

static inline struct GcRegion *gc_owner(const void *p) {
    return gc_header(p)->tag->slab->owner;
}

static inline void gc_visit(struct GcRegion *g, const void *p) {
    if (p && (!GC_CROSS || gc_owner(p) == g)) gc_shade(p);
}

static inline void gc_preserve(const void *p) {
    if (!p) return;
    struct GcRegion *g = gc_owner(p);
    if (g->phase != GC_MARK) return;
#ifdef EXTC_MIR_GC_STATS
    ++g->barriers;
#endif
    gc_shade(p);
}

/* Unlink before invalidating the field, including sweep and bulk exit.
 * The target may still be partway through its incoming snapshot. */
static void gc_detach(struct GcRegion *src, GcEdge **pos) {
    GcEdge *e = *pos;
    struct GcRegion *dst = gc_owner(e->value);
    gc_preserve(e->value);
    if (dst->seed == e) dst->seed = e->next;
    *e->back = e->next;
    if (e->next) e->next->back = e->back;
    *pos = e->sibling;
    e->sibling = src->spare;
    src->spare = e;
#ifdef EXTC_MIR_GC_STATS
    ++src->unlinks;
#endif
}

static void gc_clear(GcSlab *slab, size_t index) {
    if (!slab->edges) return;
    GcEdge **pos = &slab->edges[index];
    while (*pos) gc_detach(slab->owner, pos);
}

static inline GC_OPTIONAL void gc_store(const void *base, const void *field,
                                        const void *old, const void *value) {
    if (old == value) return;
    gc_preserve(value);
    if (!GC_CROSS) {
        gc_preserve(old);
        return;
    }
    GcSlab *slab = gc_header(base)->tag->slab;
    struct GcRegion *src = slab->owner;
    size_t index = gc_index(slab, gc_header(base));
    if (old && gc_owner(old) != src) {
        GcEdge **pos = &slab->edges[index];
        while (*pos && (*pos)->field != field) pos = &(*pos)->sibling;
        if (!*pos) trap_text("<mir-gc>", 0, "missing incoming edge");
        gc_detach(src, pos);
    } else gc_preserve(old);
    if (!value || gc_owner(value) == src) return;

    struct GcRegion *dst = gc_owner(value);
    if (!slab->edges)
        slab->edges = arena_new(src->arena, slab->capacity * sizeof(GcEdge *), "<mir-gc>", 0);
    GcEdge *e = src->spare;
    if (e) src->spare = e->sibling;
    else e = arena_new(src->arena, sizeof *e, "<mir-gc>", 0);
    *e = (GcEdge){field, value, slab->edges[index], dst->incoming, &dst->incoming};
    if (e->next) e->next->back = &e->next;
    slab->edges[index] = dst->incoming = e;
#ifdef EXTC_MIR_GC_STATS
    ++src->links;
#endif
}
#undef GC_OPTIONAL

static inline void gc_trace(struct GcRegion *g, size_t type, const void *raw, size_t begin, size_t end);

static void gc_seed(struct GcRegion *g, GcRoots roots) {
    for (size_t k = 0; k < roots.count; ++k) {
        GcRoot root = roots.slots[k];
        if (root.type) gc_trace(g, root.type, root.address, 0, SIZE_MAX);
        else {
            const void *p;
            memcpy(&p, root.address, sizeof p);
            gc_visit(g, p);
        }
    }
#ifdef EXTC_MIR_GC_STATS
    g->roots += roots.width;
#endif
}

/* One advance does bounded work. A crossing allocation can pay for
 * several advances. Neither the whole allocation nor exit has a time bound. */
static void gc_advance(struct GcRegion *g) {
#ifdef EXTC_MIR_GC_STATS
    ++g->steps;
#endif
    if (g->phase == GC_MARK) {
        for (size_t n = 0; n < 256 && g->seed; ++n) {
            gc_shade(g->seed->value);
            g->seed = g->seed->next;
#ifdef EXTC_MIR_GC_STATS
            ++g->seeded;
#endif
        }
        if (g->seed) return;
        /* Limit both slot pops and actual reference positions. A partially
         * scanned black slot remains pending ahead of newly shaded children. */
        size_t budget = 8 * EXTC_MIR_GC_BATCH;
        for (size_t n = 0; n < EXTC_MIR_GC_BATCH; ++n) {
            GcSlot *slot = GC_SEGMENTED ? g->partial : NULL;
            size_t begin = slot ? g->offset : 0;
            size_t pool;
            if (!slot) {
                GcSlab *slab = g->grey;
                if (!slab) break;
                slot = gc_at(slab, slab->stack[--slab->pending]);
                if (!slab->pending) g->grey = slab->greyNext;
                pool = gc_pool(slab);
                ++g->traced;
                g->liveBytes += gc_layout[pool].size;
            } else pool = gc_pool(slot->tag->slab);
            size_t width = gc_layout[pool].width;
            size_t take = width - begin;
            if (GC_SEGMENTED && take > budget) take = budget;
            if (take) gc_trace(g, gc_layout[pool].type, slot + 1, begin, begin + take);
            budget -= take;
#ifdef EXTC_MIR_GC_STATS
            g->scanned += take;
            size_t scanned = 8 * EXTC_MIR_GC_BATCH - budget;
            if (scanned > g->maxScan) g->maxScan = scanned;
#endif
            if (GC_SEGMENTED) {
                if (begin + take < width) {
                    g->partial = slot;
                    g->offset = begin + take;
#ifdef EXTC_MIR_GC_STATS
                    ++g->segments;
#endif
                    return;
                }
                g->partial = NULL;
                if (!budget) break;
            }
        }
        if (g->grey) return;
        g->phase = GC_RECLAIM;
        g->cursor = g->slabs;
        g->index = 0;
    }
    for (size_t n = 0; n < GC_SWEEP && g->cursor; ++n) {
        GcSlot *s = gc_at(g->cursor, g->index++);
        if (s->tag && s->tag != &g->cursor->colors[g->color]) {
            if (GC_CROSS) gc_clear(g->cursor, g->index - 1);
            s->tag = NULL;
            GcPool *pool = &g->pools[gc_pool(g->cursor)];
            *(GcFree *)(s + 1) = (GcFree){pool->free, g->cursor};
            pool->free = s;
            g->bytes -= gc_layout[gc_pool(g->cursor)].size;
            --g->occupied;
#ifdef EXTC_MIR_GC_STATS
            ++g->released;
#endif
        }
        if (g->index == g->cursor->used) {
            g->cursor = g->cursor->next;
            g->index = 0;
        }
    }
    if (!g->cursor) {
        g->phase = GC_IDLE;
        /* Charge the marked snapshot as L. Black allocations admitted
         * during this round are D_round, not part of the trigger live set. */
        size_t twice = g->liveBytes > SIZE_MAX / 2 ? SIZE_MAX : 2 * g->liveBytes;
        g->trigger = twice > EXTC_MIR_GC_FLOOR ? twice : EXTC_MIR_GC_FLOOR;
        g->credit = (g->liveBytes > EXTC_MIR_GC_FLOOR ? g->liveBytes : EXTC_MIR_GC_FLOOR) / 2;
    }
}

static void *gc_new(Arena *arena, size_t kind, GcRoots roots, const char *file, int line) {
    size_t size = gc_layout[kind].size;
    struct GcRegion *g = arena->gc;
    if (!g) {
        g = arena_new(arena, sizeof *g, file, line);
        *g = (struct GcRegion){.arena = arena};
        g->trigger = EXTC_MIR_GC_FLOOR;
        g->credit = EXTC_MIR_GC_FLOOR / 2;
        arena->gc = g;
    }
    if (g->phase == GC_IDLE && g->bytes >= g->trigger) {
        /* The model seeds directly from each frame, without a flat buffer. */
        g->phase = GC_MARK;
        g->traced = g->liveBytes = 0;
        g->color = !g->color;
        g->tick = 0;
        g->pressureAt = g->credit / 2;
        g->seed = g->incoming;
        for (GcFrame *f = arena->caller; f; f = f->prev) gc_seed(g, f->roots);
        gc_seed(g, roots);
#ifdef EXTC_MIR_GC_STATS
        ++g->rounds;
#endif
    }
    if (g->phase != GC_IDLE) {
        /* K funds marking. Under pressure, pay four times as often
         * without raising the work bound of one advance. Sweep gets
         * its independent word budget on every allocation. */
        if (!g->tick || g->phase == GC_RECLAIM) {
            gc_advance(g);
            g->tick = g->credit <= g->pressureAt ?
                (EXTC_MIR_GC_EVERY - 1) / 4 + 1 : EXTC_MIR_GC_EVERY;
        }
        --g->tick;
        if (g->phase != GC_IDLE && g->credit < size) {
#ifdef EXTC_MIR_GC_STATS
            ++g->forced;
#endif
            do gc_advance(g); while (g->phase != GC_IDLE);
        }
        if (g->phase != GC_IDLE) g->credit -= size;
    }
    GcPool *pool = &g->pools[kind];
    GcSlot *s = pool->free;
    GcSlab *owner;
    if (s) {
        GcFree dead = *(GcFree *)(s + 1);
        pool->free = dead.next;
        owner = dead.former;
#ifdef EXTC_MIR_GC_STATS
        ++g->reused;
#endif
    } else {
        if (!pool->head || pool->head->used == pool->head->capacity) {
            size_t align = _Alignof(GcSlot);
            size_t payload = size < sizeof(GcFree) ? sizeof(GcFree) : size;
            if (payload > SIZE_MAX - sizeof(GcSlab) - sizeof(GcSlot) - align)
                trap_text(file, line, "invalid GC slot size");
            size_t stride = gc_stride(size);
            size_t capacity = (512u * 1024u) / stride;
            if (capacity > GC_SLAB) capacity = GC_SLAB;
            if (!capacity) capacity = 1;
            size_t extent = sizeof(GcSlab) + stride * capacity;
            GcSlab *slab = arena_new(arena, extent, file, line);
            slab->pool = kind;
            slab->stride = stride;
            slab->capacity = capacity;
            slab->slots = (unsigned char *)(slab + 1);
            slab->next = g->slabs;
            slab->owner = g;
            slab->colors[0].slab = slab->colors[1].slab = slab;
            pool->head = g->slabs = slab;
#ifdef EXTC_MIR_GC_STATS
            ++g->slabsMade;
            g->reserved += extent;
#endif
        }
        owner = pool->head;
        s = gc_at(owner, owner->used++);
    }
    s->tag = &owner->colors[g->color];
    ++g->occupied;
    g->bytes += size;
#ifdef EXTC_MIR_GC_STATS
    g->allocated += size;
    if (g->occupied > g->peak) g->peak = g->occupied;
    if (g->bytes > g->peakBytes) g->peakBytes = g->bytes;
#endif
    return s + 1;
}

/* The Arena owns the region and all its slabs. Its existing normal and
 * trap paths release the chunks even in the middle of a round. */
static void gc_drop(struct GcRegion *g) {
    if (!g) return;
    if (GC_CROSS) {
        if (g->incoming) trap_text("<mir-gc>", 0, "incoming edge outlived target");
        for (GcSlab *s = g->slabs; s; s = s->next)
            if (s->edges)
                for (size_t k = 0; k < s->used; ++k) gc_clear(s, k);
    }
#ifdef EXTC_MIR_GC_STATS
    fprintf(stderr, "[mir-gc] rounds=%zu steps=%zu freed=%zu reused=%zu peak_slots=%zu "
            "slabs=%zu forced=%zu barriers=%zu roots=%zu links=%zu unlinks=%zu seeded=%zu deferred=%zu "
            "allocated_bytes=%zu peak_bytes=%zu slab_bytes=%zu scanned=%zu max_scan=%zu segments=%zu\n",
            g->rounds, g->steps,
            g->released, g->reused, g->peak, g->slabsMade, g->forced, g->barriers, g->roots,
            g->links, g->unlinks, g->seeded, g->deferred, g->allocated, g->peakBytes,
            g->reserved, g->scanned, g->maxScan, g->segments);
#endif
}
