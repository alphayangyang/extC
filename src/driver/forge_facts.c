/** @file forge_facts.c
 * @brief Stream one checked snapshot to the query client. The worker sees
 * compiler data only while the editor's request and its arena are alive. */
#include "forge_facts.h"
#include <stdio.h>

#include "editor.h"
#include "editor_mir.h"
#include "mir_c.h"
#include "plan.h"
#include "forge_record.h"
#include "semantic_store.h"
#include <stdlib.h>
#ifdef EXTC_SEMANTIC_VERSION
#include "semantic_version.h"
#else
#define EXTC_SEMANTIC_ID ""
#endif
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

typedef struct {
    SemanticStore *store;
    ExtcRequest observer;
    const ExtcRequest *client;
    Buf manifest, mir, row;
    bool bypass, complete;
} Capture;

static _Thread_local Capture *active;
typedef struct {
    Buf row, exports;
} QueryOutput;
/** @brief Send one editor callback to the query worker's JSON stream. */
static void emitEditor(void *user, const ExtcFact *f);

/** @brief Emit a diagnostic trace only on explicit request. */
static void trace(const char *state) {
    if (getenv("EXTC_SEMANTIC_TRACE")) fprintf(stderr, "semantic: %s\n", state);
}

/** @brief Deliver borrowed facts immediately. The database owns its copy. */
static void capture(void *user, const ExtcFact *fact) {
    Capture *s = user;
    if (!s->complete && !s->bypass) semanticAppend(s->store, fact);
    if (s->client) s->client->emit(s->client->user, fact);
}

/** @brief Attach a request-local observer and mirror its input probes.
 * A build only records facts. An editor request also receives live callbacks. */
static Capture *start(Arena *a, SemanticStore *store, const ExtcRequest *r, bool product) {
    Capture *s = arenaAllocZero(a, sizeof *s);
    s->store = store;
    s->observer = *r;
    s->observer.emit = capture;
    s->observer.user = s;
    s->client = product ? NULL : r;
    bufInit(&s->manifest, a);
    bufInit(&s->mir, a);
    bufInit(&s->row, a);
    forgeMirror(&s->manifest);
    return active = s;
}

/** @brief Both the build observer and the query worker supply one source
 * buffer in the public editor ABI, with its search paths in caller order. */
static ExtcRequest singleBufferRequest(const ExtcBuffer *file, const char *const *includes,
                                       size_t includeCount, void *user,
                                       void (*emit)(void *, const ExtcFact *)) {
    return (ExtcRequest){EXTC_EDITOR_ABI, file->path, file, 1, includes, includeCount, user, emit};
}

/** @brief Observe a disk-backed build with the compiler's ordered search roots.
 * Return NULL when the source or environment precludes a shared snapshot. */
const ExtcRequest *forgeCollect(Arena *a, const char *path, const char *src, Vec *dirs) {
    if (!getenv("EXTC_SEMANTIC_DIR")) return NULL;
    ExtcBuffer *entry = arenaAlloc(a, sizeof *entry);
    *entry = (ExtcBuffer){path, src};
    ExtcRequest *request = arenaAllocZero(a, sizeof *request);
    *request = singleBufferRequest(entry, (const char *const *)dirs->data, dirs->len, NULL, capture);
    SemanticStore *store = semanticOpen(a, request, EXTC_SEMANTIC_ID);
    if (!store) return NULL;
    return &start(a, store, request, true)->observer;
}

/** @brief Detach the observer and publish only a complete, successful check. */
void forgeCollectFinish(bool success) {
    Capture *s = active;
    if (!s) return;
    forgeMirror(NULL);
    active = NULL;
    bool published = success && !s->bypass && s->complete &&
                     semanticPublish(s->store, &s->manifest, &s->mir);
    const char *state = published ? "published" : "bypass";
    /* The scheduler replays warnings even on a hit. This event describes just
     * the current compile, so keep it separate from those diagnostics. */
    if (success && !s->client && forgePlanning()) {
        if (getenv("EXTC_SEMANTIC_TRACE")) forgeEvent("semantic-trace", state);
    } else trace(state);
}

/** @brief Quote a possibly absent string. */
static void stringValue(Buf *b, const char *s) {
    if (!s) { bufPuts(b, "null"); return; }
    bufPutc(b, '"');
    bufJsonEscape(b, s);
    bufPutc(b, '"');
}

/** @brief Reuse the buffer across arbitrarily many observations. */
static void finish(Buf *b) {
    bufPutc(b, '}');
    if (active && b == &active->row) {
        bufPutn(&active->mir, b->data, b->len);
        bufPutc(&active->mir, '\n');
        if (active->client && active->client->emit == emitEditor) puts(bufCstr(b));
    } else puts(bufCstr(b));
    b->len = 0;
}

/** @brief Use one-based lines and columns, retaining zero-based byte extents. */
static void location(Buf *b, ExtcLocation l) {
    bufPuts(b, "{\"path\":");
    stringValue(b, l.path);
    if (l.end > l.begin)
        bufPrintf(b, ",\"begin\":%u,\"end\":%u,\"line\":%u,\"column\":%u",
                  l.begin, l.end, l.line+1, l.column+1);
    bufPutc(b, '}');
}

/** @brief Serialize the same declarations, selected bindings and diagnostics as the LSP. */
static void emitEditor(void *user, const ExtcFact *f) {
    static const char *const names[] = {
        [EC_INPUT]="input", [EC_IMPORT]="import", [EC_FUNCTION]="function",
        [EC_STRUCT]="struct", [EC_TYPE]="type", [EC_GLOBAL]="global", [EC_FIELD]="field",
        [EC_METHOD]="method", [EC_PARAM]="param", [EC_LOCAL]="local", [EC_PATTERN]="pattern",
        [EC_USE]="use", [EC_CALL]="application", [EC_OPEN_NAME]="open_name"
    };
    Buf *b = &((QueryOutput *)user)->row;
    if (f->kind == EC_DIAG) {
        bufPuts(b, "{\"kind\":\"diagnostic\",\"diagnostic\":");
        bufPutn(b, f->detail, strcspn(f->detail, "\r\n"));
        finish(b);
        return;
    }
    if (f->flags & EC_GENERATED) return; /* No source location to query. */
    if ((size_t)f->kind >= sizeof names/sizeof *names || !names[f->kind]) return;
    bufPrintf(b, "{\"kind\":\"%s\",\"site\":", names[f->kind]);
    location(b, f->site);
    if (f->definition.path && !(f->flags & EC_DECL)) {
        bufPuts(b, ",\"definition\":");
        location(b, f->definition);
    }
    if (f->name) { bufPuts(b, ",\"name\":"); stringValue(b, f->name); }
    if (f->detail) { bufPuts(b, ",\"detail\":"); stringValue(b, f->detail); }
    if (f->owner) { bufPuts(b, ",\"owner\":"); stringValue(b, f->owner); }
    if (f->flags & EC_DECL) bufPuts(b, ",\"declaration\":true");
    if (f->flags & EC_PRIVATE) bufPuts(b, ",\"private\":true");
    if (f->flags & EC_MUT) bufPuts(b, ",\"mutable\":true");
    finish(b);
}

/** @brief Keep named re-exports in the query stream and its serialized mirror.
 * Do not introduce new event kinds into the public editor callback ABI. */
void forgeReexport(Ctx *ctx, SourceSpan span, const char *name, const char *file) {
    if (active && (active->complete || ctx->editor != &active->observer)) return;
    if (!active && (!ctx->editor || ctx->editor->emit != emitEditor)) return;
    /* A shared snapshot replays editor callbacks before the compiler-only
     * stream. Buffer this prefix until the same point on uncached queries. */
    Buf *b = active ? &active->mir : &((QueryOutput *)ctx->editor->user)->exports;
    bufPuts(b, "{\"kind\":\"reexport\",\"site\":");
    ExtcLocation site = editorExtent(ctx, span);
    if (!site.path) site.path = ctx->path;
    location(b, site);
    bufPuts(b, ",\"name\":");
    stringValue(b, name);
    bufPuts(b, ",\"definition\":");
    location(b, (ExtcLocation){.path=file});
    bufPuts(b, "}\n");
}

/** @brief Keep layout and type-selection requests out of the disk cache. */
void forgeFactsUncached(const ExtcRequest *request) {
    if (active) {
        active->bypass = true;
        request = active->client;
    }
    if (request && request->emit == emitEditor) puts("{\"kind\":\"native-input\"}");
}

/** @brief Attach a MIR anchor without inventing a column for synthetic instructions. */
static void anchor(Buf *b, const char *path, int line, SourceSpan span) {
    bufPuts(b, ",\"site\":{\"path\":");
    stringValue(b, path);
    if (line>0) bufPrintf(b, ",\"line\":%d", line);
    if (span.end>span.begin) bufPrintf(b, ",\"begin\":%u,\"end\":%u", span.begin, span.end);
    bufPutc(b, '}');
}

/** @brief Label the compiler's formal sites and fresh result symbol. */
static void origins(Buf *b, const MirFacts *facts, const char *name, MirSet set) {
    bufPrintf(b, ",\"%s\":[", name);
    for (MirSet s=set; s; s=s->rest) {
        if (s != set) bufPutc(b, ',');
        stringValue(b, s->id == MIR_FRESH_SITE ? "fresh" : facts->sites[s->id].name);
    }
    bufPutc(b, ']');
}

/** @brief Encode a mask using stable names. */
static void bits(Buf *b, const char *key, unsigned mask, const char *const *names, size_t n) {
    bufPrintf(b, ",\"%s\":[", key);
    bool comma = false;
    for (size_t i=0; i<n; ++i) if (mask & (1u<<i)) {
        if (comma) bufPutc(b, ',');
        stringValue(b, names[i]);
        comma = true;
    }
    bufPutc(b, ']');
}

/** @brief Keep all four possible evidence classifications and their missing assumptions. */
static void summary(Buf *b, MirAnalyses *a, MirBody *body, const MirControl *ctrl) {
    static const char *const states[] = {"present","absent","possible","unknown"};
    static const char *const caps[] = {"read","write","allocate","retain"};
    static const char *const gaps[] = {"limit","callee","arity","parameter","binding","heap",
        "operation","placement","source","alias","no-proof","query"};
    static const char *const traps[] = {"explicit","bounds","arithmetic","access","allocation","contract","unknown"};
    static const char *const ext[] = {"stdout","stderr","flush","flush-all","foreign","shared"};
    const MirFacts *f = mirFacts(a,body->id);
    const MirInlineAdvice *advice = mirInlineAdvice(a,body->id);
    const MirGlobalEffects *globals = mirGlobalEffects(a,body->id);
    bufPuts(b,",\"effects\":{");
    for (size_t i=0; i<sizeof caps/sizeof *caps; ++i) {
        MirEvidence ev = mirEffectEvidence(f,(MirCapability)(1u<<i));
        bufPrintf(b,"%s\"%s\":{\"state\":\"%s\"",i?",":"",caps[i],states[ev.confidence]);
        if (ev.reasons) bits(b,"gaps",ev.reasons,gaps,sizeof gaps/sizeof *gaps);
        bufPutc(b,'}');
    }
    if (f->limit) {
        bufPuts(b,",\"limit\":");
        stringValue(b,f->limit);
    } else {
        bits(b,"external",f->effects.external,ext,sizeof ext/sizeof *ext);
        origins(b,f,"reads",f->effects.reads);
        origins(b,f,"writes",f->effects.writes);
        origins(b,f,"result",f->effects.result);
        origins(b,f,"retained",f->effects.retained);
        bufPuts(b,",\"stores\":[");
        bool comma=false;
        for (size_t k=0; k<body->params.len; ++k) if (f->effects.stores[k]) {
            if (comma) bufPutc(b,',');
            bufPuts(b,"{\"parameter\":");
            stringValue(b, f->sites[k].name);
            origins(b,f,"may_hold",f->effects.stores[k]);
            bufPutc(b,'}');
            comma=true;
        }
        bufPutc(b,']');
    }
    bits(b,"may_trap",ctrl->mayTrap,traps,sizeof traps/sizeof *traps);
    bufPrintf(b,",\"mutable_state\":%s,\"unknown_globals\":%s}",
              globals->mutableAccess?"true":"false", globals->unknown?"true":"false");
    bufPrintf(b,",\"inline\":{\"cost\":%zu,\"sites\":%zu,\"loop_sites\":%zu,"
                "\"recursive\":%s,\"has_loop\":%s,\"prefer_inline\":%s,\"keep_separate\":%s}",
              advice->cost, advice->sites, advice->loopSites, advice->recursive?"true":"false",
              advice->hasLoop?"true":"false",advice->preferInline?"true":"false",
              advice->keepSeparate?"true":"false");
}

/** @brief Export native Arena operands in their physical order. */
static void homes(Buf *b, const MirStorage *storage, const MirInst *inst) {
    if (storage->blocked || !storage->operands) {
        bufPuts(b,",\"blocked\":");
        stringValue(b,storage->blocked ? storage->blocked : "missing operands");
        return;
    }
    MirArenaOperands row=storage->operands[inst->uid];
    bufPuts(b,",\"homes\":[");
    for (size_t h=0; h<row.count; ++h) {
        if (h) bufPutc(b,',');
        MirArenaArg arg=row.args[h];
        if (arg.ownerSlot) bufPrintf(b,"{\"owner\":%zu}",arg.ownerSlot);
        else bufPrintf(b,"{\"scope\":%zu}",arg.scope);
    }
    bufPutc(b,']');
}

/** @brief An alias affects display only. Body ids still distinguish concrete instances. */
static const char *queryName(MirOrigins *o, const MirDecl *d) {
    const char *name = d->bodyId < o->queryNames.len ? *(const char **)vecAt(&o->queryNames,d->bodyId) : NULL;
    return name ? name : d->name;
}

/** @brief Report a resolved edge or the absence of an exact target. */
static void edge(Buf *b, MirModule *m, MirOrigins *o, const MirInst *i) {
    const MirCallSite *call=mirCallSite(m,i);
    static const char *const kinds[]={"unresolved","direct","indirect","virtual","intrinsic"};
    bufPrintf(b,",\"dispatch\":\"%s\"",kinds[call->kind]);
    if (call->deferScope) bufPuts(b,",\"deferred\":true");
    if (call->implicitCopy) bufPuts(b,",\"implicit_copy\":true");
    if (call->declId>=m->declarations.len) return;
    const MirDecl *d=mirDecl(m,call->declId);
    bufPuts(b,",\"target\":");
    stringValue(b,queryName(o,d));
    MirBodyId target=mirCallee(m,i);
    if (target<m->bodies.len) bufPrintf(b,",\"target_id\":%zu",target);
    if (d->boundary && !d->boundary->exported) {
        const MirBoundary *c=d->boundary;
        bufPuts(b,",\"foreign\":");
        stringValue(b,c->library?c->library:"inline");
        bufPrintf(b,",\"declared_effects\":%s",c->specified?"true":"false");
    }
}

/** @brief A raw body id is valid only within this snapshot. */
static void operation(Buf *b, MirOrigins *o, const MirBody *fn, const char *path,
                      const MirInst *i, const char *kind) {
    bufPrintf(b,"{\"kind\":\"%s\",\"body\":%zu",kind,fn->id);
    SourceSpan span=i->uid<o->spans.len?*(SourceSpan *)vecAt(&o->spans,i->uid):(SourceSpan){0};
    anchor(b,path,mirLine(o,i->uid),span);
}

/** @brief Inspect already checked, reachable MIR operations across all loaded bodies. */
bool forgeObserveMir(Ctx *c, MirModule *m, MirOrigins *o, MirAnalyses *a) {
    if (active && active->complete) return true;
    if (!active && c->editor->emit!=emitEditor) return false;
    static const char *const proofs[] = {"bounds","payload","base-valid","cast","shift",
                                         "nonzero","division-fits"};
    const ExtcRequest *client = active ? active->client : c->editor;
    QueryOutput *out = client && client->emit == emitEditor ? client->user : NULL;
    if (out) {
        Buf *exports = active ? &active->mir : &out->exports;
        if (exports->len) fwrite(exports->data, 1, exports->len, stdout);
    }
    Buf *b = active ? &active->row : &out->row;
    const MirReclamation *gc=mirReclamation(a);
    for (size_t j=0; j<m->bodies.len; ++j) {
        const char *path=*(const char **)vecAt(&o->files,j);
        MirBody *fn=vecAt(&m->bodies,j);
        const MirControl *ctrl=mirControl(a,j);
        const MirStorage *storage=mirStorage(a,j);
        const MirValidity *validity=mirValidity(a,j);
        bufPrintf(b,"{\"kind\":\"body\",\"id\":%zu,\"name\":",j);
        stringValue(b,queryName(o,fn->decl));
        anchor(b,path,fn->declarationLine,*(SourceSpan *)vecAt(&o->declarations,j));
        if (fn->decl->unchecked) bufPuts(b,",\"unchecked\":true");
        summary(b,a,fn,ctrl);
        finish(b);
        for (size_t k=0; k<fn->blocks.len; ++k) {
            if (!ctrl->blocks[k].reached) continue;
            MirBlock *block=*(MirBlock **)vecAt(&fn->blocks,k);
            for (size_t n=0; n<block->code.len; ++n) {
                const MirInst *i=*(MirInst **)vecAt(&block->code,n);
                if (i->opcode==MIR_ALLOC || i->opcode==MIR_CALL) {
                    operation(b,o,fn,path,i,i->opcode==MIR_ALLOC?"allocation":"call");
                    if (i->opcode==MIR_CALL) edge(b,m,o,i);
                    else {
                        bufPuts(b,",\"route\":");
                        stringValue(b,mirCAllocationRoute(gc,i));
                        bufPuts(b,",\"policy\":");
                        stringValue(b,gc->reason);
                        if (validity->epoch && validity->epoch[i->uid])
                            bufPuts(b,",\"epoch\":true");
                    }
                    homes(b,storage,i);
                    finish(b);
                }
                if (validity->guard && validity->guard[i->uid]) {
                    operation(b,o,fn,path,i,"guard");
                    finish(b);
                }
                if (ctrl->proven && ctrl->proven[i->uid]) {
                    operation(b,o,fn,path,i,"proof");
                    bits(b,"proven",ctrl->proven[i->uid],proofs,sizeof proofs/sizeof *proofs);
                    finish(b);
                }
                if (i==ctrl->blocks[k].stop) break;
            }
        }
        const MirTransfers *uses=mirTransfers(a,j);
        if (!uses || uses->blocked) continue;
        for (size_t k=0; k<uses->count; ++k) {
            const MirTransfer *t=&uses->items[k];
            if (t->gap || t->mode==MIR_DELIVER_UNKNOWN || t->block>=fn->blocks.len ||
                !ctrl->blocks[t->block].reached) continue;
            MirBlock *bb=*(MirBlock **)vecAt(&fn->blocks,t->block);
            if (t->source>=bb->code.len) continue;
            const MirInst *src=*(MirInst **)vecAt(&bb->code,t->source);
            if (src->typeId!=t->from) continue;
            operation(b,o,fn,path,src,"transfer");
            bufPuts(b,",\"use\":");
            stringValue(b,mirUseName(t->kind));
            bufPuts(b,",\"mode\":");
            stringValue(b,mirEditorDelivery(t));
            finish(b);
        }
    }
    for (int k=0; k<planCtCount(); ++k) {
        const CtSite *s=planCtAt(k);
        bufPuts(b,"{\"kind\":\"comptime\",\"name\":");
        stringValue(b,s->siteCallee?s->siteCallee->name:s->siteBinding?s->siteBinding->name:NULL);
        anchor(b,s->siteFile,s->line,s->siteCall?s->siteCall->span:(SourceSpan){0});
        bufPrintf(b,",\"evaluated\":%s",s->res?"true":"false");
        finish(b);
    }
    if (active) {
        /* Seal the check-only view before a build invokes the value runner.
         * The rest of mirEditorReport contributes LSP-only location hints. */
        forgeMirror(NULL);
        bufPutn(&active->manifest, "complete\0001", sizeof "complete\0001");
        return false;
    }
    return true;
}

/** @brief Seal the editor fact stream after the final MIR location hints. */
void forgeEditorComplete(void) {
    if (active) active->complete = true;
}

/** @brief Consume exactly one unsaved entry, retaining its disk identity for imports. */
static char *readOverlay(Arena *a, size_t *length) {
#ifdef _WIN32
    if (_setmode(_fileno(stdin),_O_BINARY)<0) return NULL;
#endif
    Buf b;
    bufInit(&b,a);
    char chunk[16384];
    size_t n;
    while ((n=fread(chunk,1,sizeof chunk,stdin)) != 0) bufPutn(&b,chunk,n);
    *length=b.len;
    return ferror(stdin)?NULL:bufCstr(&b);
}

/** @brief LSP, queries and builds share one checked snapshot. A hit is only
 * an answer to an editor request. It can never authorize native compilation. */
int extcAnalyze(const struct ExtcRequest *request) {
    if (getenv("EXTC_SEMANTIC_DIR")) {
        Arena arena;
        arenaInit(&arena, 65536);
        SemanticStore *store = semanticOpen(&arena, request, EXTC_SEMANTIC_ID);
        if (store) {
            Buf manifest, mir;
            bufInit(&manifest, &arena);
            bufInit(&mir, &arena);
            bool cli = request->emit == emitEditor;
            if (semanticReplay(store, &manifest, cli ? &mir : NULL)) {
                forgeReplayInputs(&manifest);
                if (cli && mir.len) fwrite(mir.data, 1, mir.len, stdout);
                trace("hit");
                arenaReset(&arena);
                return 0;
            }
            Capture *s = start(&arena, store, request, false);
            int rc = extcAnalyzeCurrent(&s->observer);
            forgeCollectFinish(rc == 0);
            arenaReset(&arena);
            return rc;
        }
        arenaReset(&arena);
    }
    return extcAnalyzeCurrent(request);
}

/** @brief Worker entry. No target program is generated or launched. */
int forgeFacts(int argc, char **argv) {
    const char *record=NULL;
    if (argc>4 && !strcmp(argv[2],"--record")) {
        record=argv[3];
        argc-=2;
        argv+=2;
    }
    bool fresh=argc>2 && !strcmp(argv[2],"--no-cache");
    if (fresh) { --argc; ++argv; }
    bool overlay=argc>2 && !strcmp(argv[2],"--stdin");
    if (overlay) { --argc; ++argv; }
    char **contracts = argv + 2;
    int count = 0;
    while (argc > 2 && !strncmp(argv[2], "--native-contract=", 18)) {
        --argc; ++argv; ++count;
    }
    if (argc<3) return 2;
    Arena a;
    arenaInit(&a, 65536);
    size_t length=0;
    char *src=overlay?readOverlay(&a,&length):readWholeFile(&a, argv[2], &length);
    if (!src || strlen(src)!=length) {
        fprintf(stderr,"extc query: cannot read source or embedded NUL in %s\n",argv[2]);
        arenaReset(&a);
        return 2;
    }
    ExtcBuffer entry={argv[2],src};
    QueryOutput out;
    bufInit(&out.row,&a);
    bufInit(&out.exports,&a);
    const char **includes=arenaAlloc(&a, (size_t)(argc-2)*sizeof(*includes));
    for (int i=3; i<argc; ++i) includes[i-3]=argv[i];
    ExtcRequest r = singleBufferRequest(&entry, includes, (size_t)(argc-3), &out, emitEditor);
    if (record && !forgeBegin(record)) {
        arenaReset(&a);
        fputs("extc query: cannot open input manifest\n",stderr);
        return 2;
    }
    int status=count ? extcAnalyzeNative(&r, count, contracts) : fresh || overlay ? extcAnalyzeCurrent(&r) : extcAnalyze(&r);
    arenaReset(&a);
    if (record && !forgeEnd(status==0)) return 2;
    return ferror(stdout)?2:status;
}
