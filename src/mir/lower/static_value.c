#include "checked_mir.h"
#include "constfold.h"
#include "plan.h"
#include <string.h>

/** @brief Convert a checked initializer to its target representation exactly once. */
const char *mirFoldStatic(MirModule *m, MirTypeId id, Expr *init, MirConstant *out,
                          MirStaticTarget target, void *context) {
    *out = (MirConstant){0};
    if (!init || init->kind == EX_NULL) return NULL;
    const MirType *type = mirType(m, id);
    Arena *arena = m->arena;
    if (!type) return "missing static type";
    if (type->kind == MT_FUNCTION && init->kind == EX_IDENT) {
        const MirDecl *d = target(context, init);
        if (!d) return "missing callback target";
        *out = (MirConstant){.kind = MC_FUNCTION, .function = d->id + 1};
        return NULL;
    }
    if (type->kind == MT_BYTES && !type->writable && init->kind == EX_STR) {
        out->kind = MC_STRING;
        out->string = init->u.str.text;
        return NULL;
    }
    if (type->kind == MT_ARRAY && init->kind == EX_ARRAYLIT) {
        Vec *values = &init->u.arraylit.elems;
        if (values->len > (size_t)type->length) return "excess array elements";
        if (values->len < (size_t)type->length &&
            (mirValueObligations(m, type->element).effective & MIR_VALUE_EMPTY))
            return "nonconstant array element default";
        MirConstant *children = arenaAllocZero(arena, values->len * sizeof *children);
        *out = (MirConstant){.kind = MC_ARRAY, .childCount = values->len, .children = children};
        for (size_t k = 0; k < values->len; k++) {
            const char *error = mirFoldStatic(m, type->element, *(Expr **)vecAt(values, k), children + k, target, context);
            if (error) return error;
        }
        return NULL;
    }
    if (type->kind == MT_RECORD && init->kind == EX_STRUCTLIT) {
        const MirRecord *layout = mirRecord(m, id);
        if (!layout) return "missing record layout";
        MirConstant *children = arenaAllocZero(arena, layout->count * sizeof *children);
        *out = (MirConstant){.kind = MC_FIELDS, .childCount = layout->count, .children = children};
        for (size_t k = 0; k < init->u.lit.inits.len; k++) {
            FieldInit *field = *(FieldInit **)vecAt(&init->u.lit.inits, k);
            size_t idx = mirFieldIndex(layout, field->name);
            if (idx >= layout->count) return "unknown static field";
            const char *error = mirFoldStatic(m, layout->fields[idx].type, field->value, children + idx, target, context);
            if (error) return error;
        }
        return NULL;
    }
    if (type->kind == MT_ENUM && init->kind == EX_ENUMVAL) {
        const MirEnum *layout = mirEnum(m, id);
        size_t tag = layout ? mirVariantIndex(layout, init->u.enumval.variant) : SIZE_MAX;
        Vec *args = &init->u.enumval.args;
        if (tag == SIZE_MAX || layout->variants[tag].count != args->len) return "invalid static variant";
        MirConstant *children = arenaAllocZero(arena, args->len * sizeof *children);
        *out = (MirConstant){.kind = MC_VARIANT, .tag = tag, .childCount = args->len, .children = children};
        for (size_t k = 0; k < args->len; k++) {
            const char *error = mirFoldStatic(m, layout->variants[tag].payloadTypes[k],
                                              *(Expr **)vecAt(args, k), children + k, target, context);
            if (error) return error;
        }
        return NULL;
    }
    if (type->kind != MT_BUILTIN) return "unsupported static data";
    out->kind = MC_BITS;
    int width;
    bool sign;
    if (cxIntTypeName(type->name, &width, &sign)) {
        CxFold f = planFoldInteger(arena, init);
        if (f.status != CXF_OK) return f.why ? f.why : "unsupported integer constant";
        out->bits = cxNormalizeValue(f.value.v, width, sign);
        return NULL;
    }
    long double v;
    CxFoldEnv env = planStaticEnv(arena);
    const char *error = cxStaticNumber(&env, init, &v);
    if (error) return error;
    if (!strcmp(type->name, "bool")) out->bits = !!v;
    else {
        out->kind = MC_REAL;
        out->real = !strcmp(type->name, "f32") ? (float)v : (double)v;
    }
    return NULL;
}
