/** Project validated MIR facts onto the active buffer. Keep the real storage
 * operands, not a forced model-GC report. Only source anchors cross the ABI. */
#include "base.h"
#include "editor_mir.h"
#include "editor.h"
#include <string.h>

/** @brief Report an instruction only when it has a source anchor. */
static void observe(Ctx *c, MirOrigins *o, MirInst *inst, ExtcKind kind,
                    const char *name, const char *detail) {
    if (inst->uid>=o->spans.len) return;
    SourceSpan span=*(SourceSpan *)vecAt(&o->spans,inst->uid);
    ExtcLocation site=editorExtent(c,span);
    if (site.path)
        c->editor->emit(c->editor->user,&(ExtcFact){.kind=kind,.site=site,
            .name=name,.detail=detail});
}

/** @brief Report the verified mode, preserving an explicit source move. */
const char *mirEditorDelivery(const MirTransfer *transfer) {
    static const char *const modes[] = {
        "result","copy","borrow","return local","read","construct","external","unresolved",
        "take","swap","clone","forward"
    };
    _Static_assert(sizeof modes/sizeof *modes==MIR_DELIVER_INPUT+1,"update transfer modes");
    return transfer->form==MIR_FROM_MOVE?"move":modes[transfer->mode];
}

/** @brief Join checked module facts with source locations in the entry file. */
void mirEditorReport(Ctx *c, MirModule *module, MirOrigins *o, MirAnalyses *a) {
    if (forgeObserveMir(c,module,o,a)) return;
    for (size_t j=0; j<module->bodies.len; ++j) {
        const char *path=*(const char **)vecAt(&o->files,j);
        if (!path || strcmp(path,c->path)) continue;
        MirBody *body=vecAt(&module->bodies,j);
        const MirStorage *storage=mirStorage(a,j);
        const MirValidity *validity=mirValidity(a,j);
        if (!storage->blocked) for (size_t k=0; k<body->blocks.len; ++k) {
            MirBlock *block=*(MirBlock **)vecAt(&body->blocks,k);
            for (size_t n=0; n<block->code.len; ++n) {
                MirInst *i=*(MirInst **)vecAt(&block->code,n);
                if (validity->guard && validity->guard[i->uid])
                    observe(c,o,i,EC_TRANSFER,"view","validity guard");
                if (i->opcode!=MIR_ALLOC && i->opcode!=MIR_CALL) continue;
                MirArenaOperands row=storage->operands[i->uid];
                if (!row.count) continue;
                Buf b;
                bufInit(&b,c->arena);
                for (size_t h=0; h<row.count; ++h) {
                    MirArenaArg arg=row.args[h];
                    if (h) bufPuts(&b,", ");
                    if (arg.ownerSlot) bufPrintf(&b,"argument %zu",arg.ownerSlot);
                    else if (!arg.scope) bufPuts(&b,"caller");
                    else bufPrintf(&b,"local S%zu",arg.scope);
                }
                if (i->opcode==MIR_ALLOC && validity->epoch && validity->epoch[i->uid])
                    bufPuts(&b," + epoch");
                observe(c,o,i,EC_STORAGE,i->opcode==MIR_ALLOC?"Arena":"call Arena",bufCstr(&b));
            }
        }
        const MirTransfers *uses=mirTransfers(a,j);
        if (!uses || uses->blocked) continue;
        for (size_t k=0; k<uses->count; ++k) {
            const MirTransfer *t=&uses->items[k];
            if (t->gap || t->mode==MIR_DELIVER_UNKNOWN || t->block>=body->blocks.len) continue;
            MirBlock *bb=*(MirBlock **)vecAt(&body->blocks,t->block);
            if (t->source>=bb->code.len) continue;
            MirInst *src=*(MirInst **)vecAt(&bb->code,t->source);
            if (src->typeId!=t->from) continue;
            observe(c,o,src,EC_TRANSFER,mirUseName(t->kind),
                    mirEditorDelivery(t));
        }
    }
}
