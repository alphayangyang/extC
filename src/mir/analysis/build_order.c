/** @file build_order.c
 * @brief Order pure data dependencies before their consumers, keeping the
 * evaluation of independent build requests stable across instance discovery.
 */
#include "analysis.h"
#include <string.h>
#include <stdlib.h>

typedef struct { MirSet reads, calls; } Inputs;

typedef struct { size_t id; const char *scope; } Key;
typedef struct { size_t *rank, *heap; size_t count; } Ready;

/** @brief Module initializers retain their declared order, followed by bodies
 * in lexical order. Site id breaks ties only within a single invocation group. */
static int compareKeys(const void *left, const void *right) {
    const Key *a = left, *b = right;
    if (!a->scope != !b->scope) return a->scope ? 1 : -1;
    int diff = a->scope ? strcmp(a->scope, b->scope) : 0;
    return diff ? diff : (a->id > b->id) - (a->id < b->id);
}

/** @brief Ranks are unique, including multiple sites on the same source line. */
static bool earlier(Ready *r, size_t a, size_t b) {
    return r->rank[a] < r->rank[b];
}

/** @brief Insert a request with all prerequisites satisfied. */
static void enqueue(Ready *r, size_t id) {
    size_t k = r->count++;
    while (k && earlier(r, id, r->heap[(k - 1) / 2])) {
        r->heap[k] = r->heap[(k - 1) / 2];
        k = (k - 1) / 2;
    }
    r->heap[k] = id;
}

/** @brief Return the first independent action, without changing its slot id. */
static size_t dequeue(Ready *r) {
    size_t id = r->heap[0], last = r->heap[--r->count];
    size_t k = 0;
    while (k * 2 + 1 < r->count) {
        size_t child = k * 2 + 1;
        if (child + 1 < r->count && earlier(r, r->heap[child + 1], r->heap[child])) child++;
        if (!earlier(r, r->heap[child], last)) break;
        r->heap[k] = r->heap[child];
        k = child;
    }
    r->heap[k] = last;
    return id;
}

/** @brief Include address-taking and stores to initialized state. Only the
 * runner's own publication store can precede that object's initialization. */
static Inputs collectInputs(MirModule *m, MirSetPool *pool, MirBody *body, size_t first, size_t past,
                            const size_t *writers, size_t own) {
    Inputs in = {0};
    for (size_t k = first; k < past; k++) {
        MirBlock *block = *(MirBlock **)vecAt(&body->blocks, k);
        for (size_t j = 0; j < block->code.len; j++) {
            MirInst *i = *(MirInst **)vecAt(&block->code, j);
            if (i->place.kind == MP_GLOBAL && i->place.globalId < m->globals.len) {
                size_t producer = writers[i->place.globalId];
                /* A named host binding takes its value from the detached
                 * copy immediately following this job's publication. */
                const MirInst *prev = j ? *(MirInst **)vecAt(&block->code, j-1) : NULL;
                bool copy = i->opcode == MIR_LOAD && prev && mirSnapshotStore(m, prev) &&
                            prev->place.globalId == i->place.globalId;
                if (producer && !((i->opcode == MIR_STORE || copy) && producer - 1 == own))
                    mirInclude(&in.reads, mirOne(pool, producer - 1));
            }
            MirBodyId target = mirCallee(m, i);
            if (target && target < m->bodies.len)
                mirInclude(&in.calls, mirOne(pool, target));
        }
    }
    return in;
}

/** @brief Close reads through actual call targets, including recursive helpers. */
static bool inheritInputs(Inputs *in, const Inputs *functions) {
    bool changed = false;
    for (MirSet call = in->calls; call; call = call->rest)
        changed |= mirInclude(&in->reads, functions[call->id].reads);
    return changed;
}

/** @brief Analyze once before linking the regions of the synthetic entry. */
size_t mirBuildOrder(MirModule *m, const MirBuildRequest *requests,
                     const size_t *writers, size_t *order) {
    size_t n = m->runnerSlots;
    Arena *a = m->arena;
    MirSetPool *pool = mirSetPool(a);
    Inputs *functions = arenaAllocZero(a, m->bodies.len * sizeof *functions);
    for (size_t id = 1; id < m->bodies.len; id++) {
        MirBody *body = vecAt(&m->bodies, id);
        functions[id] = collectInputs(m, pool, body, 0, body->blocks.len, writers, SIZE_MAX);
    }
    bool changed;
    do {
        changed = false;
        for (size_t id = m->bodies.len; id > 1; id--)
            changed |= inheritInputs(&functions[id - 1], functions);
    } while (changed);

    Key *keys = arenaAlloc(a, n * sizeof *keys);
    for (size_t k = 0; k < n; k++) keys[k] = (Key){k, requests[k].scopeOrder};
    qsort(keys, n, sizeof *keys, compareKeys);
    Ready ready = {arenaAlloc(a, n * sizeof(size_t)), arenaAlloc(a, n * sizeof(size_t)), 0};
    for (size_t k = 0; k < n; k++) ready.rank[keys[k].id] = k;
    size_t *count = arenaAllocZero(a, n * sizeof *count);
    MirSet *users = arenaAllocZero(a, n * sizeof *users);
    MirSet *needs = arenaAllocZero(a, n * sizeof *needs);
    MirBody *entry = vecAt(&m->bodies, 0);
    for (size_t k = 0; k < n; k++) {
        Inputs in = collectInputs(m, pool, entry, requests[k].first, requests[k].past, writers, k);
        inheritInputs(&in, functions);
        /* A delayed first argument must not let the next one overtake it.
         * Adjacent sites of the same expanded body form an ordered chain. */
        size_t index = ready.rank[k];
        if (index && keys[index].scope && keys[index - 1].scope &&
            !strcmp(keys[index].scope, keys[index - 1].scope))
            mirInclude(&in.reads, mirOne(pool, keys[index - 1].id));
        needs[k] = in.reads;
        count[k] = mirCount(in.reads);
        if (!count[k]) enqueue(&ready, k);
        for (MirSet dep = in.reads; dep; dep = dep->rest) {
            if (dep->id >= n) return k;
            mirInclude(&users[dep->id], mirOne(pool, k));
        }
    }
    size_t used = 0;
    while (ready.count) {
        size_t id = dequeue(&ready);
        order[used++] = id;
        for (MirSet user = users[id]; user; user = user->rest)
            if (!--count[user->id]) enqueue(&ready, user->id);
    }
    if (used == n) return SIZE_MAX;
    /* Find an actual cycle member rather than a bystander waiting on it. */
    size_t at = 0;
    while (!count[at]) at++;
    for (size_t k = 0; k < n; k++) {
        MirSet dep = needs[at];
        while (dep && !count[dep->id]) dep = dep->rest;
        if (!dep) return at;
        at = dep->id;
    }
    return at;
}
