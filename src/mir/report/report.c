#include "mir_report.h"
#include "analysis_internal.h"
#include <inttypes.h>
#include <string.h>

static void names(FILE *out, const MirFacts *f, MirSet set);

/** @brief Print the module's interned type identities and their storage descriptions. */
static void dumpTypes(FILE *out, MirModule *m) {
    static const char *const kinds[] = {"unknown", "void", "builtin", "record", "enum",
        "ref", "array", "function", "dyn", "any", "param", "bytes", "view", "coroutine", "never"};
    for (size_t j = 1; j < m->types.len; j++) {
        const MirType *t = mirType(m, j);
        fprintf(out, "  T%zu = %s", j, kinds[t->kind]);
        if (t->name && t->kind != MT_VOID && t->kind != MT_NEVER && t->kind != MT_ANY) fprintf(out, " %s", t->name);
        if (t->nominal) fprintf(out, " nominal=%s", t->nominal);
        if (t->kind == MT_COROUTINE) fprintf(out, " send=T%zu yield=T%zu", t->argIds[0], t->argIds[1]);
        if (t->kind == MT_REF) fprintf(out, "%s%s T%zu", t->nullable ? " nullable" : "",
                                       t->writable ? " mut" : "", t->element);
        if (t->kind == MT_ARRAY) fprintf(out, " [%lld] T%zu", (long long)t->length, t->element);
        if (mirIsView(t)) fprintf(out, "%s element=T%zu", t->writable ? " mut" : "", t->element);
        const MirEnum *layout = mirEnum(m, j);
        for (size_t k = 0; layout && k < layout->count; k++) {
            const MirVariant *v = &layout->variants[k];
            fprintf(out, " | %s", v->name);
            for (size_t n = 0; n < v->count; n++) fprintf(out, " T%zu", v->payloadTypes[n]);
        }
        const MirRecord *r = mirRecord(m, j);
        if (r) {
            for (size_t k = 0; k < r->count; k++)
                fprintf(out, " %s T%zu", r->fields[k].name, r->fields[k].type);
        }
        if (t->kind == MT_ARRAY && t->argCount) fputs(" index", out);
        if ((r || t->kind == MT_ENUM) && t->argCount) fputs(" args", out);
        for (size_t k = 0; k < t->argCount; k++) fprintf(out, " T%zu", t->argIds[k]);
        if (t->kind == MT_FUNCTION) fprintf(out, " -> T%zu", t->element);
        fputc('\n', out);
    }
}

/** @brief Select the ABI spelling used in declaration and call reports. */
static const char *abiName(MirAbi abi) {
    return abi == MIR_ABI_C ? "c" : abi == MIR_ABI_NATIVE ? "native" : "unknown";
}

/** @brief Render the set of unresolved obligations with the caller's requested separator. */
static void printGaps(FILE *out, unsigned gaps, const char *separator) {
    static const struct { unsigned bit; const char *label; } reasons[] = {
        {MIR_GAP_LIMIT, "limit"}, {MIR_GAP_CALLEE, "opaque-call"},
        {MIR_GAP_ARITY, "call-arity"}, {MIR_GAP_PARAMETER, "aggregate-parameter"},
        {MIR_GAP_BINDING, "unresolved-binding"}, {MIR_GAP_HEAP, "incoming-or-collapsed-field"},
        {MIR_GAP_OPERATION, "unsupported-operation"}, {MIR_GAP_PLACEMENT, "unresolved-region"},
        {MIR_GAP_SOURCE, "unresolved-source"}, {MIR_GAP_ALIAS, "parameter-alias"},
        {MIR_GAP_NO_PROOF, "no-proof"}, {MIR_GAP_QUERY, "invalid-query"}
    };
    if (!gaps) fputs("none", out);
    for (size_t j = 0; j < sizeof reasons / sizeof *reasons; j++) {
        if (!(gaps & reasons[j].bit)) continue;
        fputs(reasons[j].label, out);
        gaps &= ~reasons[j].bit;
        if (gaps) fputs(separator, out);
    }
}

/** @brief Keep per-use delivery decisions distinct from the MIR instruction stream. */
static void dumpTransfers(FILE *out, const MirTransfers *uses) {
    static const char *const modes[] = {
        "result", "copy", "borrow", "return-local", "read", "construct", "external", "unresolved",
        "take", "swap", "clone", "forward"
    };
    static const char *const forms[] = {"result", "place", "local", "parameter", "take", "swap", "clone", "input", "return", "move"};
    static const char *const old[] = {"none", "trivial", "drop", "exchange"};
    for (size_t j = 0; j < uses->count; j++) {
        const MirTransfer *t = &uses->items[j];
        fprintf(out, "  transfer L%d bb%zu.", t->line, t->block);
        if (t->instruction == SIZE_MAX) fputs("ret", out);
        else fprintf(out, "%%%zu", t->instruction);
        fprintf(out, " %s[%zu] source=%%%zu/%s T%zu->T%zu mode=%s old=%s",
                mirUseName(t->kind), t->operand, t->source, forms[t->form], t->from, t->to,
                modes[t->mode], old[t->old]);
        if (t->gap) fprintf(out, " blocked=%s", t->gap);
        fputc('\n', out);
    }
}

/** @brief Report each proof dimension separately. An unknown call has no
 * implicit negative permissions even if its signature is already available. */
static void dumpBound(FILE *out, MirAnalyses *a, MirInst *i) {
    const MirCallContract *c = mirCallContract(a, i);
    static const char *const kinds[] = {"missing", "native", "foreign", "primitive",
                                        "output", "pointer", "virtual"};
    fprintf(out, "  bound C%zu dispatch=%s result=T%zu", i->callId, kinds[c->target], c->result);
    if (c->declaration) fprintf(out, " instance=D%zu", c->declaration->id);
    const MirBoundary *b = c->declaration ? c->declaration->boundary : mirForeign(a->moduleIR, i);
    if (b && b->library) fprintf(out, " provider=%s", b->library);
    if (b && b->specified)
        fprintf(out, " signed addr=%" PRIu64 " contents=%" PRIu64 " fresh-result=%d thread=%u",
                b->addresses, b->contents, b->freshResult, b->thread);
    else if (b) fputs(" unsigned-effects", out);
    if (b && b->ends) fputs(" ends=arg0", out);
    if (b && b->ownedResult) fputs(" owned-result", out);
    if (b && b->noTrap) fputs(" no-trap", out);
    if (c->body && c->body->effects.activates) fputs(" activates", out);
    fprintf(out, " allocation=%s external=%u gaps=", c->operations & MIR_CAP_ALLOC ?
            (c->escapesAllocation ? "escaping" : "local") : c->gaps ? "unknown" : "none", c->external);
    printGaps(out, c->gaps, ",");
    for (size_t k = 0; k < c->count; k++) {
        const MirCallArgument *arg = &c->args[k];
        unsigned effects = arg->passing.observed;
        fprintf(out, " arg%zu=T%zu->T%zu[", k, arg->actual, arg->formal);
        if (effects & MIR_ACCESS_READ) fputc('r', out);
        if (effects & MIR_ACCESS_WRITE) fputc('w', out);
        if (effects & MIR_ACCESS_RETAIN) fputc('h', out);
        if (effects & MIR_ACCESS_CONSUME) fputc('c', out);
        if (arg->returned) fputs(" return", out);
        if (arg->invalidated) fputs(arg->checked ? " checked-end" : " end", out);
        for (MirSet h = arg->retainedBy; h; h = h->rest) fprintf(out, " by=%zu", h->id);
        for (MirSet h = arg->storedIn; h; h = h->rest) fprintf(out, " store=%zu", h->id);
        for (MirSet h = arg->contentsIn; h; h = h->rest) fprintf(out, " contents=%zu", h->id);
        if (arg->passing.reasons) fputc('?', out);
        fputc(']', out);
    }
    fputc('\n', out);
}

/** @brief Show the explicit arena operands resolved for one allocation or call. */
static void printArenaArgs(FILE *out, MirArenaOperands row) {
    for (size_t n = 0; n < row.count; n++) {
        if (n) fputc(',', out);
        if (row.args[n].ownerSlot) fprintf(out, "arg%zu", row.args[n].ownerSlot - 1);
        else fprintf(out, "S%zu", row.args[n].scope);
    }
}

/** @brief Report resolved storage plans for native bodies and the reasons any plans are
 * blocked.
 *
 * Report only resolved native operands. A provisional call home can
 * disappear entirely when the callee needs no allocation authority.
 */
void mirPrintMemory(FILE *out, MirAnalyses *a) {
    fputs("extC MIR memory report (S0=caller, argN=parameter owner)\n", out);
    for (size_t j = 0; j < a->moduleIR->bodies.len; j++) {
        MirBody *fn = vecAt(&a->moduleIR->bodies, j);
        const MirStorage *storage = mirStorage(a, j);
        const char *file = *(const char **)vecAt(&a->origins->files, j);
        if (storage->blocked) {
            fprintf(out, "%s %s blocked: %s\n", file, fn->decl->name, storage->blocked);
            continue;
        }
        for (size_t k = 0; k < fn->blocks.len; k++) {
            MirBlock *block = *(MirBlock **)vecAt(&fn->blocks, k);
            for (size_t n = 0; n < block->code.len; n++) {
                MirInst *i = *(MirInst **)vecAt(&block->code, n);
                if (i->opcode != MIR_ALLOC && i->opcode != MIR_CALL) continue;
                MirArenaOperands row = storage->operands[i->uid];
                if (!row.count) continue;
                fprintf(out, "%s:%d %s %s lexical=S%zu arenas=", file,
                        mirLine(a->origins, i->uid), fn->decl->name,
                        i->opcode == MIR_ALLOC ? "alloc" : "call", block->scope);
                printArenaArgs(out, row);
                fputc('\n', out);
            }
        }
    }
}

/** @brief Print the body's blocks and instructions with their analysis facts and resolved
 * storage choices. */
static void dump(FILE *out, MirBody *fn, MirAnalyses *a, const MirFacts *f) {
    MirOrigins *origins = a->origins;
    static const char *const opNames[] = {
        [MIR_SCALAR] = "scalar",
        [MIR_NULL] = "null",
        [MIR_ALLOC] = "alloc",
        [MIR_LOAD] = "load",
        [MIR_AGGREGATE] = "aggregate",
        [MIR_STORE] = "store",
        [MIR_CALL] = "call",
        [MIR_ENV] = "env",
        [MIR_ADDR] = "addr",
        [MIR_INT] = "int",
        [MIR_FLOAT] = "float",
        [MIR_BOOL] = "bool",
        [MIR_STRING] = "string",
        [MIR_BINARY] = "binary",
        [MIR_UNARY] = "unary",
        [MIR_CAST] = "cast",
        [MIR_SCOPE_EVENT] = "arena.exit",
        [MIR_VIEW] = "view",
        [MIR_VARIANT] = "variant",
        [MIR_IS_VARIANT] = "is_variant",
        [MIR_PAYLOAD] = "payload",
        [MIR_ACTIVE] = "active",
        [MIR_END] = "end",
        [MIR_RESERVE] = "reserve",
        [MIR_GAP] = "unknown",
    };
    fprintf(out, "\nfn %s file=%s\n", fn->decl->name, *(const char **)vecAt(&origins->files, fn->id));
    if (fn->decl->command) fprintf(out, "  command %s\n", fn->decl->command);
    fprintf(out, "  body B%zu decl=D%zu abi=%s caller=S0 root=S%zu\n",
            fn->id, fn->decl->id, abiName(fn->decl->abi), fn->root);
    const MirInlineAdvice *advice = mirInlineAdvice(a, fn->id);
    fprintf(out, "  inline policy=%s cost=%zu sites=%zu loop-sites=%zu loop=%d recursive=%d advice=%s\n",
            fn->decl->inlinePolicy == MIR_INLINE_ALWAYS ? "always" :
            fn->decl->inlinePolicy == MIR_INLINE_NEVER ? "never" : "default",
            advice->cost, advice->sites, advice->loopSites, advice->hasLoop, advice->recursive,
            advice->preferInline ? "inline" : advice->keepSeparate ? "separate" : "default");
    const MirInstance *inst = mirInstance(a->moduleIR, fn->decl->id);
    if (inst->receiver || inst->arguments.len) {
        fprintf(out, "  instance D%zu family=D%zu", fn->decl->id, inst->family);
        if (inst->receiver) fprintf(out, " receiver=T%zu", inst->receiver);
        const MirTypeId *args = (const MirTypeId *)inst->arguments.data;
        for (size_t j = 0; j < inst->arguments.len; j++) {
            if (inst->values && inst->values[j].bytes)
                fprintf(out, " bytes%zu=T%zu[%lld]", j, args[j], (long long)inst->values[j].number);
            else if (inst->values && inst->values[j].present)
                fprintf(out, " value%zu=T%zu(%lld)", j, args[j], (long long)inst->values[j].number);
            else fprintf(out, " type%zu=T%zu", j, args[j]);
        }
        fputc('\n', out);
    }
    if (fn->dependency) fputs("  origin=dependency\n", out);
    for (size_t n = 0; n < fn->params.len; n++) {
        const MirParamContract *c = mirParamContract(a, fn->id, n);
        static const char *const modes[] = {"value", "read", "ref", "mut", "unsupported", "take"};
        fprintf(out, "  contract param[%zu] mode=%s reads=%d writes=%d retains=%d consumes=%d read-proven=%d reasons=",
                n, modes[c->mode], !!(c->observed & MIR_ACCESS_READ), !!(c->observed & MIR_ACCESS_WRITE),
                !!(c->observed & MIR_ACCESS_RETAIN), !!(c->observed & MIR_ACCESS_CONSUME), c->readProven);
        printGaps(out, c->reasons, ",");
        fputc('\n', out);
    }
    dumpTransfers(out, mirTransfers(a, fn->id));
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *block = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < block->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&block->code, k);
            if (i->opcode == MIR_CALL) dumpBound(out, a, i);
        }
    }
    const MirDispatch *dynamic = fn->decl->dispatch;
    if (dynamic) {
        for (size_t n = 1; n < dynamic->count; n++) {
            fprintf(out, "  dispatch T%zu tag=%zu", dynamic->receiver, n);
            if (dynamic->targets[n] == SIZE_MAX) fputs(" trap\n", out);
            else fprintf(out, " target=D%zu\n", dynamic->targets[n]);
        }
    }
    const MirAbiLayout *layout = mirAbiLayout(a, fn->decl->id);
    if (layout->blocked) fprintf(out, "  layout blocked=%s\n", layout->blocked);
    else fprintf(out, "  layout home=%s first-param=%zu count=%zu\n",
                 layout->home == SIZE_MAX ? "none" : "0", layout->firstParam, layout->paramCount);
    for (MirSet slot = layout->ownerHomes; slot; slot = slot->rest)
        fprintf(out, "  layout owner=arg%zu\n", slot->id);
    for (MirSet slot = layout->reuse; slot; slot = slot->rest)
        fprintf(out, "  layout reuse=I%zu\n", slot->id);
    if (layout->indirectRead)
        for (size_t j = 0; j < layout->paramCount; j++)
            if (layout->indirectRead[j])
                fprintf(out, "  layout param[%zu] slot=%zu indirect-read\n", j, layout->firstParam + j);
    fputs("  signature (", out);
    for (size_t j = 0; j < fn->params.len; j++) {
        MirParam *p = vecAt(&fn->params, j);
        fprintf(out, "%s%s T%zu", j ? ", " : "", p->name, p->typeId);
    }
    fprintf(out, ") -> T%zu\n", fn->decl->returnType);
    if (fn->decl->closure) {
        const MirParam *p = vecAt(&fn->params, 0);
        const MirType *env = mirType(a->moduleIR, p->typeId);
        const MirRecord *r = mirRecord(a->moduleIR, env->element);
        for (size_t j = 0; j < r->count; j++)
            fprintf(out, "  capture-field %s.%s T%zu\n", p->binding, r->fields[j].name, r->fields[j].type);
    }
    for (size_t j = 1; j < fn->parents.len; j++)
        fprintf(out, "  scope S%zu parent=S%zu\n", j, *(size_t *)vecAt(&fn->parents, j));
    for (size_t j = 0; j < fn->blocks.len; j++) {
        MirBlock *p = *(MirBlock **)vecAt(&fn->blocks, j);
        fprintf(out, "  bb%zu scope=S%zu\n", j, p->scope);
        for (size_t k = 0; k < p->code.len; k++) {
            MirInst *i = *(MirInst **)vecAt(&p->code, k);
            const char *op = mirScopeEnter(i) ? "arena.enter" : mirScopeDrain(i) ? "arena.quiesce" : opNames[i->opcode];
            if (i->place.kind == MP_LOCAL && i->opcode == MIR_LOAD) op = "read";
            if (i->place.kind == MP_LOCAL && i->opcode == MIR_STORE) op = "bind";
            fprintf(out, "    L%d %%%zu = %s%s", mirLine(origins, i->uid), k, op, i->isRef ? "_ref" : "");
            switch (i->opcode) {
            case MIR_INT: {
                const MirType *t = mirType(a->moduleIR, i->typeId);
                if (!strcmp(t->name, "u64")) fprintf(out, " %llu", (unsigned long long)i->data.integer);
                else fprintf(out, " %lld", (long long)i->data.integer);
                break;
            }
            case MIR_FLOAT: fprintf(out, " %.17g", i->data.real); break;
            case MIR_BOOL: fputs(i->data.boolean ? " true" : " false", out); break;
            case MIR_STRING: fprintf(out, " \"%s\"", i->data.string); break;
            case MIR_ENV: fprintf(out, " entry=D%zu", i->data.function - 1); break;
            case MIR_BINARY: if (i->data.uncheckedBinary) fputs(" unchecked", out); break;
            case MIR_ALLOC: if (i->data.reuse) fputs(" overwrite", out); break;
            case MIR_CAST: if (i->data.checkedCast) fputs(" checked", out); break;
            case MIR_SCOPE_EVENT: {
                size_t scope = i->data.arenaId;
                fprintf(out, " S%zu", scope);
                if (mirGroup(fn, scope) && mirScopeEnter(i))
                    fputs(mirGroup(fn, scope) == MIR_GROUP_DOMAIN ? " domain" : " nursery", out);
                if (mirGroup(fn, scope) && mirScopeDrain(i))
                    fputs(i->data.cancel ? " cancel" : " join", out);
                break;
            }
            default: break;
            }
            const MirPlace *loc = &i->place;
            switch (loc->kind) {
            case MP_GLOBAL: fprintf(out, " G%zu", loc->globalId); break;
            case MP_LOCAL: fprintf(out, " %s", loc->key); break;
            case MP_FIELD: fprintf(out, " %%%zu.%s", loc->base->id, loc->key); break;
            case MP_DEREF: fprintf(out, " *%%%zu", loc->base->id); break;
            case MP_INDEX: fprintf(out, " %%%zu[%%%zu]", loc->base->id, loc->subscript->id); break;
            case MP_NONE: if (i->name) fprintf(out, " %s", i->name); break;
            }
            if (i->opcode == MIR_PAYLOAD) fprintf(out, "[%zu]", i->data.payloadIndex);
            if (i->value) fprintf(out, " %%%zu", i->value->id);
            for (size_t arg = 0; arg < i->inputs.len; arg++)
                fprintf(out, " %%%zu", (i->inputs.data[arg])->id);
            /* MIR v1 separates the unannotated instruction from its solved arena operand. */
            if (i->opcode == MIR_ALLOC || i->opcode == MIR_CALL) fputs(" arena=unrecorded", out);
            const MirProvenance *v = mirProvenance(a, i->uid);
            if (v && (v->sources || (i->isRef && i->opcode != MIR_STORE) || i->opcode == MIR_NULL)) {
                fputs(" sources=", out);
                names(out, f, v->sources);
                if (v->exact) fputs(" exact", out);
                else if (v->opaque) fputs(" partial", out);
                else fputs(" may", out);
            }
            if (i->opcode == MIR_CALL) {
                const MirCallSite *site = mirCallSite(a->moduleIR, i);
                const MirDecl *decl = mirDecl(a->moduleIR, site->declId);
                static const char *const modes[] = {"unknown", "direct", "indirect", "virtual", "intrinsic"};
                const char *kind = mirProviderCall(i) ? "protocol" : site->output ? "contract" :
                    mirMemoryOp(a->moduleIR, i) ? "operation" : mirForeign(a->moduleIR, i) ? "foreign" :
                    !decl ? "unresolved" :
                    decl->bodyId != SIZE_MAX ? "local" : decl->kind == MIR_DECL_EXTERN ? "extern" :
                    decl->kind == MIR_DECL_BUILTIN ? "builtin" : "outside";
                fprintf(out, " target=%s site=C%zu mode=%s abi=%s", kind, i->callId,
                        modes[site->kind], abiName(site->abi));
                if (decl) fprintf(out, " decl=D%zu", decl->id);
                if (site->output) {
                    static const char *const names[] = {"none", "print", "bytes", "flush",
                                                        "flush-all", "trap-prefix", "diagnostic"};
                    fprintf(out, " io=%s ordered no-retain no-arena", names[site->output]);
                }
                if (site->boxedFrame) fprintf(out, " frame=T%zu yield=T%zu", decl->returnType, decl->yieldType);
                if (site->implicitCopy) fputs(" protocol=copy", out);
                if (decl && decl->conversionHook) fputs(" protocol=from", out);
                if (site->group) fprintf(out, " schedule=S%zu", site->group);
                if (decl && decl->releaseHook) {
                    if (site->deferScope) fprintf(out, " release=defer(S%zu)", site->deferScope);
                    else fputs(" release=now", out);
                }
                if (i->calleeValue) fprintf(out, " callee=%%%zu", i->calleeValue->id);
                if (site->partition) fprintf(out, " worker=D%zu partition=%s", site->declId,
                                             site->partition == MIR_ROWS ? "rows" : "split");
                if (decl && decl->primitive) {
                    const MirInstance *inst = mirInstance(a->moduleIR, decl->id);
                    fprintf(out, " operation=%s family=D%zu", primitiveName(decl->primitive), inst->family);
                    if (inst->arguments.len) fprintf(out, " element=T%zu", *(const MirTypeId *)inst->arguments.data);
                }
                const MirCallRegions *map = mirCallRegions(a, i->callId);
                if (map) {
                    fprintf(out, " map=B%zu.S0->", map->targetBody);
                    if (map->home == SIZE_MAX) fputs("?", out);
                    else fprintf(out, "B%zu.S%zu", map->caller, map->home);
                    for (size_t t = 0; t < map->argumentCount; t++) {
                        if (!map->arguments[t]) continue;
                        fprintf(out, " arg%zu=", t);
                        names(out, f, map->arguments[t]);
                    }
                    const MirFacts *target = mirFacts(a, map->targetBody);
                    if (decl && decl->closure)
                        for (MirSet path = target->projectionSites; path; path = path->rest) {
                            if (path->id >= map->sourceCount || !map->arguments[path->id]) continue;
                            fprintf(out, " projection(%s)=", target->sites[path->id].name);
                            names(out, f, map->arguments[path->id]);
                        }
                    for (MirSet paths = target->repeatedReads; paths; paths = paths->rest) {
                        size_t id = paths->id;
                        fprintf(out, " chain(%s)=", target->sites[id].name);
                        names(out, f, map->arguments[id]);
                    }
                    if (map->result) {
                        fputs(" result=", out);
                        names(out, f, map->result);
                    }
                }
                if (site->signature) fprintf(out, " signature=T%zu", site->signature);
            }
            if (v && v->gaps) {
                fputs(" effect-gaps=", out);
                printGaps(out, v->gaps, ",");
            }
            if (i->typeId) fprintf(out, " : T%zu", i->typeId);
            if (i->opcode == MIR_ALLOC || i->opcode == MIR_CALL) {
                size_t scope = SIZE_MAX;
                if (i->opcode == MIR_CALL) {
                    const MirCallRegions *map = mirCallRegions(a, i->callId);
                    if (map) scope = map->home;
                }
                const MirStorage *storage = mirStorage(a, fn->id);
                MirArenaOperands row = storage->operands[i->uid];
                if (!storage->blocked && row.count == 1 && !row.args[0].ownerSlot)
                    scope = row.args[0].scope;
                else if (!storage->blocked && row.count) {
                    fputs(" native-arenas=", out);
                    printArenaArgs(out, row);
                    scope = SIZE_MAX;
                }
                if (scope != SIZE_MAX) fprintf(out, " arena-operand=S%zu", scope);
                if (i->opcode == MIR_ALLOC) {
                    const MirReclamation *gc = mirReclamation(a);
                    static const char *const routes[] = {
                        "missing", "scope", "reuse", "weak", "cleanup", "sync", "trace", "anchored"
                    };
                    if (gc->routes && !gc->planError)
                        fprintf(out, " gc-route=%s", routes[gc->routes[i->uid]]);
                }
            }
            fputc('\n', out);
        }
        fprintf(out, "    L%d %s", p->line, p->term == MIR_BRANCH ? "branch" :
                p->term == MIR_JUMP ? "goto" : p->term == MIR_TRAP ? "trap" :
                mirResumableReturn(p) ? "suspend" : p->term == MIR_DIVERGE ? "diverge" : "return");
        if (p->value) fprintf(out, " %%%zu", p->value->id);
        if (p->yes) fprintf(out, " bb%zu", p->yes->id);
        if (p->no) fprintf(out, " bb%zu", p->no->id);
        fputc('\n', out);
    }
}

/** @brief Translate an analysis set into the corresponding resolved binding names. */
static void names(FILE *out, const MirFacts *f, MirSet set) {
    fputc('{', out);
    while (set) {
        size_t j = set->id;
        fputs(j == MIR_FRESH_SITE ? "fresh" : f->sites[j].name, out);
        set = set->rest;
        if (set) fputc(',', out);
    }
    fputc('}', out);
}

/** @brief Print one region's identity and lifetime information. */
static void region(FILE *out, const MirRegions *r, size_t j) {
    const MirFacts *f = r->facts;
    if (mirHas(f->params, j) || mirHas(f->projectionSites, j)) fprintf(out, "arg(%s)", f->sites[j].name);
    else if (f->sites[j].producer == MIR_ENV || f->sites[j].producer == MIR_AGGREGATE) fputs("value", out);
    else if (f->sites[j].producer == MIR_ADDR) fprintf(out, "slot(%s)", f->sites[j].name);
    else fputs("unresolved", out);
}

/** @brief Show the solution of a region constraint or its unresolved state. */
static void selectedRegion(FILE *out, const MirConstraints *c, size_t id) {
    const MirRequirement *q = &c->sites[id];
    if (!q->fresh) region(out, c->regions, id);
    else if (!q->inferred) fputs("unresolved", out);
    else {
        MirArenaArg target = mirArenaTarget(q);
        if (target.ownerSlot) fprintf(out, "owner(%zu)", target.ownerSlot - 1);
        else fprintf(out, "S%zu", target.scope);
    }
}

/** @brief Describe value flow and its relation to the computed lifetime constraints. */
static void printFlow(FILE *out, MirBody *fn, const MirFacts *f, const MirConstraints *c) {
    const MirRegions *r = c ? c->regions : NULL;
    if (f->limit) {
        fprintf(out, "  effects unknown limit=%s\n", f->limit);
        return;
    }
    const MirEffects *e = &f->effects;
    for (MirSet s = f->repeatedReads; s; s = s->rest)
        fprintf(out, "  repeated-read %s\n", f->sites[s->id].name);
    for (MirSet s = e->unknown ? 0 : f->resultProjections; s; s = s->rest)
        fprintf(out, "  result-projection %s\n", f->sites[s->id].name);
    if (e->external)
        fprintf(out, "  external ordered%s%s%s%s%s\n",
                e->external & MIR_EXT_STDOUT ? " stdout" : "",
                e->external & MIR_EXT_STDERR ? " stderr" : "",
                e->external & MIR_EXT_FLUSH_ALL ? " flush-all" : e->external & MIR_EXT_FLUSH ? " flush" : "",
                e->external & MIR_EXT_FOREIGN ? " foreign" : "",
                e->external & MIR_EXT_SHARED ? " shared" : "");
    fprintf(out, "  effects may alloc=%d read=", e->allocates);
    names(out, f, e->reads);
    fputs(" write=", out);
    names(out, f, e->writes);
    fputs(" result=", out);
    names(out, f, e->result);
    fputs(" result-reaches=", out);
    names(out, f, e->retained);
    fprintf(out, " opaque=%d\n", e->unknown);
    for (size_t k = 0; k < fn->params.len; k++) {
        if (!e->stores[k]) continue;
        fprintf(out, "    arg %s may-hold=", f->sites[k].name);
        names(out, f, e->stores[k]);
        fputc('\n', out);
    }
    for (size_t k = 1; k < f->width; k++) {
        const MirFieldEffect *u = &f->updates[k];
        for (MirSet s = u->owners; s; s = s->rest) {
            size_t id = s->id;
            fprintf(out, "    field-exit %s.%s %s=", id == MIR_FRESH_SITE ? "fresh" : f->sites[id].name,
                    f->fieldNames[k], mirHas(u->replaced, id) ? "replace" : "merge");
            names(out, f, u->values ? u->values[mirRow(id, f->siteCount)] : 0);
            fputc('\n', out);
        }
    }
    for (size_t j = 0; j < f->captureCount; j++) {
        const MirCapture *c = &f->captureEntries[j];
        static const char *const modes[] = {"copy", "ref", "mut-ref", "take", "clone"};
        fprintf(out, "    capture %s.%s %s%s %s sources=", f->sites[c->envSite].name,
                c->fieldName, c->mutableSnapshot ? "mut-" : "", modes[c->mode], c->binding ? c->binding : "?");
        names(out, f, c->sources);
        fputc('\n', out);
    }
    fprintf(out, "  regions (may%s; S0=home, S1=activation)\n", e->unknown ? ", partial" : "");
    for (size_t j = 0; j < f->siteCount; j++) {
        const MirSite *site = &f->sites[j];
        const MirRegion *need = &r->sites[j];
        if (need->useScope == SIZE_MAX && !need->viaResult && !need->viaParams) continue;
        fprintf(out, "    %s", site->name);
        if (site->originScope != SIZE_MAX) fprintf(out, " origin=S%zu", site->originScope);
        fputs(" plan=", out);
        region(out, r, j);
        if (need->useScope != SIZE_MAX) fprintf(out, " uses=S%zu", need->useScope);
        fprintf(out, " via-result=%d via-params=", need->viaResult);
        names(out, f, need->viaParams);
        fputc('\n', out);
    }
    fputs("  arena graph (may, per return)\n", out);
    for (size_t s = 1; s < fn->parents.len; s++)
        fprintf(out, "    S%zu outlives S%zu\n", *(size_t *)vecAt(&fn->parents, s), s);
    for (size_t n = 0; n < f->exitCount; n++) {
        const MirExit *x = &f->exits[n];
        size_t j = x->blockId;
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        MirSet result = x->result, live = x->live;
        fprintf(out, "    bb%zu L%d result-sites=", j, b->line);
        names(out, f, result);
        fputs(" via-result=", out);
        names(out, f, r->exits[n].viaResult);
        fputc('\n', out);
        size_t e = 0;
        for (MirSet s = live; s; s = s->rest) {
            size_t from = (size_t)s->id;
            fprintf(out, "      %s in ", f->sites[from].name);
            selectedRegion(out, c, from);
            if (c->sites[from].inferred && c->sites[from].selected > 0) fputs(" review-local", out);
            fputc('\n', out);
            while (e < x->edgeCount && x->edges[e].site == from) {
                const MirExitEdge *edge = &x->edges[e++];
                for (MirSet t = edge->targets; t; t = t->rest) {
                    size_t to = (size_t)t->id;
                    fputs("      ", out);
                    selectedRegion(out, c, from);
                    fprintf(out, " --%s--> ", f->fieldNames[edge->field]);
                    selectedRegion(out, c, to);
                    fprintf(out, " (%s -> %s)\n", f->sites[from].name, f->sites[to].name);
                }
            }
        }
    }
}

/** @brief Display the resolved access paths that distinguish projected places. */
static void printPaths(FILE *out, const MirPaths *paths) {
    fputs("  retention (observed writes only; absence is not a proof)\n", out);
    for (size_t j = 0; j < paths->count; j++) {
        const MirEvent *e = &paths->events[j];
        switch (e->kind) {
        case PATH_EDGE:
            fprintf(out, "      retains %s (store L%d)\n", e->detail, e->line);
            break;
        case PATH_TRUNCATED:
            fprintf(out, "    detail truncated bb%zu reason=%s\n", e->blockId, e->detail);
            break;
        case PATH_UNKNOWN:
            fprintf(out, "    %s bb%zu L%d reason=%s\n",
                    !strcmp(e->detail, "branching-call") ? "detail truncated" : "unknown",
                    e->blockId, e->line, e->detail);
            break;
        case PATH_EXIT: fprintf(out, "    exit bb%zu L%d\n", e->blockId, e->line); break;
        case PATH_RETURN: fprintf(out, "      returns %s\n", e->detail); break;
        case PATH_LIMIT: fputs("    unknown reason=analysis-limit\n", out); break;
        }
    }
}

/** @brief Convert the evidence classification into a stable label for the report. */
static const char *confidence(MirEvidence e) {
    switch (e.confidence) {
    case MIR_PROVEN_PRESENT: return "proven-present";
    case MIR_PROVEN_ABSENT: return "proven-absent";
    case MIR_POSSIBLE: return "may";
    case MIR_INDETERMINATE: return "undetermined";
    }
    return "undetermined";
}

/** @brief Pair inferred capabilities with the facts supporting each conclusion. */
static void printEvidence(FILE *out, const MirFacts *f, const MirCapabilities *caps) {
    MirEvidence read = mirEffectEvidence(f, MIR_CAP_READ);
    MirEvidence write = mirEffectEvidence(f, MIR_CAP_WRITE);
    MirEvidence alloc = mirEffectEvidence(f, MIR_CAP_ALLOC);
    MirEvidence retain = mirEffectEvidence(f, MIR_CAP_RETAIN);
    fprintf(out, "  MIR evidence read=%s write=%s alloc=%s retain=%s\n",
            confidence(read), confidence(write), confidence(alloc), confidence(retain));
    unsigned gaps = caps->reasons | read.reasons | write.reasons | alloc.reasons | retain.reasons;
    if (!gaps) return;
    fputs("    gaps ", out);
    printGaps(out, gaps, " ");
    fputc('\n', out);
}

/** @brief Render the individual capability flags in a compact set. */
static void printMask(FILE *out, unsigned bits) {
    if (bits & MIR_CAP_READ) fputs(" read", out);
    if (bits & MIR_CAP_WRITE) fputs(" write", out);
    if (bits & MIR_CAP_ALLOC) fputs(" alloc", out);
    if (bits & MIR_CAP_RETAIN) fputs(" retain", out);
    fputc('\n', out);
}

/** @brief Print the per-function capabilities and their parameter dependencies. */
static void printCapabilities(FILE *out, MirBody *fn, const MirCapabilities *c) {
    fprintf(out, "  capabilities (may%s)\n", c->partial ? ", partial" : "");
    for (size_t j = 0; j < c->scopeCount; j++) {
        if (!c->scopes[j]) continue;
        fprintf(out, "    needs S%zu", j);
        printMask(out, c->scopes[j]);
    }
    for (size_t j = 0; j < c->paramCount; j++) {
        if (!c->params[j]) continue;
        MirParam *p = vecAt(&fn->params, j);
        fprintf(out, "    needs arg(%s)", p->name);
        printMask(out, c->params[j]);
    }
    if (c->unresolved) {
        fputs("    needs unresolved", out);
        printMask(out, c->unresolved);
    }
}

/** @brief Render the region constraints together with their solutions. */
static void printConstraints(FILE *out, MirAnalyses *a, const MirConstraints *c) {
    if (!c) return;
    const MirFacts *f = c->regions->facts;
    if (c->gaps) {
        fputs("  placement evidence body=", out);
        printGaps(out, c->gaps, ",");
        fputs(" global=", out);
        printGaps(out, c->globalGaps, ",");
        fputc('\n', out);
    }
    for (size_t j = 0; j < f->siteCount; j++) {
        const MirRequirement *s = &c->sites[j];
        bool reached = s->fresh && mirProvenance(a, f->sites[j].uid);
        if (!reached && !s->holders && !s->roots) continue;
        fprintf(out, "    constraint %s candidate=", f->sites[j].name);
        switch (s->candidate.kind) {
        case MIR_DOMAIN_LOCAL: fprintf(out, "S%zu", s->candidate.index); break;
        case MIR_DOMAIN_CALLER: fputs("S0", out); break;
        case MIR_DOMAIN_PARAM: fprintf(out, "param(%s)", f->sites[s->candidate.index].name); break;
        case MIR_DOMAIN_MULTIPLE: fputs("multiple", out); break;
        case MIR_DOMAIN_UNKNOWN: fputs("?", out); break;
        }
        if (s->binding != SIZE_MAX) fprintf(out, " binding=S%zu", s->binding);
        fputs(" holders=", out);
        names(out, f, s->holders);
        fputs(" roots=", out);
        names(out, f, s->roots);
        fprintf(out, " result=%d", s->result);
        if (reached) {
            fputs(" plan=", out);
            region(out, c->regions, j);
            if (c->gaps) {
                fputs(" site-gaps=", out);
                printGaps(out, s->gaps, ",");
            }
            if (s->homeReason)
                fprintf(out, " selected=S%zu home-proof=%s", s->selected, s->homeReason);
            /* Keep the v1 report vocabulary local to the renderer. */
            const char *label = s->gaps || s->candidate.kind == MIR_DOMAIN_UNKNOWN ? "partial" :
                                s->roots ? "symbolic" : "missing";
            fprintf(out, " comparison=%s source=%s", label, s->inferred ? "mir" : "unresolved");
        }
        fputc('\n', out);
    }
}

/** @brief Report type decisions separately from function effect capabilities. */
static void dumpValueCapabilities(FILE *out, MirAnalyses *a) {
    static const char *const source[] = {"unresolved", "unavailable", "trivial", "derived", "declared"};
    for (size_t id = 1; id < a->moduleIR->types.len; id++) {
        MirTypeKind kind = mirType(a->moduleIR, id)->kind;
        if (kind != MT_RECORD && kind != MT_ENUM && kind != MT_ARRAY) continue;
        const MirValueCapabilities *c = mirValueCapabilities(a, id);
        fprintf(out, "  protocols T%zu empty=%s take=%s swap=%s clone=%s copy=%s release=%s\n",
                id, source[c->empty], source[c->take], source[c->swap], source[c->clone],
                source[c->copy], source[c->release]);
    }
}

/** @brief Display persistent slots independently of allocation scopes. */
static void dumpGlobals(FILE *out, MirModule *m) {
    for (size_t j = 0; j < m->modules.len; j++)
        fprintf(out, "  module M%zu %s lifetime=program\n", j, *(const char **)vecAt(&m->modules, j));
    for (size_t j = 0; j < m->globals.len; j++) {
        const MirGlobal *g = vecAt(&m->globals, j);
        const char *type = mirType(m, g->typeId)->name;
        fprintf(out, "  global G%zu M%zu", j, g->moduleId);
        if (g->owner != SIZE_MAX) fprintf(out, " B%zu", g->owner);
        fprintf(out, " %s %s : T%zu = ", g->writable ? "var" : g->declaredConstant ? "const" : "let", g->name, g->typeId);
        if (g->buildSlot) fprintf(out, "build#%zu %s", g->buildSlot - 1, g->packedBytes ? "frozen" : "pending");
        else if (g->initial.kind == MC_STRING) fprintf(out, "bytes");
        else if (g->initial.kind == MC_VARIANT) fprintf(out, "variant #%zu", g->initial.tag);
        else if (g->initial.kind == MC_FIELDS || g->initial.kind == MC_ARRAY)
            fprintf(out, "aggregate[%zu]", g->initial.childCount);
        else if (!type) fprintf(out, "zero");
        else if (type[0] == 'f') fprintf(out, "%.17g", g->initial.real);
        else if (type[0] == 'i') fprintf(out, "%lld", (long long)g->initial.bits);
        else fprintf(out, "%llu", (unsigned long long)g->initial.bits);
        if (g->cleanup) fprintf(out, " exit=D%zu", g->cleanup - 1);
        fprintf(out, " L%d\n", g->line);
    }
}

/** @brief A missing access proves absence only for a complete summary. */
static void dumpGlobalEffects(FILE *out, MirAnalyses *a, size_t id) {
    const MirGlobalEffects *e = mirGlobalEffects(a, id);
    fprintf(out, "  globals unknown=%d", e->unknown);
    for (unsigned bit = MIR_GLOBAL_READ; bit <= MIR_GLOBAL_WRITE; bit <<= 1) {
        fprintf(out, " %s={", bit == MIR_GLOBAL_READ ? "read" : "write");
        const char *sep = "";
        for (size_t j = 0; j < a->moduleIR->globals.len; j++) {
            if (!(e->access[j] & bit)) continue;
            fprintf(out, "%sG%zu", sep, j);
            sep = ",";
        }
        fputc('}', out);
    }
    fputc('\n', out);
}

/** @brief Label a set of live, pinned or otherwise classified GC roots. */
static void rootSlots(FILE *out, const char *name, MirSet slots) {
    fprintf(out, " %s={", name);
    for (MirSet p = slots; p; p = p->rest) fprintf(out, "%sx%zu", p == slots ? "" : ",", p->id);
    fputc('}', out);
}

/** @brief Report collection points, roots and barrier information for a single function. */
static void gcFacts(FILE *out, MirAnalyses *a, MirBody *fn, const MirReclamation *gc) {
    if (!gc->points) return;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks, j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code, k);
            const MirGcPoint *p = &gc->points[i->uid];
            if (!p->localBound && (!p->roots || gc->tier != MIR_GC_SWEEP) && !p->contexts &&
                (i->opcode != MIR_CALL || mirCallSite(a->moduleIR, i)->output)) continue;
            fprintf(out, "  gc-facts L%d bb%zu.%%%zu", mirLine(a->origins, i->uid), j, k);
            if (p->localBound) fprintf(out, " local-bound=%u", (unsigned)p->localBound);
            if (p->roots && gc->tier == MIR_GC_SWEEP) {
                rootSlots(out, "pinned", p->pinned);
                rootSlots(out, "live", p->live);
                rootSlots(out, "dead", p->dead);
                rootSlots(out, "empty", p->empty);
                rootSlots(out, "covered", p->covered);
            }
            if (i->opcode == MIR_CALL)
                fprintf(out, " preserves-fields=%d preserves-round=%d", p->preservesFields, p->preservesRound);
            if (p->contexts) {
                static const char *const actions[] = {"full", "old", "new", "none"};
                unsigned e = p->edge;
                if (gc->tier == MIR_GC_SWEEP) fprintf(out, " shared-barrier=%s", actions[mirSharedBarrier(p)]);
                fprintf(out, " first=%d", !!(e & MIR_EDGE_FIRST));
                fprintf(out, " contexts=%zu old=%s new=%s self=%d region=%s", p->contexts,
                        e & MIR_EDGE_EMPTY ? "null" : "unproven",
                        e & MIR_EDGE_NULL ? "null" : e & MIR_EDGE_BLACK ? "current-allocation" : "unproven",
                        !!(e & MIR_EDGE_SELF), e & MIR_EDGE_LOCAL ? "local" : "unproven");
            }
            fputc('\n', out);
        }
    }
}

/** @brief Preserve the single-ticket spelling. When one parameter exposes
 * several completions, print the exact projection each proof applies to. */
static void completion(FILE *out, MirModule *m, MirBody *fn, size_t slot, const char *outcome) {
    size_t param = slot % fn->params.len, leaf = slot / fn->params.len;
    MirTypeId id = ((MirParam *)vecAt(&fn->params, param))->typeId;
    fprintf(out, "  completes param[%zu]", param);
    if (mirLeaseCount(m, id) > 1) {
        const MirField *f;
        while ((f = mirLeaseField(m, id, &leaf))) {
            fprintf(out, ".%s", f->name);
            id = f->type;
        }
    }
    fputs(" on-return", out);
    if (outcome) fprintf(out, "=%s", outcome);
    fputc('\n', out);
}

/** @brief Render module and function analysis results to the supplied stream. */
void mirPrintReport(FILE *out, MirAnalyses *a) {
    fputs("MIR v1 diagnostic only; root functions and direct dependencies; S0=caller; values local to bb\n", out);
    dumpTypes(out, a->moduleIR);
    dumpGlobals(out, a->moduleIR);
    const MirReclamation *gc = mirReclamation(a);
    static const char *const tiers[] = {"none", "idle", "blocked", "T2", "T1", "T2", "owned"};
    fprintf(out, "  reclamation tier=%s reason=%s sites=%zu", tiers[gc->tier], gc->reason, gc->sites);
    if (gc->closedGap) fprintf(out, " closed-gap=%s", gc->closedGap);
    if (gc->plan || gc->planError)
        fprintf(out, " production-plan=%s", gc->planError ? "invalid" : "verified");
    if (gc->routes && !gc->planError) {
        const size_t *c = gc->routeCounts;
        fprintf(out, " scope=%zu reuse=%zu weak=%zu cleanup=%zu sync=%zu trace=%zu anchored=%zu",
                c[MIR_ROUTE_SCOPE], c[MIR_ROUTE_REUSE], c[MIR_ROUTE_WEAK],
                c[MIR_ROUTE_CLEANUP], c[MIR_ROUTE_SYNC], c[MIR_ROUTE_TRACE], c[MIR_ROUTE_ANCHORED]);
    }
    if (gc->spareCall)
        fprintf(out, " arena-spare=B%zu->D%zu", gc->spareCall->caller, gc->spareCall->declId);
    if (gc->tier == MIR_GC_SWEEP)
        fprintf(out, " node=T%zu region=%s polls=%zu saves=%zu barriers=%zu pools=%zu",
                gc->node, gc->multi ? "nested" : "main.S1", gc->sites, gc->calls, gc->barriers, gc->pools);
    if (gc->tier == MIR_GC_SWEEP && gc->views)
        fprintf(out, " repeats=%zu copies=%zu", gc->repeats, gc->copies);
    if (gc->localCells) fprintf(out, " local-cells=%u", (unsigned)gc->localCells);
    fputc('\n', out);
    if (gc->tier == MIR_GC_EVENT) fprintf(out, "  holders bound=%zu\n", gc->eventBound);
    else if (gc->eventBound && !gc->eventGap)
        fprintf(out, "  event eligible bound=%zu policy=off\n", gc->eventBound);
    else if (gc->eventGap) fprintf(out, "  event excluded=%s\n", gc->eventGap);
    for (size_t j = 0; gc->globals && j < a->moduleIR->globals.len; ++j) {
        const MirGcGlobal *g = &gc->globals[j];
        if (g->initial)
            fprintf(out, "  gc-global G%zu initial=%s writes=%zu gap=%s\n",
                    j, g->initial, g->writes, g->gap ? g->gap : "none");
    }
    dumpValueCapabilities(out, a);
    for (size_t j = 0; j < a->moduleIR->bodies.len; j++) {
        MirBody *fn = vecAt(&a->moduleIR->bodies, j);
        const MirFacts *facts = mirFacts(a, j);
        dump(out, fn, a, facts);
        gcFacts(out, a, fn, gc);
        const MirControl *control = mirControl(a, j);
        const MirSuspension *frame = mirSuspension(a, j);
        if (frame) {
            fprintf(out, "  resumable T%zu frame={", fn->decl->resumes);
            for (MirSet p = frame->saved; p; p = p->rest)
                fprintf(out, "%s%s", p == frame->saved ? "" : ",", frame->bindings[p->id].name);
            fputs("}\n", out);
            for (size_t k = 0; k < frame->pointCount; k++) {
                const MirContinuation *point = &frame->points[k];
                fprintf(out, "  suspension L%d resume=bb%zu close=bb%zu live={",
                        point->from->line, point->resume->id, point->close->id);
                for (MirSet p = point->live; p; p = p->rest)
                    fprintf(out, "%s%s", p == point->live ? "" : ",", frame->bindings[p->id].name);
                fprintf(out, "} state=%zu\n", mirReturnState(point->from));
            }
        }
        fprintf(out, "  control neverReturns=%d mayTrap=%d", control->neverReturns, !!control->mayTrap);
        static const char *const causes[] = {
            "explicit", "bounds", "arithmetic", "access", "allocation", "contract", "unknown"
        };
        for (size_t k = 0; k < sizeof causes / sizeof *causes; k++)
            if (control->mayTrap & (1u << k)) fprintf(out, " %s", causes[k]);
        fputc('\n', out);
        if (a->moduleIR->globals.len) dumpGlobalEffects(out, a, j);
        printFlow(out, fn, facts, mirConstraints(a, j));
        printConstraints(out, a, mirConstraints(a, j));
        const MirCapabilities *caps = mirCapabilities(a, j);
        printEvidence(out, facts, caps);
        printCapabilities(out, fn, caps);
        const MirValidity *access = mirValidity(a, j);
        if (access->effects.strict || access->effects.checked || access->effects.retired || access->effects.embedded || access->guards || access->blocked) {
            fprintf(out, "  access invalidates=%s strict=", fn->decl->invalidatedField ?
                    fn->decl->invalidatedField : "-");
            names(out, facts, access->effects.strict);
            fputs(" checked=", out);
            names(out, facts, access->effects.checked);
            if (access->effects.embedded) {
                fputs(" embedded=", out);
                names(out, facts, access->effects.embedded);
            }
            if (access->effects.retired) {
                fputs(" retired=", out);
                names(out, facts, access->effects.retired);
            }
            fprintf(out, " guards=%zu\n", access->guards);
            if (access->blocked) fprintf(out, "  access blocked: %s\n", access->blocked);
        }
        const MirExecution *execution = mirExecution(a, j);
        for (MirSet p = execution->completed; p; p = p->rest)
            completion(out, a->moduleIR, fn, p->id, NULL);
        if (execution->outcomes) {
            const MirEnum *e = mirEnum(a->moduleIR, fn->decl->returnType);
            for (size_t arm = 0; arm < 2; ++arm) {
                const char *name = e && e->count == 2 ? e->variants[arm].name : (arm ? "true" : "false");
                for (MirSet p = execution->outcomes->on[arm]; p; p = p->rest)
                    if (!mirHas(execution->completed, p->id))
                        completion(out, a->moduleIR, fn, p->id, name);
            }
        }
        static const char *const kinds[] = {
            "create", "resume", "suspend", "register", "spawn", "partition", "wait",
            "join", "cancel", "publish", "read", "hold"
        };
        for (size_t k = 0; k < execution->edgeCount; k++) {
            const MirProcessEdge *e = &execution->edges[k];
            const MirInst *i = e->instruction;
            fprintf(out, "  process %s bb%zu", kinds[e->kind], e->block->id);
            if (i) fprintf(out, " uid=%zu", i->uid);
            else fprintf(out, " resume=bb%zu close=bb%zu", e->block->yes->id, e->block->no->id);
            if (e->group) fprintf(out, " group=S%zu", e->group);
            if (e->origin) fprintf(out, " origin=%zu", e->origin->uid);
            fputc('\n', out);
        }
        for (size_t k = 0; k < execution->count; k++) {
            const MirLaunch *job = &execution->launches[k];
            fprintf(out, "  task L%d group=S%zu loans=%zu shared=%zu transferred=%zu exclusive=%zu joins=%zu\n",
                    mirLine(a->origins, job->uid), job->group, mirCount(job->borrowed),
                    mirCount(job->shared), mirCount(job->transferred), mirCount(job->exclusive), mirCount(job->joins));
        }
        if (execution->blocked) fprintf(out, "  execution blocked: %s\n", execution->blocked);
        const MirActivity *activity = mirActivity(a, j);
        if (activity->reserved) fprintf(out, "  initialization required=%zu\n", activity->reserved);
        for (size_t k = 0; k < activity->count; k++)
            fprintf(out, "  owner %s guarded\n", activity->names[k]);
        if (activity->blocked) fprintf(out, "  activity blocked=%s\n", activity->blocked);
        const MirStorage *storage = mirStorage(a, j);
        const MirBorrow *borrow = mirBorrow(a, j);
        if (borrow && borrow->reason) {
            fprintf(out, "  borrow blocked L%d source=%s", borrow->line, facts->sites[borrow->source].name);
            if (borrow->argument) fprintf(out, " argument=%zu", borrow->argument);
            if (borrow->holder != SIZE_MAX) fprintf(out, " holder=%s", facts->sites[borrow->holder].name);
            fputc('\n', out);
        }
        if (storage->blocked) fprintf(out, "  storage blocked: %s\n", storage->blocked);
        else {
            fputs("  storage", out);
            for (size_t s = 0; s < storage->scopeCount; s++) {
                MirStorageKind kind = storage->scopes[s];
                fprintf(out, " S%zu=%s", s, kind == MIR_STORAGE_CALLER ? "caller" :
                        kind == MIR_STORAGE_LOCAL ? "local" : "omit");
            }
            fputc('\n', out);
        }
        printPaths(out, mirPaths(a, j));
    }
}
