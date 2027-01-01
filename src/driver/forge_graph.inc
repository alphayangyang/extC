/** @file forge_graph.inc
 * @brief Optional, read-only projection of one lowered program. Keep declaration
 * IDs for all joins, including calls to externs and generated specializations.
 * Host value slots are the only cross-program IDs. Selector batches are local.
 */

static void traceString(Buf *b, const char *text) {
    if (!text) { bufPuts(b, "null"); return; }
    bufPutc(b, '"');
    bufJsonEscape(b, text);
    bufPutc(b, '"');
}

static void traceId(Buf *b, size_t id) {
    if (id == SIZE_MAX) bufPuts(b, "null");
    else bufPrintf(b, "%zu", id);
}

static const char *traceAbi(MirAbi abi) {
    return abi == MIR_ABI_NATIVE ? "extc" : abi == MIR_ABI_C ? "c" : "unknown";
}

/* A generated operation may have a line but no concrete byte extent. */
static void traceOrigin(Buf *b, const char *path, int line, const SourceSpan *span) {
    if (path) {
        bufPuts(b, ",\"path\":");
        traceString(b, path);
    }
    if (line > 0) bufPrintf(b, ",\"line\":%d", line);
    if (span && span->begin < span->end)
        bufPrintf(b, ",\"begin\":%u,\"end\":%u", span->begin, span->end);
}

static void traceProcedure(Buf *b, MirModule *m, MirOrigins *o, const MirDecl *d) {
    const char *kind = d->kind == MIR_DECL_EXTERN ? "extern" :
                       d->kind == MIR_DECL_BUILTIN ? "builtin" : "function";
    bufPrintf(b, "{\"id\":%zu,\"name\":", d->id);
    traceString(b, d->name);
    bufPrintf(b, ",\"kind\":\"%s\",\"abi\":\"%s\",\"body\":", kind, traceAbi(d->abi));
    traceId(b, d->bodyId);
    if (d->bodyId < m->bodies.len) {
        MirBody *fn = vecAt(&m->bodies, d->bodyId);
        const char *path = fn->id < o->files.len ? *(const char **)vecAt(&o->files, fn->id) : NULL;
        traceOrigin(b, path, fn->declarationLine,
                    fn->id < o->declarations.len ? vecAt(&o->declarations, fn->id) : NULL);
    } else if (d->boundary) {
        traceOrigin(b, d->boundary->sourceFile, d->boundary->line, NULL);
    }
    const MirInstance *inst = mirInstance(m, d->id);
    if (inst) {
        bufPrintf(b, ",\"family\":%zu", inst->family);
        if (inst->receiver) bufPrintf(b, ",\"receiver\":%zu", inst->receiver);
        if (inst->arguments.len) {
            bufPuts(b, ",\"arguments\":[");
            for (size_t k = 0; k < inst->arguments.len; ++k) {
                if (k) bufPutc(b, ',');
                bool value = inst->values && inst->values[k].present;
                bufPrintf(b, "{\"kind\":\"%s\",\"type\":%zu}", value ? "value" : "type",
                          ((const MirTypeId *)inst->arguments.data)[k]);
            }
            bufPutc(b, ']');
        }
    }
    if (d->boundary) {
        bufPuts(b, ",\"boundary\":{\"symbol\":");
        traceString(b, d->boundary->symbol);
        bufPuts(b, ",\"library\":");
        traceString(b, d->boundary->library);
        bufPrintf(b, ",\"exported\":%s}", d->boundary->exported ? "true" : "false");
    }
    if (d->closure) bufPuts(b, ",\"closure\":true");
    if (d->addressed) bufPuts(b, ",\"addressed\":true");
    if (d->dispatch) {
        bufPuts(b, ",\"dispatch\":[");
        for (size_t k = 0; k < d->dispatch->count; ++k) {
            if (k) bufPutc(b, ',');
            traceId(b, d->dispatch->targets[k]);
        }
        bufPutc(b, ']');
    }
    bufPutc(b, '}');
}

/* Compile-time values can be large or contain private data. Describe the
 * frozen representation, never serialize its contents or a compiler pointer. */
static void traceSlot(Buf *b, int id, const CtSite *s) {
    const char *name = s->siteBinding ? s->siteBinding->name : s->siteCallee ? s->siteCallee->name : NULL;
    const char *kind = s->choices ? "selector" : s->siteBinding ? "binding" : "value";
    bufPrintf(b, "{\"id\":%d,\"kind\":\"%s\",\"name\":", id, kind);
    traceString(b, name);
    traceOrigin(b, s->siteFile, s->line, s->siteCall ? &s->siteCall->span : NULL);
    if (s->choices) bufPrintf(b, ",\"choices\":%zu,\"sequence\":%s",
                              s->choices, s->sequence ? "true" : "false");
    if (s->res) {
        Sha256 digest;
        unsigned char bytes[32];
        char hex[65];
        sha256Init(&digest);
        sha256Update(&digest, s->res, s->resLen);
        sha256Final(&digest, bytes);
        sha256Hex(bytes, hex);
        bufPrintf(b, ",\"bytes\":%zu,\"sha256\":\"%s\"", s->resLen, hex);
    } else bufPuts(b, ",\"sha256\":null");
    bufPutc(b, '}');
}

static void traceInstruction(Buf *b, MirOrigins *o, const MirInst *i) {
    traceOrigin(b, NULL, mirLine(o, i->uid), i->uid < o->spans.len ? vecAt(&o->spans, i->uid) : NULL);
    bufPutc(b, '}');
}

/* Inspect the instructions still present, not every historical entry in
 * m->calls. Taking an address does not establish a call to that procedure. */
static void traceBody(MirModule *m, MirOrigins *o, MirBody *fn, Buf *calls, Buf *uses, Buf *refs) {
    static const char *const modes[] = {"unresolved", "direct", "indirect", "virtual", "intrinsic"};
    size_t from = fn->decl->id;
    for (size_t block = 0; block < fn->blocks.len; ++block) {
        MirBlock *bb = *(MirBlock **)vecAt(&fn->blocks, block);
        for (size_t j = 0; j < bb->code.len; ++j) {
            const MirInst *i = *(MirInst **)vecAt(&bb->code, j);
            if (i->opcode == MIR_CALL) {
                const MirCallSite *site = mirCallSite(m, i);
                if (calls->len) bufPutc(calls, ',');
                bufPrintf(calls, "{\"id\":%zu,\"caller\":%zu,\"callee\":", i->callId, from);
                traceId(calls, site ? site->declId : SIZE_MAX);
                bufPrintf(calls, ",\"mode\":\"%s\",\"abi\":\"%s\"", site ? modes[site->kind] : modes[0],
                          traceAbi(site ? site->abi : MIR_ABI_UNKNOWN));
                if (site && site->slot) bufPuts(calls, ",\"foreign_slot\":true");
                if (site && site->implicitCopy) bufPuts(calls, ",\"implicit_copy\":true");
                traceInstruction(calls, o, i);
            } else if (i->place.kind == MP_GLOBAL) {
                const MirGlobal *g = vecAt(&m->globals, i->place.globalId);
                /* A mutable host binding has a separate initial snapshot. It
                 * is not itself the result that is frozen for the product. */
                const MirGlobal *value = g->runnerSource ? vecAt(&m->globals, g->runnerSource - 1) : g;
                if (!value->buildSlot) continue;
                const char *access = i->opcode == MIR_STORE ? "write" : i->opcode == MIR_ADDR ? "address" : "read";
                if (uses->len) bufPutc(uses, ',');
                bufPrintf(uses, "{\"procedure\":%zu,\"slot\":%zu,\"global\":%zu,\"access\":\"%s\"",
                          from, value->buildSlot - 1, i->place.globalId, access);
                if (g->runnerSource) bufPuts(uses, ",\"runner_binding\":true");
                if (i->opcode == MIR_STORE && i->value && i->value->opcode == MIR_CALL)
                    bufPrintf(uses, ",\"producer_call\":%zu", i->value->callId);
                if (i->opcode == MIR_STORE && i->value && i->value->opcode == MIR_LOAD &&
                    i->value->place.kind == MP_GLOBAL) {
                    const MirGlobal *source = vecAt(&m->globals, i->value->place.globalId);
                    if (source->buildSlot)
                        bufPrintf(uses, ",\"source_slot\":%zu", source->buildSlot - 1);
                }
                traceInstruction(uses, o, i);
            } else if ((i->opcode == MIR_SCALAR || i->opcode == MIR_ENV) && i->data.function &&
                       mirDecl(m, i->data.function-1)) {
                if (refs->len) bufPutc(refs, ',');
                bufPrintf(refs, "{\"procedure\":%zu,\"target\":%zu,\"kind\":\"%s\"",
                          from, i->data.function - 1, i->opcode == MIR_ENV ? "closure" : "address");
                traceInstruction(refs, o, i);
            }
        }
    }
}

static void forgeTraceProgram(MirModule *m, MirOrigins *o, bool host) {
    Arena scratch;
    arenaInit(&scratch, 65536);
    Buf b, calls, uses, refs;
    bufInit(&b, &scratch);
    bufInit(&calls, &scratch);
    bufInit(&uses, &scratch);
    bufInit(&refs, &scratch);
    int count = planCtCount();
    const char *stage = !host ? "target" : count && planCtAt(0)->choices ? "selector" : "host";
    bufPrintf(&b, "{\"schema\":1,\"stage\":\"%s\",\"procedures\":[", stage);
    for (size_t j = 0; j < m->declarations.len; ++j) {
        if (j) bufPutc(&b, ',');
        traceProcedure(&b, m, o, mirDecl(m, j));
    }
    bufPuts(&b, "],\"slots\":[");
    for (int j = 0; j < count; ++j) {
        if (j) bufPutc(&b, ',');
        traceSlot(&b, j, planCtAt(j));
    }
    for (size_t j = 0; j < m->bodies.len; ++j)
        traceBody(m, o, vecAt(&m->bodies, j), &calls, &uses, &refs);
    bufPuts(&b, "],\"calls\":[");
    if (calls.len) bufPutn(&b, calls.data, calls.len);
    bufPuts(&b, "],\"uses\":[");
    if (uses.len) bufPutn(&b, uses.data, uses.len);
    bufPuts(&b, "],\"references\":[");
    if (refs.len) bufPutn(&b, refs.data, refs.len);
    bufPuts(&b, "]}");
    forgeEvent("graph", bufCstr(&b));
    arenaReset(&scratch);
}
