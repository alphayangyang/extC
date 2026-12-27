#include "emit_internal.h"

/* Synchronized calls share a provider, but each operand and result still
 * has the concrete type selected for this specialization. */

static void readSharedElement(Buf *out, const char *op, const char *type, const char *cell,
                              MirInst *i, bool checked, const char *path, int line) {
    bufPrintf(out, "    %s v%zu;\n    %s%s(%s, v%zu, &v%zu",
              type, i->uid, op, checked ? "" : "_unchecked", cell, mcInput(i, 1)->uid, i->uid);
    if (checked) {
        bufPuts(out, ", ");
        mirCString(out, path);
        bufPrintf(out, ", %d", line);
    }
    bufPuts(out, ");\n");
}

/** @brief Evaluate publish operands once. Snapshots retain immutable
 * versions independently of the writer and of its selected home. */
static bool sharedOperation(Buf *out, MirModule *m, const char **types, MirInst *i,
                            bool checked, const char *path, int line) {
    const MirInst *self = mcInput(i, 0);
    MirTypeId owner = mirType(m, self->typeId)->element;
    const MirRecord *r = mirRecord(m, owner);
    const char *type = types[i->typeId];
    const char *c = arenaPrintf(m->arena, "version%zu", i->uid);
    if (!r || !type) return false;
    MirSync op = i->data.sync;
    if (r->role == MIR_ROLE_SNAPSHOT) {
        bufPrintf(out, "    Snapshot *%s = v%zu->handle;\n", c, self->uid);
        if (op == MIR_SNAPSHOT_RELEASE) {
            bufPrintf(out, "    v%zu->handle = NULL; snapshot_release(%s);\n", self->uid, c);
            return true;
        }
        if (checked) {
            bufPrintf(out, "    if (!%s", c);
            mcEmitTrap(out, path, line, "read a snapshot that was released");
        }
        if (op == MIR_SNAPSHOT_AT) {
            readSharedElement(out, "snapshot_at", type, c, i, checked, path, line);
        } else if (op == MIR_SNAPSHOT_LEN) bufPrintf(out, "    int64_t v%zu = %s->count;\n", i->uid, c);
        else if (op == MIR_SNAPSHOT_CLONE)
            bufPrintf(out, "    %s v%zu = {.handle=snapshot_retain(%s)};\n", type, i->uid, c);
        else return false;
    } else {
        size_t slot = mirFieldIndex(r, "$state");
        MirTypeId item = mirHandleElement(m, owner, MIR_ROLE_SHARED);
        if (slot == SIZE_MAX || !item || !types[item]) return false;
        bufPrintf(out, "    Shared *%s = (Shared *)v%zu->m%zu;\n", c, self->uid, slot);
        if (checked) {
            bufPrintf(out, "    if (!%s", c);
            mcEmitTrap(out, path, line, "empty shared cell");
        }
        if (op == MIR_SHARED_READ) {
            readSharedElement(out, "shared_read", type, c, i, checked, path, line);
        } else if (op == MIR_ADOPT) {
            bufPrintf(out, "    shared_install(%s, v%zu.handle, ", c, mcInput(i, 1)->uid);
            mirCString(out, path);
            bufPrintf(out, ", %d);\n", line);
            return true;
        } else if (op == MIR_PUBLISH) {
            size_t v = mcInput(i, 1)->uid;
            bufPrintf(out, "    shared_publish(%s, v%zu.data, v%zu.len, sizeof(%s), ", c, v, v, types[item]);
            mirCString(out, path);
            bufPrintf(out, ", %d);\n", line);
            return true;
        } else if (op == MIR_SNAPSHOT)
            bufPrintf(out, "    %s v%zu = {.handle=shared_snapshot(%s)};\n", type, i->uid, c);
        else if (op == MIR_GENERATION) bufPrintf(out, "    int64_t v%zu = shared_generation(%s);\n", i->uid, c);
        else return false;
    }
    bufPrintf(out, "    (void)v%zu;\n", i->uid);
    return true;
}

/** @brief Emit a typed insertion or extraction without any alias to the queue. */
bool mcSyncOperation(Buf *out, MirModule *m, const char **types, MirInst *i,
                          const MirStorage *storage, bool checked, const char *path, int line) {
    const char *type = types[i->typeId];
    if (i->opcode == MIR_ALLOC) {
        const char *arena = mcArenaOperands(m, storage->operands[i->uid]);
        MirTypeId item = mirHandleElement(m, i->data.payload, MIR_ROLE_SHARED);
        if (item) {
            if (!types[item] || !arena || !type) return false;
            bufPrintf(out, "    %s v%zu = shared_new(%s, sizeof(%s), ", type, i->uid, arena, types[item]);
            mirCString(out, path);
            bufPrintf(out, ", %d); (void)v%zu;\n", line, i->uid);
            return true;
        }
        item = mirHandleElement(m, i->data.payload, MIR_ROLE_CHANNEL);
        if (!item || !types[item] || !arena || !type) return false;
        const char *drop = (mirValueObligations(m, item).effective & MIR_VALUE_RELEASE) ?
                           arenaPrintf(m->arena, "drop_element%zu", item) : "NULL";
        bufPrintf(out, "    %s v%zu = channel_new(%s, v%zu, sizeof(%s), %s, ",
                  type, i->uid, arena, mcInput(i, 0)->uid, types[item], drop);
        mirCString(out, path);
        bufPrintf(out, ", %d); (void)v%zu;\n", line, i->uid);
        return true;
    }
    if (i->data.sync >= MIR_PUBLISH) return sharedOperation(out, m, types, i, checked, path, line);
    const MirInst *self = mcInput(i, 0);
    MirTypeId owner = mirType(m, self->typeId)->element;
    const MirRecord *r = mirRecord(m, owner);
    size_t slot = mirFieldIndex(r, "$state");
    MirTypeId item = mirHandleElement(m, owner, MIR_ROLE_CHANNEL);
    if (slot == SIZE_MAX || !item || !types[item] || !type) return false;
    const char *c = arenaPrintf(m->arena, "chan%zu", i->uid);
    bufPrintf(out, "    Channel *%s = (Channel *)v%zu->m%zu;\n", c, self->uid, slot);
    if (checked) {
        bufPrintf(out, "    if (!%s", c);
        mcEmitTrap(out, path, line, "empty channel handle");
    }
    switch (i->data.sync) {
    case MIR_SEND:
        /* Materialize at the formal width before copying into the ring. */
        bufPrintf(out, "    %s message%zu = v%zu;\n    bool v%zu = channel_send(%s, &message%zu, ",
                  types[item], i->uid, mcInput(i, 1)->uid, i->uid, c, i->uid);
        mirCString(out, path);
        bufPrintf(out, ", %d);\n", line);
        break;
    case MIR_RECV: case MIR_TRY_RECV: {
        const MirEnum *e = mirEnum(m, i->typeId);
        size_t some = mirVariantIndex(e, "some"), none = mirVariantIndex(e, "none");
        bufPrintf(out, "    %s v%zu = {0};\n"
                       "    v%zu.tag = channel_recv(%s, &v%zu.data.v%zu.f0, %s) ? %zuU : %zuU;\n",
                  type, i->uid, i->uid, c, i->uid, some, i->data.sync == MIR_RECV ? "true" : "false", some, none);
        break;
    }
    case MIR_CLOSE:
        bufPrintf(out, "    channel_close(%s);\n", c);
        return true;
    case MIR_DESCRIPTOR:
        bufPrintf(out, "    int64_t v%zu = channel_fd(%s);\n", i->uid, c);
        break;
    default: return false;
    }
    bufPrintf(out, "    (void)v%zu;\n", i->uid);
    return true;
}
