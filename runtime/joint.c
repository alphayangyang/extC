/* Nonmoving, single graph across the live lexical homes of an invocation.
 * The closed slab collector is independent. Here a pointer may name an
 * interior subobject, an empty suffix, static data, or an unmanaged slot. */
#include <stddef.h>
#include <stdint.h>
#ifndef EXTC_FREESTANDING
#include <string.h>
#endif
#ifndef EXTC_JOINT_MIN
#define EXTC_JOINT_MIN (256u * 1024u)
#endif

typedef struct JointBlock JBlock;
typedef struct JointHold JHold;
typedef struct { const void *ptr; size_t type; } JRoot;
typedef struct JFrame JFrame;
struct JFrame { JFrame *prev; const JRoot *roots; size_t count; };
struct JointHold {
    JHold *next, *all, **back;
    const void *ptr;
    size_t count, stride, type;
};
struct JointBlock {
    JBlock *left, *right, *next, **back, *homeNext, **homeBack, *gray, **grayBack;
    size_t size, stride, type, cursor;
    uint64_t mark, version;
    unsigned priority;
    JBlock *pinNext, **pinBack;
    _Alignas(max_align_t) unsigned char bytes[];
};
typedef struct {
    JBlock *tree, *list, *work, *sweep, *pins;
    JHold *holds;
    size_t live, trigger, admitted, limit;
    uint64_t epoch;
    unsigned order;
    bool marking;
#if defined(EXTC_STORAGE_THREADS) && !defined(EXTC_JOINT_ISOLATED)
    atomic_flag guard;
    _Atomic unsigned parallel;
#endif
} JHeap;
EXTC_ARENA_OPTIONAL static inline uint64_t *j_epoch(void *ptr) {
    return &((JBlock *)((unsigned char *)ptr - offsetof(JBlock,bytes)))->version;
}
static EXTC_RT_LOCAL JHeap j_local;
static EXTC_RT_LOCAL JHeap *j_current;
static EXTC_RT_LOCAL JFrame *j_stack;
static inline JHeap *j_heap(void) {
    return j_current ? j_current : &j_local;
}
static inline void j_lock(JHeap *h) {
#if defined(EXTC_STORAGE_THREADS) && !defined(EXTC_JOINT_ISOLATED)
    while (atomic_flag_test_and_set_explicit(&h->guard, memory_order_acquire)) { }
#else
    (void)h;
#endif
}
static inline void j_unlock(JHeap *h) {
#if defined(EXTC_STORAGE_THREADS) && !defined(EXTC_JOINT_ISOLATED)
    atomic_flag_clear_explicit(&h->guard, memory_order_release);
#else
    (void)h;
#endif
}
static inline bool j_busy(JHeap *h) {
#if defined(EXTC_STORAGE_THREADS) && !defined(EXTC_JOINT_ISOLATED)
    return atomic_load_explicit(&h->parallel, memory_order_acquire) != 0;
#else
    (void)h;
    return false;
#endif
}

/* Iterative lookup; insertion and deletion follow a treap with priorities
 * independent of object addresses. No table proportional to array length. */
static JBlock *j_insert(JBlock *p, JBlock *v) {
    if (!p) return v;
    if ((uintptr_t)v < (uintptr_t)p) {
        JBlock *x = p->left = j_insert(p->left, v);
        if (x->priority > p->priority) { p->left=x->right; x->right=p; return x; }
    } else {
        JBlock *x = p->right = j_insert(p->right, v);
        if (x->priority > p->priority) { p->right=x->left; x->left=p; return x; }
    }
    return p;
}
static JBlock *j_merge(JBlock *a, JBlock *b) {
    if (!a || !b) return a ? a : b;
    if (a->priority > b->priority) { a->right=j_merge(a->right,b); return a; }
    b->left=j_merge(a,b->left); return b;
}
static inline JBlock *j_find(JHeap *h, uintptr_t key) {
    for (JBlock *p=h->tree; p;) {
        uintptr_t at=(uintptr_t)p->bytes;
        if (key < at) p=p->left;
        else if (key-at > p->size) p=p->right;
        else return p;
    }
    return NULL;
}
static inline void j_pop(JBlock *p) {
    if (!p->grayBack) return;
    *p->grayBack=p->gray;
    if (p->gray) p->gray->grayBack=p->grayBack;
    p->grayBack=NULL;
}
static inline void j_free(JHeap *h, JBlock *p) {
    JBlock **slot=&h->tree;
    while (*slot!=p) slot=(uintptr_t)p < (uintptr_t)*slot ? &(*slot)->left : &(*slot)->right;
    *slot=j_merge(p->left,p->right);
    if (h->sweep==p) h->sweep=p->next;
    j_pop(p);
    if (p->pinBack) {
        *p->pinBack=p->pinNext;
        if (p->pinNext) p->pinNext->pinBack=p->pinBack;
    }
    *p->back=p->next;
    if (p->next) p->next->back=p->back;
    *p->homeBack=p->homeNext;
    if (p->homeNext) p->homeNext->homeBack=p->homeBack;
    h->live-=sizeof *p+p->size;
    extc_disown(p);
}
static void j_leave(Arena *a) {
    if (!a->joint && !a->holds) return;
    JHeap *h=j_heap();
    j_lock(h);
    while (a->joint) j_free(h,a->joint);
    while (a->holds) {
        JHold *w=a->holds;
        a->holds=w->next;
        *w->back=w->all;
        if (w->all) w->all->back=w->back;
        extc_disown(w);
    }
    j_unlock(h);
}
/* The generated visitor only follows MIR pointer fields and active tags.
 * Read the representation via memcpy, including from a dead pinned local.
 * Never dereference an unrecognized application pointer. */
static void j_visit(JHeap *, size_t, const void *, bool);
static void j_globals(JHeap *);
static inline void j_enqueue(JHeap *h, JBlock *p) {
    if (!p->type || p->grayBack) return;
    p->cursor=0;
    p->gray=h->work;
    if (p->gray) p->gray->grayBack=&p->gray;
    h->work=p;
    p->grayBack=&h->work;
}
static inline void j_edge(JHeap *h, const void *src, bool pin) {
    uintptr_t key=0;
    memcpy(&key,src,sizeof(void *));
    JBlock *p=key ? j_find(h,key) : NULL;
    if (!p) return;
    if (pin && !p->pinBack) {
        p->pinNext=h->pins;
        if (p->pinNext) p->pinNext->pinBack=&p->pinNext;
        h->pins=p;
        p->pinBack=&h->pins;
    }
    if (h->marking && p->mark!=h->epoch) {
        p->mark=h->epoch;
        j_enqueue(h,p);
    }
}
static void j_roots(JHeap *h) {
    for (JFrame *s=j_stack; s; s=s->prev)
        for (size_t k=0; k<s->count; ++k)
            j_visit(h,s->roots[k].type,s->roots[k].ptr,false);
    for (JHold *w=h->holds; w; w=w->all)
        for (size_t n=0; n<w->count; ++n)
            j_visit(h,w->type,(const unsigned char *)w->ptr+n*w->stride,false);
    j_globals(h);
}
static inline size_t j_threshold(size_t n) {
    return n > SIZE_MAX/2 - EXTC_JOINT_MIN ? SIZE_MAX : 2*n + EXTC_JOINT_MIN;
}
static void j_start(JHeap *h) {
    if (++h->epoch==0) {
        for (JBlock *p=h->list; p; p=p->next) p->mark=0;
        ++h->epoch;
    }
    h->marking=true;
    h->limit=j_threshold(h->live);
    h->admitted=0;
    for (JBlock *p=h->pins; p; p=p->pinNext) {
        p->mark=h->epoch;
        j_enqueue(h,p);
    }
    j_roots(h);
}
/* The mark cursor belongs to its block. A nested discovery prepends
 * work without losing the suspended suffix. New blocks are born black
 * and outside the sweep snapshot. No call into user code while tracing. */
static void j_step(JHeap *h, size_t budget) {
    while (budget && h->marking) {
        JBlock *p=h->work;
        if (!p) {
            j_roots(h);
            if (h->work) continue;
            h->marking=false;
            h->sweep=h->list;
            break;
        }
        size_t off=p->cursor;
        if (p->size-off<=p->stride) j_pop(p);
        else p->cursor+=p->stride;
        j_visit(h,p->type,p->bytes+off,false);
        --budget;
    }
    while (budget && h->sweep) {
        JBlock *p=h->sweep;
        h->sweep=p->next;
        if (p->mark!=h->epoch && !p->pinBack) j_free(h,p);
        --budget;
    }
    if (!h->marking && !h->sweep) h->trigger=j_threshold(h->live);
}
EXTC_ARENA_OPTIONAL static void *j_new(size_t type, size_t stride, Arena *a, size_t size,
                                      const char *file, int line) {
    if (size>SIZE_MAX-sizeof(JBlock)-sizeof(uint64_t)) trap_text(file,line,"invalid allocation size");
    size_t cost=sizeof(JBlock)+size;
    JHeap *h=j_heap();
    j_lock(h);
    if (!j_busy(h)) {
        if (!h->trigger) h->trigger=EXTC_JOINT_MIN;
        if (!h->marking && !h->sweep && (cost>=h->trigger || h->live>=h->trigger-cost)) j_start(h);
        if (h->marking || h->sweep) {
            bool drain=cost>=h->limit || h->admitted>=h->limit-cost;
            j_step(h,drain ? SIZE_MAX : 32 + cost/8);
            if (h->marking || h->sweep) h->admitted+=cost;
        }
    }
    JBlock *p=extc_owned(1,cost+(size==0),true);
    if (!p) { j_unlock(h); trap_text(file,line,"out of memory"); }
    p->mark=h->epoch;
    p->type=size ? type : 0;
    p->size=size;
    p->stride=stride;
    p->priority=h->order=h->order*1664525u+1013904223u;
    p->homeNext=a->joint;
    if (p->homeNext) p->homeNext->homeBack=&p->homeNext;
    p->homeBack=&a->joint;
    a->joint=p;
    p->next=h->list;
    if (p->next) p->next->back=&p->next;
    p->back=&h->list;
    h->list=p;
    h->tree=j_insert(h->tree,p);
    h->live+=cost;
    j_unlock(h);
    return p->bytes;
}

#ifdef EXTC_JOINT_TYPED
/* Plain slots have no drop hook. The bitmap only publishes initialized
 * values to the tracer. Two disjoint slices can touch the same bitmap byte,
 * so serialize metadata changes on a shared heap, never user cleanup. */
static inline void j_slots_set(Lease *l, const void *p, size_t count) {
    if (!l || !count) return;
    JHeap *h=j_heap();
    j_lock(h);
    size_t base=slot_index(l,p);
    if (count>l->length-base) lease_abort();
    for (size_t k=base; k<base+count; ++k)
        l->active[k / 8] |= 1u << (k % 8);
    if (l->high<base+count) l->high=base+count;
    j_unlock(h);
}
static inline void j_slots_clear(Lease *l, const void *p, uint64_t lo, uint64_t hi, uint64_t length) {
    if (!l || lo>=hi) return;
    JHeap *h=j_heap();
    j_lock(h);
    slot_clear(l,p,lo,hi,length);
    j_unlock(h);
}
#endif

/* Explicit cleanup and proven lexical homes can contain links into a
 * different home. The watch is removed before its storage is released. */
EXTC_ARENA_OPTIONAL static void j_watch(Arena *a, const void *addr, size_t n,
                                         size_t stride, size_t type, bool reusable) {
    if (!n) return;
    JHeap *h=j_heap();
    j_lock(h);
    JHold *w=a->holds;
    if (reusable) {
        while (w && w->ptr!=addr) w=w->next;
    } else w=NULL;
    if (!w) {
        w=extc_owned(1,sizeof *w,true);
        if (!w) { j_unlock(h); trap_text("<gc>",0,"out of memory"); }
        w->ptr=addr;
        w->next=a->holds;
        a->holds=w;
        w->all=h->holds;
        w->back=&h->holds;
        if (w->all) w->all->back=&w->all;
        h->holds=w;
    }
    w->count=n; w->type=type; w->stride=stride;
    j_unlock(h);
}
EXTC_ARENA_OPTIONAL static inline void j_write(size_t type, const void *value) {
    JHeap *h=j_heap();
    if (!j_busy(h) && h->marking) j_visit(h,type,value,false);
}
EXTC_ARENA_OPTIONAL static void j_expose(size_t type, const void *value) {
    JHeap *h=j_heap();
    j_lock(h);
    JBlock *end=h->pins;
    j_visit(h,type,value,true);
    /* Traverse only newly exposed objects. A position is linked before
     * its children, so cycles do not require recursion or a visited set. */
    while (!j_busy(h) && h->pins!=end) {
        JBlock *first=h->pins;
        for (JBlock *p=first; p!=end; p=p->pinNext)
            if (p->type) for (size_t off=0; off<p->size; off+=p->stride)
                j_visit(h,p->type,p->bytes+off,true);
        end=first;
    }
    j_unlock(h);
}
#if defined(EXTC_STORAGE_THREADS) && !defined(EXTC_JOINT_ISOLATED)
/* Count shared launches until native join and result publication. Every
 * launch has a compiler-published root frame, even a second submission in
 * the same group. Settle the previous round before the first worker can
 * mutate the graph. Cancelling it instead could starve every sweep. */
static inline void j_parallel_begin(void) {
    JHeap *h=j_heap();
    j_lock(h);
    if (atomic_fetch_add(&h->parallel,1)==0) {
        if (!h->marking && !h->sweep && h->live >= (h->trigger ? h->trigger : EXTC_JOINT_MIN))
            j_start(h);
        if (h->marking || h->sweep) j_step(h,SIZE_MAX);
    }
    j_unlock(h);
}
static inline void j_parallel_end(void) {
    atomic_fetch_sub(&j_heap()->parallel,1);
}

/* The typed slot lives inside Work and cannot fail to register during
 * cancellation. Publish it before dropping the last shared reservation.
 * An unclaimed or repeatable result remains a root until group cleanup. */
EXTC_ARENA_OPTIONAL static inline void j_result_hold(JHold *w, const void *ptr) {
    JHeap *h=j_heap();
    j_lock(h);
    w->ptr=ptr;
    w->count=1;
    w->all=h->holds;
    if (w->all) w->all->back=&w->all;
    w->back=&h->holds;
    h->holds=w;
    j_unlock(h);
}
EXTC_ARENA_OPTIONAL static inline void j_result_drop(JHold *w) {
    JHeap *h=j_heap();
    j_lock(h);
    *w->back=w->all;
    if (w->all) w->all->back=w->back;
    j_unlock(h);
}
#endif

#if defined(EXTC_JOINT_ISOLATED) || defined(EXTC_JOINT_MIXED)
/* Importing worker results can be the parent's only source of growth.
 * The caller publishes its frame before both nursery entry and await. */
static inline void j_receipt(void) {
    JHeap *h=j_heap();
#ifdef EXTC_JOINT_MIXED
    if (j_busy(h)) return;
#endif
    if (!h->marking && !h->sweep && h->live >= (h->trigger ? h->trigger : EXTC_JOINT_MIN))
        j_start(h);
    if (h->marking || h->sweep) j_step(h,h->admitted>=h->limit ? SIZE_MAX : 64);
}
/* After a successful join only the destination owns these objects.
 * Keep their addresses and home lists intact. Rescan imports during a
 * parent mark and insert ahead of a parent sweep snapshot. */
static void j_adopt(JHeap *from) {
    JHeap *h=j_heap();
#ifdef EXTC_JOINT_MIXED
    /* A shared sibling can allocate while the parent imports this heap. */
    j_lock(h);
#endif
    while (from->work) j_pop(from->work);
    for (JBlock *p=from->list, *next; p; p=next) {
        next=p->next;
        p->mark=h->epoch;
        if (p->pinBack) {
            p->pinNext=h->pins;
            if (p->pinNext) p->pinNext->pinBack=&p->pinNext;
            p->pinBack=&h->pins;
            h->pins=p;
        }
        p->next=h->list;
        if (p->next) p->next->back=&p->next;
        p->back=&h->list;
        h->list=p;
        p->left=p->right=NULL;
        p->priority=h->order=h->order*1664525u+1013904223u;
        h->tree=j_insert(h->tree,p);
        if (h->marking) j_enqueue(h,p);
    }
    for (JHold *w=from->holds, *next; w; w=next) {
        next=w->all;
        w->all=h->holds;
        if (w->all) w->all->back=&w->all;
        w->back=&h->holds;
        h->holds=w;
    }
    if (h->marking || h->sweep)
        h->admitted=from->live>=h->limit-h->admitted ? h->limit : h->admitted+from->live;
    h->live+=from->live;
    *from=(JHeap){0};
#ifdef EXTC_JOINT_MIXED
    j_unlock(h);
#endif
}
#endif
