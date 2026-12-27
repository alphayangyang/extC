#include "analysis_internal.h"
#include <string.h>

/** @brief Search a block prefix backwards for a null definition, a barrier or an open predecessor.
 *
 * Prove a direct nullable field of a local record is empty just before
 * a use. Walk backwards to a strong definition on EVERY predecessor.
 * Arbitrary calls and indirect mutations break the proof. */
static int scan(MirBlock *b, size_t end, const char *local, const char *key) {
    while (end) {
        MirInst *i = *(MirInst **)vecAt(&b->code, --end);
        if (i->opcode == MIR_STORE) {
            if (i->place.kind == MP_LOCAL) {
                if (strcmp(i->place.key, local)) continue;
                return i->declaration && i->value->id + 1 == i->id &&
                       i->value->opcode == MIR_AGGREGATE && !i->value->inputs.len ? 1 : -1;
            }
            MirInst *base = i->place.base;
            if (i->place.kind != MP_FIELD || !base || base->opcode != MIR_ADDR ||
                base->place.kind != MP_LOCAL) return -1;
            if (!strcmp(local,base->place.key) && !strcmp(key,i->place.key))
                return i->value->opcode == MIR_NULL ? 1 : -1;
        } else if (i->opcode == MIR_CALL || i->opcode == MIR_UNKNOWN || i->opcode == MIR_SYNC ||
                   i->opcode == MIR_AWAIT || i->opcode == MIR_QUIESCE || i->opcode == MIR_RESERVE)
            return -1;
    }
    return 0;
}

/** @brief Check all incoming paths to a nullable field read, including loop-carried stores. */
bool mirEmptyField(MirModule *m, MirBody *fn, MirBlock *b, MirInst *at, MirInst *base, const char *key) {
    if (!base || base->place.kind != MP_LOCAL || (base->opcode != MIR_LOAD && base->opcode != MIR_ADDR) ||
        fn->groups.len || fn->decl->resumes) return false;
    const MirType *type = mirType(m,base->typeId);
    if (!type) return false;
    MirTypeId id = base->opcode == MIR_ADDR ? type->element : base->typeId;
    const MirRecord *r = mirRecord(m,id);
    if (!r) return false;
    size_t k = mirFieldIndex(r,key);
    if (k >= r->count) return false;
    const MirType *field = mirType(m,r->fields[k].type);
    if (!field || field->kind != MT_REF || !field->nullable) return false;
    int answer = scan(b,base->opcode == MIR_LOAD ? base->id : at->id,base->place.key,key);
    if (answer) return answer > 0;
    size_t n = fn->blocks.len;
    bool *need = arenaAllocZero(m->arena,n*sizeof *need);
    need[b->id] = true;
    bool changed;
    do {
        changed = false;
        if (need[0]) return false;
        for (size_t j = 0; j < n; ++j) {
            MirBlock *pred = *(MirBlock **)vecAt(&fn->blocks,j);
            /* On a back edge to the use block we need its entire body,
             * including stores after the use on the previous iteration. */
            if ((need[j] && pred != b) || !((pred->yes && need[pred->yes->id]) || (pred->no && need[pred->no->id]))) continue;
            int result = scan(pred,pred->code.len,base->place.key,key);
            if (result < 0) return false;
            if (!result && !need[j]) need[j] = changed = true;
        }
    } while (changed);
    return true;
}

/** @brief Prove a non-null branch impossible when its sole defining field read was null.
 *
 * A single-definition nullable binding narrowed to a non-null load
 * cannot reach that use if its defining snapshot was necessarily null. */
bool mirEmptyRefinement(MirModule *m, MirBody *fn, MirInst *base) {
    if (base->opcode != MIR_LOAD || base->place.kind != MP_LOCAL) return false;
    const MirType *type = mirType(m,base->typeId);
    if (!type || type->kind != MT_REF || type->nullable) return false;
    MirInst *source = NULL;
    MirBlock *block = NULL;
    for (size_t j = 0; j < fn->blocks.len; ++j) {
        MirBlock *b = *(MirBlock **)vecAt(&fn->blocks,j);
        for (size_t k = 0; k < b->code.len; ++k) {
            MirInst *i = *(MirInst **)vecAt(&b->code,k);
            if (i->place.kind != MP_LOCAL || strcmp(base->place.key,i->place.key) || i->opcode == MIR_LOAD) continue;
            if (source || i->opcode != MIR_STORE || !i->declaration) return false;
            source = i->value;
            block = b;
        }
    }
    return source && source->opcode == MIR_LOAD && source->place.kind == MP_FIELD &&
           source->place.base->opcode == MIR_LOAD &&
           mirEmptyField(m,fn,block,source->place.base,source->place.base,source->place.key);
}
