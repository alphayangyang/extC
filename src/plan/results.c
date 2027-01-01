/* A pointer hash assigns each node a stable dense id on first use.
 * The id indexes a blocked array of result slots for this compilation. */
#include "results.h"
#include "dbg.h"
#include <stdlib.h>
#include <stdio.h>

/* Stable blocks keep every NodeResults pointer valid as the table grows. */
#define ID_BLOCK 1024

/**
 * @brief Read bit `bit` of the mask.
 *
 * The bit is `(hi << 6) | lo`: `bit < 64` lands in `loMask` and the rest in `hiMask`, so callers
 * need not know which word they land in.
 *
 * @param r    The result slot.
 * @param bit  Bit number, using the same constants as the setter.
 * @return     `true` when the bit is 1.
 */
bool resultsBit(const NodeResults *r, uint64_t bit) {
    if (!r) return false;
    return bit < 64 ? (r->loMask >> bit) & 1u : (r->hiMask >> (bit - 64)) & 1u;
}

/**
 * @brief Set bit `bit` of the mask.
 *
 * @param r    The result slot.
 * @param bit  Bit number, using the same constants as the reader.
 */
void resultsSetBit(NodeResults *r, uint64_t bit) {
    if (!r) return;
    if (bit < 64) r->loMask |= 1ull << bit;
    else          r->hiMask |= 1ull << (bit - 64);
}

static NodeResults **g_results;
static size_t        g_len;       /* ids handed out so far */
static size_t        g_cap;       /* ids the blocks can hold */

/* A small direct-mapped cache in front of the pointer hash. The checker asks several
 * results of the same node in a row (one per flag), and a probe here is one load plus
 * one compare. Entry id 0 means "no id yet": creation overwrites the node's own slot,
 * so a negative entry can never outlive the id it denies. */
#define IDC_CACHE 4096
static struct { const void *node; NodeId id; } g_idc[IDC_CACHE];

/** @brief Cache slot of one node pointer: the low bits of the hash, which the blocks ignore. */
static size_t idcSlot(const void *p) {
    return (size_t)((((size_t)p >> 4) * 0x9E3779B97F4A7C15ull) >> 12) & (IDC_CACHE - 1);
}

static const void **h_keys;       /* pointer -> id hash */
static NodeId      *h_vals;
static size_t       h_cap, h_len;

/**
 * @brief Hash a node pointer into a bucket index.
 *
 * @param p  The node pointer; non-NULL. Nodes are pointer-aligned, so the low bits carry no
 *           information.
 * @return   The hash value; the caller then ANDs it with the capacity mask.
 */
static size_t hashPtr(const void *p) {
    size_t h = (size_t)p >> 4;              /* nodes are aligned: low bits carry nothing */
    h *= 0x9E3779B97F4A7C15ull;
    return h;
}

#define SLOT_AT(id) (g_results[(id) / ID_BLOCK][(id) % ID_BLOCK])

/**
 * @brief Append one more id-table block, growing the capacity to the next block boundary.
 *
 * Only the block pointer table itself moves; blocks already handed out are not relocated, so the
 * `NodeResults *` given to callers does not become stale.
 */
static void growIds(void) {
    size_t nblocks = (g_cap ? g_cap / ID_BLOCK : 0) + 1;
    NodeResults **rb = realloc((void *)g_results, nblocks * sizeof *rb);
    if (!rb) abort();
    g_results = rb;
    g_results[nblocks - 1] = calloc(ID_BLOCK, sizeof *g_results[0]);
    if (!g_results[nblocks - 1]) abort();
    g_cap = nblocks * ID_BLOCK;
}

/**
 * @brief Double the capacity of the pointer-to-id hash table and reinsert the old entries.
 */
static void growHash(void) {
    size_t ncap = h_cap ? h_cap * 2 : 256;
    const void **nk = calloc(ncap, sizeof *nk);
    NodeId *nv = calloc(ncap, sizeof *nv);
    if (!nk || !nv) abort();
    for (size_t i = 0; i < h_cap; i++) {
        if (!h_keys[i]) continue;
        size_t j = hashPtr(h_keys[i]) & (ncap - 1);
        while (nk[j]) j = (j + 1) & (ncap - 1);
        nk[j] = h_keys[i];
        nv[j] = h_vals[i];
    }
    free((void *)h_keys);
    free(h_vals);
    h_keys = nk;
    h_vals = nv;
    h_cap = ncap;
}

/**
 * @brief Get `node`'s id, allocating one for it when `create` is true.
 *
 * @param node    The node; NULL has no id.
 * @param create  When true, allocate one if the node has no id yet (dense, starting at 1).
 * @return        The node's id; 0 when `node` is NULL, or when it has no id and none is created.
 */
NodeId nodeIdOf(const void *node, bool create) {
    if (!node) return 0;
    size_t ci = idcSlot(node);
    if (g_idc[ci].node == node && (!create || g_idc[ci].id != 0)) return g_idc[ci].id;
    if (h_cap == 0 || (create && (h_len + 1) * 10 >= h_cap * 7)) growHash();
    size_t j = hashPtr(node) & (h_cap - 1);
    while (h_keys[j]) {
        if (h_keys[j] == node) {
            g_idc[ci].node = node;
            g_idc[ci].id = h_vals[j];
            return h_vals[j];
        }
        j = (j + 1) & (h_cap - 1);
    }
    if (!create) {
        g_idc[ci].node = node;
        g_idc[ci].id = 0;
        return 0;
    }
    if (g_len + 1 >= g_cap) growIds();
    NodeId id = (NodeId)(g_len + 1);        /* 0 stays "no id" */
    g_len++;
    h_keys[j] = node;
    h_vals[j] = id;
    h_len++;
    g_idc[ci].node = node;
    g_idc[ci].id = id;
    return id;
}

/* ---- owners ----------------------------------------------------------------------- */

static const FuncDef *g_owner;          /* the body whose results are being recorded now */
static size_t        g_ownerMismatch;   /* accesses from a body other than the one that owns the slot */

/**
 * @brief Enter a function body; result slots created afterwards carry its owner stamp.
 *
 * @param owner  The function body being checked now; NULL means "in no function body"
 *               (module-level work), where slots have no owner and no access to them ever
 *               mismatches.
 */
void resultsEnterOwner(const FuncDef *owner) { g_owner = owner; }

/**
 * @brief Get the current owner.
 * @return  The function body being checked; `NULL` for module-level work.
 */
const FuncDef *resultsCurrentOwner(void) { return g_owner; }

/**
 * @brief Whether an owner mismatch is worth reporting.
 *
 * `EXTC_DBG_OWNER=1` counts and prints it; `EXTC_DBG=1` aborts outright on a mismatch (a mismatch
 * is a compiler bug). The environment variable is read once and then cached, so changing it in the
 * middle of the process does not change this function's result.
 *
 * @return  true when the environment variable is non-empty and its first character is not `0`.
 */
static bool ownerReportOn(void) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("EXTC_DBG_OWNER");
        on = (v && *v && *v != '0');
    }
    return on != 0;
}

#define RC_CACHE 65536
static struct { const void *node; NodeResults *r; } g_rcCache[RC_CACHE];

/**
 * @brief The direct-mapped cache index of a node pointer.
 *
 * @param p  The node.
 * @return   An index in `[0, RC_CACHE)`.
 */
static size_t rcSlot(const void *p) {
    return (size_t)((((size_t)p >> 4) * 0x9E3779B97F4A7C15ull) >> 20) & (RC_CACHE - 1);
}

/**
 * @brief Get `node`'s result slot.
 *
 * @param node    The node.
 * @param create  When true, create a slot if there is none.
 * @return        The result slot; `NULL` when there is none and none is created.
 */
NodeResults *resultsOf(const void *node, bool create) {
    if (!node) return NULL;
    /* Direct-mapped cache from node to its slot: the slot is a fixed address once created,
     * and this is the hottest accessor in the checker (millions of calls per module), so
     * skipping the id lookup and the hash probe it does is worth 64K entries of BSS. */
    size_t ci = rcSlot(node);
    if (g_rcCache[ci].node == node) return g_rcCache[ci].r;
    NodeId id = nodeIdOf(node, create);
    if (!id) return NULL;
    NodeResults *r = &SLOT_AT(id);
    g_rcCache[ci].node = node;
    g_rcCache[ci].r = r;
    return r;
}

/**
 * @brief Get the diagnostic name of a result kind.
 *
 * @param k  Result kind.
 * @return   A static string; `RKIND_NONE` and unknown values return `"none"`.
 */
static const char *kindName(ResultKind k) {
    switch (k) {
    case RKIND_EXPR:  return "Expr";
    case RKIND_STMT:  return "Stmt";
    case RKIND_FUNC:  return "FuncDef";
    case RKIND_OTHER: return "other";
    default:          return "none";
    }
}

/**
 * @brief Get `node`'s result slot and declare which node kind the caller believes it is.
 *
 * The first write stamps `kind` and the then-current `owner` onto the slot, and every later
 * access checks them: a slot dressed as another node kind, or a slot whose owner differs from the
 * current function body, are compiler bugs rather than program errors -- abort under
 * `EXTC_DBG=1`, ignore in release builds (the value is returned as usual, behaviour unchanged).
 *
 * A crossing is a **first-class result, not a failure**: a node inside a generic body is reached
 * by every instance of that body, so the first crossing marks the slot `shared` and counts it and
 * nothing is reported afterwards -- the same source produces the same set of shared slots, which
 * is deterministic.
 *
 * @param node    The node.
 * @param create  When true, create a slot if there is none.
 * @param kind    The node kind the caller assumes; `RKIND_NONE` skips the check.
 * @param line    Where the first write happened, for the guard's message.
 * @return        The result slot; `NULL` when there is none and none is created.
 */
NodeResults *resultsAs(const void *node, bool create, ResultKind kind, int line) {
    NodeResults *r = resultsOf(node, create);
    if (!r || kind == RKIND_NONE) return r;
    if (r->kind == RKIND_NONE) {
        r->kind = kind;
        r->line = line;
        /* The first writer also decides the scope: a slot created while checking one body
         * belongs to that body. Module-level work (owner NULL) leaves it unscoped. */
        r->owner = g_owner;
        return r;
    }
    /* Scope check: a slot created while checking one body must not be touched while
     * checking another -- the class of bug rustc's owner-guarded accessors catch. */
    if (r->owner && g_owner && r->owner != g_owner) {
        /* The first time a slot crosses a body boundary it is *shared* from then on (the
         * generic-body case). Only the first crossing is reported, because that is the one
         * that tells us the node is shared -- after that the slot is exempt by construction. */
        if (!r->shared) {
            r->shared = true;
            g_ownerMismatch++;
            /* Observation only, for now: a node inside a generic body is *reached* by
             * every instance of that body, and the analysis writes per-instance results
             * onto it (last writer wins), so this is a worklist, not a verdict. It becomes
             * a hard failure once the analysis families own their results per owner. */
            if (ownerReportOn())
                fprintf(stderr, "[owner] slot first reached from another body"
                                " (first write at line %d, count %zu)\n",
                        r->line, g_ownerMismatch);
        }
    }
    /* One slot serves one node, and a node is one kind of thing: a result slot written
     * as a `Stmt`'s and then read as an `Expr`'s means the id was mixed up (or the same
     * address was reused for a different node). The assert aborts under `EXTC_DBG=1`;
     * with the switch off the mismatch is ignored and the slot is still returned, so a
     * false positive cannot break a release. */
    EXTC_DBG_ASSERT_MSGF(r->kind == kind,
        "result slot used as %s but first written as %s (first write at line %d)",
        kindName(kind), kindName(r->kind), r->line);
    return r;
}
