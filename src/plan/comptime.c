/* The compile-time evaluation site table (`comptime`).
 *
 * A `@comptime` function runs while the program is being built: the checker records every place
 * run-time code asks for its value, the driver runs those calls in a separate program compiled by
 * the same generator, and code generation emits each result as one `static const` object that
 * the site reads. The table below is that record, one entry per site in checker order, so a
 * site's id is its index.
 *
 * The table is process-wide, like the plan's own side tables: the checker runs once per module
 * context and every context writes into the same list, which is why ids are unique across the
 * whole program rather than per module. It is reset by the driver before checking starts.
 */
#include "plan.h"
#include "derived.h"

#include <stdlib.h>
#include <string.h>

static CtSite *g_sites;  /* grown by doubling; never freed, it lives as long as the build */
static int     g_count;
static int     g_cap;

static FuncDef **g_roots;  /* callees only build-time code reaches; same lifetime as the sites */
static int       g_rootsCount;
static int       g_rootsCap;

/**
 * @brief Empty the site table, so a new build starts from id zero.
 */
void planCtReset(void) {
    for (int i = 0; i < g_count; i++) free((void *)g_sites[i].res);
    g_count = 0;
    g_rootsCount = 0;
}

/**
 * @brief Record one call site that asks a `@comptime` function for its value.
 *
 * @param fn    The `@comptime` function being called.
 * @param call  The call expression; its arguments were checked as constant expressions.
 * @param type  The result type, already checked against the value boundary.
 * @param line  Source line of the call, for diagnostics and the emitted comment.
 * @param path  Source file of the call.
 * @return      The new site's id, or -1 when the table could not grow.
 */
int planCtAddCall(FuncDef *fn, Expr *call, Type *type, int line, const char *path) {
    if (g_count == g_cap) {
        int cap = g_cap ? g_cap * 2 : 8;
        CtSite *grown = (CtSite *)realloc(g_sites, (size_t)cap * sizeof(CtSite));
        if (!grown) return -1;
        g_sites = grown;
        g_cap = cap;
    }
    CtSite *s = &g_sites[g_count];
    s->scopeOrder = NULL;
    s->sequence = false;
    s->choices = 0;
    s->requirements = NULL;
    s->siteBinding = NULL;
    s->siteCallee = fn;
    s->siteCall = call;
    s->siteType = type;
    s->line = line;
    s->siteFile = path;
    s->extSym = NULL;
    s->res = NULL;      /* a grown slot carries whatever the heap held */
    s->resLen = 0;
    return g_count++;
}


/** @brief Remember the initial value separately from any later build-time mutation. */
int planCtAddBinding(GlobalDef *binding, const char *path) {
    int id = planCtAddCall(NULL, binding->init, binding->ann, binding->line, path);
    if (id >= 0) g_sites[id].siteBinding = binding;
    return id;
}

/** @brief Resolve one compile-time module slot to its immutable initial snapshot. */
int planCtBinding(const GlobalDef *binding) {
    if (binding)
        for (int i = 0; i < g_count; i++)
            if (g_sites[i].siteBinding == binding) return i;
    return -1;
}

/**
 * @brief How many call sites the checker recorded.
 *
 * @return The number of entries in the site table.
 */
int planCtCount(void) {
    return g_count;
}

/**
 * @brief Read one site by id.
 *
 * @param id  Site id, from zero to `planCtCount()` minus one.
 * @return    The site, or NULL when the id is out of range.
 */
const CtSite *planCtAt(int id) {
    if (id < 0 || id >= g_count) return NULL;
    return &g_sites[id];
}

/**
 * @brief Record a callee that only build-time code reaches.
 *
 * @param f  The callee; NULL ignores this call.
 */
void planCtAddCallee(FuncDef *f) {
    if (!f) return;
    for (int i = 0; i < g_rootsCount; i++)
        if (g_roots[i] == f) return;
    if (g_rootsCount == g_rootsCap) {
        int cap = g_rootsCap ? g_rootsCap * 2 : 8;
        FuncDef **grown = (FuncDef **)realloc(g_roots, (size_t)cap * sizeof(FuncDef *));
        if (!grown) return;                       /* an unrecorded callee only makes the runner fail loudly */
        g_roots = grown;
        g_rootsCap = cap;
    }
    g_roots[g_rootsCount++] = f;
}

/**
 * @brief Tell whether a function is needed by the runner pass only.
 *
 * @param f  The function to ask about; NULL answers false.
 * @return   true when a site calls it, or a call inside build-time code names it.
 */
bool planCtIsRunnerFn(const FuncDef *f) {
    if (!f) return false;
    for (int i = 0; i < g_count; i++)
        if (g_sites[i].siteCallee == f) return true;
    for (int i = 0; i < g_rootsCount; i++)
        if (g_roots[i] == f) return true;
    return false;
}

/**
 * @brief Store the bytes the runner produced for one site.
 *
 * @param id     Site id; out of range ignores this call.
 * @param bytes  The value's bytes; copied.
 * @param n      Byte count; zero drops whatever the site held.
 */
void planCtSetResult(int id, const void *bytes, size_t n) {
    if (id < 0 || id >= g_count) return;
    unsigned char *copy = NULL;
    if (n) {
        copy = (unsigned char *)malloc(n);
        if (!copy) return;
        memcpy(copy, bytes, n);
    }
    free((void *)g_sites[id].res);
    g_sites[id].res = copy;
    g_sites[id].resLen = n;
}

/**
 * @brief Mark a site's value as living outside the generated C.
 *
 * @param id   Site id; out of range ignores this call.
 * @param sym  The C symbol that holds the bytes; NULL puts the value back inline.
 */
void planCtSetExternal(int id, const char *sym) {
    if (id < 0 || id >= g_count) return;
    g_sites[id].extSym = sym;
}

/**
 * @brief The side-file symbol of a site, if it has one.
 *
 * @param id  Site id; out of range answers NULL.
 * @return    The symbol name, or NULL when the value is emitted inline.
 */
const char *planCtExternal(int id) {
    if (id < 0 || id >= g_count) return NULL;
    return g_sites[id].extSym;
}

/**
 * @brief Read back the bytes the runner produced for one site.
 *
 * @param id  Site id; out of range answers NULL.
 * @param n   Out-parameter: byte count; NULL ignores it.
 * @return    The stored bytes, or NULL when the site has no result.
 */
const unsigned char *planCtResult(int id, size_t *n) {
    if (id < 0 || id >= g_count) { if (n) *n = 0; return NULL; }
    if (n) *n = g_sites[id].resLen;
    return g_sites[id].res;
}

/** @brief Keep pure type requests independent from pending module evaluations. */
CtGroup planCtBeginGroup(void) {
    CtGroup saved = {g_sites, g_count, g_cap};
    g_sites = NULL;
    g_count = g_cap = 0;
    return saved;
}

/** @brief Release only the group's packed replies before restoring ordinary sites. */
void planCtEndGroup(CtGroup saved) {
    for (int i = 0; i < g_count; i++) free((void *)g_sites[i].res);
    free(g_sites);
    g_sites = saved.sites;
    g_count = saved.count;
    g_cap = saved.cap;
}

/** @brief Restrict the accepted result of this selector to one of its return sites. */
bool planCtSelect(FuncDef *code, Expr *call, size_t choices) {
    int id = planCtAddCall(code, call, code->ret, code->line, code->srcPath);
    if (id < 0) return false;
    g_sites[id].sequence = code->fieldOwner != NULL;
    g_sites[id].choices = choices;
    return choices != 0;
}

/** @brief Bind the source order without changing the site id read by the product. */
void planCtSetOrder(int id, const char *key) {
    if (id >= 0 && id < g_count) g_sites[id].scopeOrder = key;
}

/** @brief Record each distinct target domain that a frozen result must satisfy at its use sites. */
void planCtRequire(Arena *arena, int id, Type *target, int line) {
    CtSite *site = &g_sites[id];
    for (const CtRequirement *r = site->requirements; r; r = r->next)
        if (r->target == target) return;
    CtRequirement *r = arenaAlloc(arena, sizeof *r);
    *r = (CtRequirement){site->requirements, target, line};
    site->requirements = r;
}

/** @brief Check a packed scalar against every deferred consumer constraint, including on cache hits. */
bool planCtAccepts(int id, const unsigned char *bytes, size_t n) {
    const CtSite *site = planCtAt(id);
    if (!site || !site->requirements) return site != NULL;
    if (!bytes || n > 8) return false;
    uint64_t bits = 0;
    for (size_t k = 0; k < n; ++k) bits |= (uint64_t)bytes[k] << (8*k);
    for (const CtRequirement *r = site->requirements; r; r = r->next) {
        const ValueDomain *d = r->target->valueDomain;
        if (!keysAcceptBits(d->allowed, bits, n, d->bias != 0)) return false;
    }
    return true;
}
