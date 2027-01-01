#include "emit_internal.h"

/* Only authorized ABI fragments reach here. Replace a closed vocabulary of
 * type, placement and operand slots. Source expressions never enter this
 * stream. Source paths go through the normal C string encoder. */
bool mcProviderOperation(Buf *out, MirModule *m, const char **types, MirInst *i,
                         const MirStorage *storage, bool checked, const char *path, int line) {
    const ProviderMethod *method;
    MirTypeId owner;
    const MirInst *self = NULL, *arg = NULL;
    if (i->opcode == MIR_ALLOC) {
        owner = i->data.payload;
        const MirRecord *r = mirRecord(m, owner);
        if (!r || !storage) return false;
        method = providerMethod(providerHook(r->role, PH_CREATE));
        if (i->inputs.len) arg = mcInput(i, 0);
    } else {
        method = providerMethod(i->data.provider);
        self = mcInput(i, 0);
        if (!method) return false;
        owner = (method->hook == PH_COMPLETE || method->hook == PH_POLL) ? self->typeId : mirType(m, self->typeId)->element;
        if (i->inputs.len > 1) arg = mcInput(i, 1);
    }
    if (!method || !method->code || !types[i->typeId]) return false;
    MirTypeId item = mirHandleElement(m, owner, method->role);
    if (!item || !types[item]) return false;
    for (const char *p = method->code; *p;) {
        const char *mark = strchr(p, '@');
        if (!mark) { bufPuts(out, p); break; }
        bufPutn(out, p, (size_t)(mark - p));
        p = ++mark;
        while (*p >= 'a' && *p <= 'z') ++p;
#define SLOT(name) ((size_t)(p - mark) == sizeof(name)-1 && !memcmp(mark, name, sizeof(name)-1))
        if (SLOT("checked")) {
            if (!checked) {
                p = strstr(p, "@end");
                if (!p) return false;
                p += 4;
            }
        } else if (SLOT("end")) continue;
        else if (SLOT("suffix")) bufPuts(out, checked ? "" : "_unchecked");
        else if (SLOT("once")) {
            bool single = (mirValueObligations(m, i->typeId).effective & MIR_VALUE_RESOURCE) != 0;
            bufPuts(out, single ? "true" : "false");
        }
        else if (SLOT("prefix") || SLOT("state")) {
            /* The library supplies the standard spelling as the default.
             * Only a checked identifier can override it. */
            if (*p != '(') return false;
            const char *end = strchr(p, ')');
            if (!end || end == p + 1) return false;
            if (method->role->prefix)
                bufPrintf(out, "%s%s", method->role->prefix, SLOT("state") ? "_state" : "");
            else bufPutn(out, p + 1, (size_t)(end - p - 1));
            p = end + 1;
        }
        else if (SLOT("id")) bufPrintf(out, "%zu", i->uid);
        else if (SLOT("self") && self) bufPrintf(out, "%zu", self->uid);
        else if (SLOT("arg") && arg) bufPrintf(out, "%zu", arg->uid);
        else if (SLOT("out")) bufPuts(out, types[i->typeId]);
        else if (SLOT("item")) bufPuts(out, types[item]);
        else if (SLOT("loc")) {
            mirCString(out, path);
            bufPrintf(out, ", %d", line);
        } else if (SLOT("slot")) {
            size_t slot = mirFieldIndex(mirRecord(m, owner), "$state");
            if (slot == SIZE_MAX) return false;
            bufPrintf(out, "%zu", slot);
        } else if (SLOT("some") || SLOT("none")) {
            const MirEnum *e = mirEnum(m, i->typeId);
            if (!e) return false;
            size_t tag = mirVariantIndex(e, SLOT("some") ? "some" : "none");
            if (tag >= e->count) return false;
            bufPrintf(out, "%zu", tag);
        } else if (SLOT("arena") && !self) {
            const char *arena = mcArenaOperands(m, storage->operands[i->uid]);
            if (!arena) return false;
            bufPuts(out, arena);
        } else if (SLOT("drop")) {
            if (mirValueObligations(m, item).effective & MIR_VALUE_RELEASE)
                bufPrintf(out, "drop_element%zu", item);
            else bufPuts(out, "NULL");
        } else return false;
#undef SLOT
    }
    return true;
}
