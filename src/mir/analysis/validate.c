#include "analysis_internal.h"
#include <string.h>

/** @brief Create a body diagnostic with the declaration line as a fallback location. */
static MirDiagnostic issue(MirBody *fn, size_t uid, int line, const char *code,
                           const char *category, const char *message) {
    return (MirDiagnostic){fn->id, uid, .diag={.line=line > 0 ? line : fn->declarationLine,
        .category=category, .code=code, .msg=message}};
}

/** @brief Attach a secondary instruction span only when it is known and distinct.
 *
 * Source explanations run only after a proof has failed. Keep the complete
 * analysis reasons and site names available to MIR reports. */
static void related(MirAnalyses *a, MirDiagnostic *d, size_t uid, const char *label) {
    if (uid == d->uid || uid >= a->origins->spans.len) return;
    SourceSpan span = *(SourceSpan *)vecAt(&a->origins->spans, uid);
    if (!span.end) return;
    d->diag.related = arenaAlloc(a->moduleIR->arena, sizeof(DiagLabel));
    *d->diag.related = (DiagLabel){.location={.span = span, .msg = label}};
}

/** @brief Strip a recognized MIR line prefix before displaying the source diagnostic. */
static const char *withoutLine(const char *reason) {
    if (*reason != 'L') return reason;
    const char *end = reason + 1 + strspn(reason + 1, "0123456789");
    return end > reason + 1 && !strncmp(end, ": ", 2) ? end + 2 : reason;
}

/** @brief Select the source-facing suffix of a qualified or generated function name. */
static const char *shortName(const char *name) {
    if (!name) return "call";
    const char *dot = strrchr(name, '.');
    if (dot) name = dot + 1;
    const char *prefix = strrchr(name, '$');
    return prefix && prefix[1] ? prefix + 1 : name;
}

typedef struct {
    const char *name;
    size_t uid;
} Origin;

/** @brief Recover the declaration or producing instruction associated with a site.
 *
 * Address sites describe the first address operation, often at the use
 * itself. Resolve the unique local binding back to its declaration. */
static Origin siteOrigin(MirModule *m, MirBody *fn, const MirSite *site) {
    Origin result = {NULL, site->uid};
    if (site->uid == SIZE_MAX) {
        result.name = site->name;
        return result;
    }
    const char *key = NULL;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < bb->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            if (i->uid == site->uid) {
                if (i->place.kind == MP_GLOBAL) {
                    MirGlobal *g = vecAt(&m->globals, i->place.globalId);
                    return (Origin){shortName(g->name), site->uid};
                }
                if (i->place.kind == MP_LOCAL) key = i->place.key;
            }
            if (i->declaration && i->opcode == MIR_STORE && i->value &&
                i->value->uid == site->uid && i->place.kind == MP_LOCAL)
                key = i->place.key;
        }
    }
    if (!key || strchr(key, '$')) return result;
    result.name = key;
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < bb->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&bb->code, k);
            if (i->place.kind == MP_LOCAL && (i->declaration || i->opcode == MIR_RESERVE) &&
                !strcmp(key, i->place.key)) {
                result.uid = i->uid;
                return result;
            }
        }
    }
    return result;
}

/** @brief Describe a lifetime violation using source bindings and their declaration spans. */
static MirDiagnostic explainBorrow(MirAnalyses *a, MirBody *fn, const MirBorrow *b) {
    MirModule *m = a->moduleIR;
    const MirFacts *facts = mirFacts(a, fn->id);
    Origin src = siteOrigin(m, fn, &facts->sites[b->source]);
    const char *value = src.name ? arenaPrintf(m->arena, "`%s`", src.name) : "the borrowed storage";
    bool element = src.name && !strncmp(src.name, "__extc_element", sizeof "__extc_element" - 1);
    if (element) value = "the current pipeline element";
    const char *reason = b->reason;
    const char *note;
    if (b->kind == BORROW_STATIC || b->kind == BORROW_RETAIN) {
        Origin dst = siteOrigin(m, fn, &facts->sites[b->holder]);
        const char *holder = dst.name ? arenaPrintf(m->arena, "`%s`", dst.name) : "the destination";
        if (b->kind == BORROW_STATIC) {
            reason = arenaPrintf(m->arena, "cannot store %s in static binding %s", value, holder);
            note = "A static binding can still be read after this function returns.";
        } else {
            reason = arenaPrintf(m->arena, "%s does not live long enough for %s", value, holder);
            note = "The destination can still be used after the borrowed storage expires.";
        }
    } else if (element) {
        note = "The current pipeline element expires at the end of this iteration. Keep the owner alive or return an owned value.";
    } else if (b->kind == BORROW_BINDING) {
        note = arenaPrintf(m->arena, "The destination remains accessible after %s leaves scope.", value);
    } else {
        note = arenaPrintf(m->arena, "The returned value refers to %s, which expires when this function returns.", value);
    }
    const char *message = b->argument ?
        arenaPrintf(m->arena, "argument %zu of %s: %s", b->argument, shortName(b->callee), reason) :
        arenaPrintf(m->arena, "%s: %s", shortName(fn->decl->name), reason);
    MirDiagnostic d = issue(fn, b->uid, b->line, "E0301", "lifetime", message);
    d.diag.note = note;
    related(a, &d, src.uid, "borrowed storage originates here");
    return d;
}

/** @brief Explain why a dynamic array needs an element initialization plan. */
static MirDiagnostic arrayInitialization(MirModule *m, MirBody *fn, const MirInst *i, int line) {
    const MirType *view = mirType(m, i->typeId);
    bool cleanup = mirIsView(view) &&
        (mirValueObligations(m, view->element).effective & (MIR_VALUE_DROP | MIR_VALUE_RELEASE));
    MirDiagnostic d = issue(fn, i->uid, line, "E0403", "initialization",
                            "cannot initialize every element of this array");
    d.diag.note = cleanup ?
        "Each element needs cleanup. Use `new option<T>[n]` and store `some(value)` to track occupied slots." :
        "Each element needs a valid initial value. Use a type with a supported default or start with empty `option<T>` slots.";
    return d;
}

/** @brief Translate a failed value transfer into a diagnostic and actionable advice. */
static MirDiagnostic explainTransfer(MirBody *fn, size_t uid, int line, const char *gap) {
    static const struct { const char *gap, *message, *note; } reasons[] = {
        {"exclusive-source", "cannot implicitly copy an exclusive value",
         "Use `move` to consume a whole local owner, or borrow it to keep ownership here. `take` requires a valid replacement."},
        {"implicit-construction", "this value requires an explicit copy or move",
         "Use `move` to consume a whole local owner, or `clone` if the type supports copying."},
        {"parameter-contract", "this parameter is not proven read-only",
         "A resource argument needs a read-only parameter or an explicit ownership transfer."},
        {"consuming-parameter", "this value needs a consuming destination", NULL},
        {"swap-position", "swap needs an assignment between values of the same type", NULL},
        {"explicit-transfer-type", "an explicit transfer must preserve the value's type", NULL},
        {"move-overlap", "cannot move a value into its own location", NULL},
        {"move-position", "move needs a consuming destination", "Use a take parameter, initializer, whole assignment, return, match subject or result/option unwrap."},
        {"coroutine-capture-requires-borrow", "a coroutine cannot implicitly copy this resource into its frame",
         "Borrow it with ref or transfer ownership to a take parameter."},
        {"move-source", "move requires an unborrowed local owner or a fresh value", NULL},
        {"take-capability", "this type does not support `take`",
         "`take` must leave a valid replacement. To consume a whole local, use `move`. For a fresh result or option, use `??` on the producing call."},
        {"missing-copy-protocol", "cannot copy this value because it has no copy operation",
         "Consume a whole local with `move`, or use `??` directly on the producing call for a fresh result or option."},
        {"active-payload-borrow", "cannot modify the owner while its payload is borrowed",
         "Finish using the matched payload before changing its owner."},
        {"active-slot-borrow", "this operation may change a slot whose payload is borrowed",
         "Finish the match before modifying or passing the backing storage."},
        {"pipeline-overlap", "cannot transfer both a tuple and one of its components",
         "Borrow the component or explicitly clone it before transferring the whole tuple."},
        {"borrowed-temporary", "the borrowed value depends on a temporary owner",
         "Bind the owner to a local variable before borrowing from it."},
        {"manual-release", "cannot call a release method directly",
         "The compiler schedules cleanup automatically. To release a local owner early, write `drop name`."},
        {"drop-requires-local-owner", "`drop` requires a local owner with a cleanup obligation",
         "Leave cleanup of borrowed values to their owner."},
        {"release-owner", "cannot identify the owner responsible for cleaning up this assignment",
         "Assign through the owning local or its fields."},
        {"drop-empty", "cannot construct a valid replacement after `drop`", NULL},
        {"transfer-empty", "cannot construct a valid replacement after this transfer", NULL},
        {"take-local-required", "`take` requires a whole local variable for this type", NULL},
        {"take-overlap", "the source and destination of `take` may overlap",
         "Use separate local bindings so the source can be reset independently."},
        {"swap-requires-stable-same-type", "`swap` requires two stable locations of the same type",
         "Use two whole local variables when the type has a custom swap operation."},
        {"custom-swap-alias", "this swap operation requires two local variables",
         "Swapping through fields or indices may refer to overlapping storage."},
        {"member-empty", "an omitted field has no usable default value",
         "Initialize the field explicitly."},
        {"array-element-default", "an array element has no usable default value", NULL},
        {"allocation-requires-empty", "cannot construct a default value for this allocation", NULL},
        {"swap-capability", "this type does not support `swap`", NULL},
        {"resource-cleanup", "this transfer has no valid cleanup for the previous value", NULL},
        {"external-resource-contract", "the external call has no ownership contract for this value", NULL},
        {"transfer-type", "cannot determine the type of the transferred value", NULL},
        {"capture-entry", "cannot resolve the closure receiving this capture", NULL},
        {"capture-effects", "cannot determine how the closure uses this capture", NULL},
    };
    MirDiagnostic d = issue(fn, uid, line, "E0402", "transfer", NULL);
    for (size_t j = 0; j < sizeof reasons / sizeof *reasons; j++) {
        if (!gap || strcmp(gap, reasons[j].gap)) continue;
        d.diag.msg = reasons[j].message;
        d.diag.note = reasons[j].note;
        break;
    }
    return d;
}

/** @brief Locate a rejected stale use and its invalidator when the source is known.
 *
 * When a callee rejects a stale formal, prefer the same rejected argument
 * in its caller if the actual invalidating operation is visible there. */
static MirDiagnostic explainValidity(MirAnalyses *a, MirBody *fn, const MirValidity *v) {
    MirModule *m = a->moduleIR;
    if (v->operand && !v->invalidator) {
        const MirProvenance *p = mirProvenance(a, v->operand->uid);
        for (size_t j = 0; p && !p->opaque && j < m->bodies.len; j++) {
            const MirValidity *caller = mirValidity(a, j);
            const MirInst *call = caller->failure;
            if (!caller->invalidator || !call || call->opcode != MIR_CALL || mirCallee(m, call) != fn->id)
                continue;
            for (size_t k = 0; k < call->inputs.len; k++) {
                if (call->inputs.data[k] != caller->operand || !mirHas(p->sources, k)) continue;
                fn = vecAt(&m->bodies, j);
                v = caller;
                break;
            }
            if (v == caller) break;
        }
    }
    size_t uid = v->failure ? v->failure->uid : SIZE_MAX;
    MirDiagnostic d = issue(fn, uid, mirLine(a->origins, uid), "E0306", "validity", withoutLine(v->blocked));
    if (v->invalidator) {
        related(a, &d, v->invalidator->uid, "this operation may invalidate the borrowed storage");
        d.diag.note = "Use the value before this operation, or borrow again from the current owner afterwards.";
    }
    return d;
}

/** @brief Report the C call behind a missing effect or alias fact when the boundary is known. */
static MirDiagnostic explainForeign(MirAnalyses *a, MirBody *fn, MirInst *i, unsigned gaps) {
    MirModule *m = a->moduleIR;
    const MirCallSite *site = mirCallSite(m, i);
    if (!site || site->abi != MIR_ABI_C || site->output) return (MirDiagnostic){0};
    const MirDecl *d = mirDecl(m, site->declId);
    const MirBoundary *c = d ? d->boundary : NULL;
    int line = mirLine(a->origins, i->uid);
    if ((gaps & MIR_GAP_CALLEE) && site->kind == MIR_CALL_DIRECT && c && !c->specified &&
        !c->exported && (c->body || d->kind == MIR_DECL_EXTERN)) {
        MirDiagnostic err = issue(fn, i->uid, line, "E0308", "foreign",
            arenaPrintf(m->arena, "call to `%s` requires an explicit `effects` clause", shortName(d->name)));
        err.boundary = c;
        err.diag.note = d->parameterTypes.len ?
            "The compiler cannot verify which addresses C retains or whether it accesses shared state or traps." :
            "Even a C function with no arguments can access shared state or trap.";
        err.diag.help = "Check the C implementation and declare its effects on the function signature.";
        return err;
    }
    if (!(gaps & MIR_GAP_ALIAS) || !mirForeign(m, i)) return (MirDiagnostic){0};
    const MirInst *value = i->calleeValue;
    bool field = value && value->opcode == MIR_LOAD && value->place.kind == MP_FIELD;
    const char *name = d ? shortName(d->name) : field ? value->place.key : NULL;
    MirDiagnostic err = issue(fn, i->uid, line, "E0309", "foreign", name ?
        arenaPrintf(m->arena, "call to `%s` may retain a borrowed argument", name) :
        "indirect C call may retain a borrowed argument");
    err.boundary = c;
    bool unsignedCall = site->kind == MIR_CALL_INDIRECT && !site->slot;
    err.diag.note = unsignedCall ?
        "A function pointer without an effects contract may keep any pointer passed to it." :
        "The declared effects allow C to keep an address after this call.";
    err.diag.help = unsignedCall && field ?
        "Check the C implementation before declaring effects on the function pointer field." :
        "Pass storage that remains valid for as long as C can use the address.";
    return err;
}

/** @brief Trace a failed allocation proof to a contributing call.
 * A caller inherits the gap from the callee. Follow only reached calls
 * which actually contributed this gap, including across recursive bodies.
 * The allocation proof and all successful compilations stay unchanged. */
static MirDiagnostic explainStorage(MirAnalyses *a, MirBody *root, const char *why) {
    MirModule *m = a->moduleIR;
    unsigned gaps = mirFacts(a, root->id)->effects.reasons & (MIR_GAP_CALLEE | MIR_GAP_ALIAS);
    MirDiagnostic fallback = issue(root, SIZE_MAX, 0, "E0303", "storage",
        arenaPrintf(m->arena, "%s: cannot plan allocations: %s", root->decl->name, why));
    if (!gaps) return fallback;
    bool *seen = arenaAllocZero(m->arena, m->bodies.len * sizeof *seen);
    MirBodyId *queue = arenaAlloc(m->arena, m->bodies.len * sizeof *queue);
    size_t count = 0;
    queue[count++] = root->id;
    seen[root->id] = true;
    for (size_t j = 0; j < count; j++) {
        MirBody *fn = vecAt(&m->bodies, queue[j]);
        for (size_t k = 0; k < fn->blocks.len; k++) {
            MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t n = 0; n < bb->code.len; n++) {
                MirInst *i = *(MirInst **)vecAt(&bb->code, n);
                if (i->opcode != MIR_CALL) continue;
                const MirProvenance *p = mirProvenance(a, i->uid);
                if (!p || !(p->gaps & gaps)) continue;
                MirBodyId callee = mirCallee(m, i);
                if (callee < m->bodies.len) {
                    if (!seen[callee]) {
                        queue[count++] = callee;
                        seen[callee] = true;
                    }
                    continue;
                }
                MirDiagnostic err = explainForeign(a, fn, i, p->gaps);
                if (err.diag.msg) return err;
            }
        }
    }
    return fallback;
}

/** @brief Report the first blocking semantic or storage failure before target emission.
 *
 * Run after folding, before either check-only success or target-specific emission.
 * Diagnostic dumps deliberately remain available for blocked analyses. */
MirDiagnostic mirValidateProgram(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    MirOrigins *o = a->origins;
    bool mainEntry = false;
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        if (!fn->dependency && !strcmp(fn->decl->name, "main")) mainEntry = true;
        const MirControl *control = mirControl(a, j);
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            if (!control->blocks[k].reached) continue;
            MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t n = 0; n < bb->code.len; ++n) {
                MirInst *i = *(MirInst **)vecAt(&bb->code, n);
                if (i->opcode == MIR_GAP) {
                    if (i->name && !strcmp(i->name, "array-initialization"))
                        return arrayInitialization(m, fn, i, mirLine(o, i->uid));
                    MirDiagnostic d = explainTransfer(fn, i->uid, mirLine(o, i->uid), i->name);
                    if (d.diag.msg) return d;
                    return issue(fn, i->uid, mirLine(o, i->uid), "E0901", "unsupported",
                        arenaPrintf(m->arena, "%s: unsupported MIR operation (L%d: %s)",
                                    fn->decl->name, mirLine(o, i->uid), i->name ? i->name : "unknown"));
                }
            }
        }
    }
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        /* A caller can precede the body that exhausted the analysis budget. */
        const MirFacts *facts = mirFacts(a, j);
        if (facts && facts->limit)
            return issue(fn, SIZE_MAX, 0, "E0307", "analysis",
                arenaPrintf(m->arena, "%s: MIR allocation analysis limit: %s", fn->decl->name, facts->limit));
    }
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirBorrow *b = mirBorrow(a, j);
        if (b && b->reason) return explainBorrow(a, fn, b);
    }
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirType *ret = mirType(m, fn->decl->returnType);
        if (ret && ret->kind == MT_NEVER && !mirControl(a, j)->neverReturns)
            return issue(fn, SIZE_MAX, mirControl(a, j)->normalLine, "E0302", "control",
                arenaPrintf(m->arena, "function %s declared never can return normally", fn->decl->name));
        const char *why = mirStorage(a, j)->blocked;
        if (why) return explainStorage(a, fn, why);
        const MirExecution *execution = mirExecution(a, j);
        if (execution->blocked) {
            size_t uid = execution->failure ? execution->failure->uid : SIZE_MAX;
            MirDiagnostic d = issue(fn, uid, mirLine(o, uid), "E0304", "execution",
                                    withoutLine(execution->blocked));
            if (execution->loanOrigin) {
                d.diag.msg = execution->conflict;
                related(a, &d, execution->loanOrigin->uid, "the task borrows this storage here");
                d.diag.help = "Wait for this task to finish before accessing the borrowed storage.";
            }
            return d;
        }
        const MirActivity *activity = mirActivity(a, j);
        if (activity->blocked) {
            size_t uid = activity->failure ? activity->failure->uid : SIZE_MAX;
            MirDiagnostic d = issue(fn, uid, mirLine(o, uid), "E0305", "activity",
                                    withoutLine(activity->blocked));
            if (activity->moved) {
                related(a, &d, activity->moved->uid, "ownership may have moved here");
                d.diag.note = "Reinitialize the whole variable on every path before using it again.";
            }
            if (activity->borrow) {
                related(a, &d, activity->borrow->uid, "this borrow may still be active at the move");
                d.diag.note = "Pass the owner directly to a synchronous function that does not save or return its address.";
            }
            if (activity->reservation) {
                related(a, &d, activity->reservation->uid,
                        activity->reservation->opcode == MIR_ALLOC ? "allocated here" : "declared here");
                d.diag.note = "Initialize this value on every path reaching the highlighted use.";
            }
            return d;
        }
        const MirValidity *validity = mirValidity(a, j);
        if (validity->blocked) return explainValidity(a, fn, validity);
    }
    for (size_t j = 0; j < m->bodies.len; ++j) {
        const MirTransfer *t = mirTransfers(a, j)->blocked;
        if (!t) continue;
        MirBody *fn = vecAt(&m->bodies, j);
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, t->block);
        MirInst *i = t->source < bb->code.len ? *(MirInst **)vecAt(&bb->code, t->source) : NULL;
        MirDiagnostic d = explainTransfer(fn, i ? i->uid : SIZE_MAX, t->line, t->gap);
        if (!d.diag.msg) d.diag.msg = t->gap;
        return d;
    }
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirDecl *d = fn->decl;
        if (d->boundary && d->boundary->exported) {
            const char *error = mirExportError(a, fn);
            if (error) return issue(fn, SIZE_MAX, 0, "E0902", "backend", error);
        }
        if (!d->command) continue;
        bool duplicate = mainEntry && !strcmp(d->command, "main");
        for (size_t k = 0; k < j; ++k) {
            const MirDecl *other = ((MirBody *)vecAt(&m->bodies, k))->decl;
            if (!other->command) continue;
            if (!strcmp(d->commandModule, other->commandModule))
                return issue(fn, SIZE_MAX, 0, "E0501", "module",
                    arenaPrintf(m->arena, "module %s already has an @module entry", d->commandModule));
            duplicate |= !strcmp(d->command, other->command);
        }
        if (duplicate) return issue(fn, SIZE_MAX, 0, "E0502", "module",
            arenaPrintf(m->arena, "duplicate module entry name %s", d->command));
    }
    return (MirDiagnostic){0};
}

/** @brief Identify a verified arithmetic program with no ownership or storage obligations.
 *
 * This proof is closed over the entire current program, including unreachable
 * bodies. Every call is a synchronous native edge to another checked member.
 * No object, alias, owner, reservation, task, command, or nonreturn contract
 * can enter the graph. Explicit transfers and any potentially trapping operation
 * keep the full checker. No earlier successful verdict is consulted.
 */
static bool scalarProgram(MirAnalyses *a) {
    MirModule *m = a->moduleIR;
    MirOrigins *o = a->origins;
    if (!o || !m->bodies.len || m->globals.len || m->freestanding || m->runnerSlots) return false;
    for (size_t id = 1; id < m->types.len; ++id) {
        const MirType *t = mirType(m, id);
        if (!t || t->kind != MT_BUILTIN || t->nominal || t->scalarParent || t->allowed ||
            mirValueObligations(m, id).effective) return false;
    }
    for (size_t j = 0; j < m->bodies.len; ++j) {
        MirBody *fn = vecAt(&m->bodies, j);
        const MirDecl *d = fn->decl;
        if (d->kind != MIR_DECL_FUNCTION || d->abi != MIR_ABI_NATIVE || d->boundary || d->dispatch ||
            d->output || d->primitive || d->command || d->resourceHook || d->readHook || d->releaseHook ||
            d->conversionHook || d->unchecked || d->closure || d->addressed || d->threadUnsafe ||
            d->invalidatedField || d->validateAccess || d->requiredWrites || d->yieldType ||
            d->resumes || d->checkedHandle || !d->returnType ||
            fn->groups.len || d->parameterTypes.len != fn->params.len) return false;
        /* An upper bound on symbols and sites, sharing the solver's limits.
         * There are no projections, split outputs, joins or fresh sites. */
        size_t symbols = fn->params.len;
        if (symbols > MIR_FLOW_MAX_NAMES || fn->blocks.len > MIR_FLOW_MAX_CELLS) return false;
        for (size_t k = 0; k < fn->params.len; ++k) {
            const MirParam *p = vecAt(&fn->params, k);
            if (p->kind != MIR_PARAM_SCALAR || !p->typeId ||
                (d->incomingBindings && d->incomingBindings[k])) return false;
        }
        for (size_t k = 0; k < fn->blocks.len; ++k) {
            MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, k);
            if (bb->term != MIR_JUMP && bb->term != MIR_BRANCH && !mirFinalReturn(bb)) return false;
            if (bb->code.len > MIR_FLOW_MAX_NAMES - symbols) return false;
            symbols += bb->code.len;
            for (size_t p = 0; p < bb->code.len; ++p) {
                MirInst *i = *(MirInst **)vecAt(&bb->code, p);
                if (i->isRef || i->place.base || i->place.subscript || i->calleeValue) return false;
                if (mirScopeChange(i)) {
                    if (i->data.cancel) return false;
                    continue;
                }
                if (!i->typeId || i->uid >= o->uses.len) return false;
                /* These are precisely ordinary scalar sources accepted by
                 * transfer.c:resolve without a capability or argument contract. */
                const MirUseOrigin *use = vecAt(&o->uses, i->uid);
                if (use->swapPosition || (use->form != MIR_FROM_RESULT && use->form != MIR_FROM_PLACE &&
                    use->form != MIR_FROM_LOCAL && use->form != MIR_FROM_PARAM)) return false;
                switch (i->opcode) {
                case MIR_LOAD: case MIR_STORE:
                    if (i->place.kind != MP_LOCAL || i->data.join ||
                        (use->store != MIR_USE_INTERNAL && use->store != MIR_USE_INIT &&
                         use->store != MIR_USE_UPDATE)) return false;
                    break;
                case MIR_INT: case MIR_FLOAT: case MIR_BOOL: case MIR_UNARY: case MIR_BINARY:
                    break;
                case MIR_CALL: {
                    const MirCallSite *s = mirCallSite(m, i);
                    if (!s || s->kind != MIR_CALL_DIRECT || s->abi != MIR_ABI_NATIVE || s->output ||
                        s->boxedFrame || s->implicitCopy || s->slot || s->group || s->deferScope ||
                        s->partition || mirCallee(m, i) >= m->bodies.len) return false;
                    MirBody *target = vecAt(&m->bodies, mirCallee(m, i));
                    if (target->decl != mirDecl(m, s->declId) || target->params.len != i->inputs.len)
                        return false;
                    break;
                }
                default: return false;
                }
                if (mirLocalTrapReasons(m, NULL, i, 0)) return false;
            }
        }
    }
    return true;
}

/** @brief Check-only after MIR verification and protocol validation. The
 * compiler still builds all requested facts for emission, reports and fresh checks. */
MirDiagnostic mirValidateCheck(MirAnalyses *a) {
    if (!mirHasPrior(a) || !scalarProgram(a)) return mirValidateProgram(a);
    mirRecordScalarCheck(a);
    return (MirDiagnostic){0};
}
