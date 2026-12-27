#include "analysis.h"

/** @brief Preserve the reason an evidence query could not be decided. */
static MirEvidence unavailable(unsigned reason) {
    return (MirEvidence){MIR_INDETERMINATE, reason};
}

/** @brief Accept exactly one supported capability per query. */
static bool validOp(MirCapability op) {
    return op == MIR_CAP_READ || op == MIR_CAP_WRITE || op == MIR_CAP_ALLOC || op == MIR_CAP_RETAIN;
}

/** @brief Distinguish possible operations, proven absence and incomplete summaries.
 *
 * A structural negative proof does not rely on the points-to graph being
 * complete. No relevant MIR opcode in the reachable call graph means no
 * such operation in this MIR. Unknown operations invalidate that proof. */
MirEvidence mirEffectEvidence(const MirFacts *f, MirCapability op) {
    if (!f || !validOp(op)) return unavailable(MIR_GAP_QUERY);
    if (f->limit) return unavailable(MIR_GAP_LIMIT);
    const MirEffects *e = &f->effects;
    unsigned gaps = e->reasons;
    if (op == MIR_CAP_RETAIN) {
        /* A store alone cannot witness retention at this function's exit. */
        if (e->result) return (MirEvidence){MIR_POSSIBLE, gaps};
        for (MirSet s = f->params; s; s = s->rest)
            if (e->stores[s->id]) return (MirEvidence){MIR_POSSIBLE, gaps};
        if (e->operations & op) return unavailable(gaps | MIR_GAP_NO_PROOF);
    } else if (e->operations & op) {
        return (MirEvidence){MIR_POSSIBLE, gaps};
    }
    if (e->unknown || gaps) return unavailable(gaps ? gaps : MIR_GAP_NO_PROOF);
    return (MirEvidence){MIR_PROVEN_ABSENT, 0};
}

/** @brief Require exact provenance to prove membership or absence of a source site.
 *
 * Membership refers to an abstract site when the instruction executes.
 * A singleton from a merge or call is still only a may result. */
MirEvidence mirSourceEvidence(MirAnalyses *a, size_t uid, size_t site) {
    const MirProvenance *v = mirProvenance(a, uid);
    if (!v) return unavailable(MIR_GAP_QUERY);
    const MirFacts *f = mirFacts(a, v->bodyId);
    if (site >= f->siteCount) return unavailable(MIR_GAP_QUERY);
    bool found = mirHas(v->sources, site);
    if (v->exact) return (MirEvidence){found ? MIR_PROVEN_PRESENT : MIR_PROVEN_ABSENT, 0};
    if (found) return (MirEvidence){MIR_POSSIBLE, f->effects.reasons};
    return unavailable(f->effects.reasons | MIR_GAP_NO_PROOF);
}

/** @brief Use a local demand mask and whole-body absence proofs to classify one permission. */
static MirEvidence demand(const MirCapabilities *c, unsigned mask, MirCapability op) {
    if (!validOp(op)) return unavailable(MIR_GAP_QUERY);
    if (mask & op) return (MirEvidence){MIR_POSSIBLE, c->reasons};
    if (c->provenAbsent & op) return (MirEvidence){MIR_PROVEN_ABSENT, 0};
    return unavailable(c->reasons | MIR_GAP_NO_PROOF);
}

/** @brief Check scope bounds before querying a lexical permission demand. */
MirEvidence mirScopeEvidence(const MirCapabilities *c, size_t scope, MirCapability op) {
    if (!c || scope >= c->scopeCount) return unavailable(MIR_GAP_QUERY);
    return demand(c, c->scopes[scope], op);
}

/** @brief Check parameter bounds before querying a formal permission demand. */
MirEvidence mirParamEvidence(const MirCapabilities *c, size_t param, MirCapability op) {
    if (!c || param >= c->paramCount) return unavailable(MIR_GAP_QUERY);
    return demand(c, c->params[param], op);
}
