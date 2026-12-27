/** @file Error-only spelling suggestions. Never resolve or instantiate new types here. */
#include "check_internal.h"
#include "plan.h"
#include <string.h>

/** @brief Retain a spelling candidate only if its known type matches the expected type. */
static void consider(DiagChoice *pick, const char *name, Type *type, Type *want) {
    if (!type || ttIsError(type) || (want && !ttEquals(type, want))) return;
    diagChoose(pick, name);
}

/** @brief Search for visible live bindings one edit away, skipping shadowed or consumed names. */
static void bindings(Checker *c, DiagChoice *pick, Vec *syms, const char *bad, Type *want) {
    for (size_t i = syms->len; i-- && !pick->ambiguous;) {
        Sym *s = *(Sym **)vecAt(syms, i);
        if (s->movedLine || s->droppedLine || !diagOneEdit(bad, s->name) || lookup(c, s->name) != s) continue;
        if (s->moduleSlot && s->moduleSlot->modName != (c->curFunc ? c->curFunc->modName : NULL)) continue;
        consider(pick, s->name, s->type, want);
    }
}

/** @brief Add a fix to a single fresh diagnostic when one compatible spelling is unambiguous. */
void ckSuggest(Checker *c, int before, Expr *e, const char *bad, StructDef *sd, Type *want) {
    Ctx *ctx = c->ctx;
    if (ctx->diagCount != before + 1 || !bad || strlen(bad) < 3) return;
    DiagChoice pick = {0};
    const char *home = c->curFunc ? c->curFunc->modName : NULL;
    if (e->kind == EX_IDENT) {
        for (size_t i = c->scopes.len; i-- && !pick.ambiguous;) {
            Scope *scope = *(Scope **)vecAt(&c->scopes, i);
            bindings(c, &pick, &scope->syms, bad, want);
        }
        bindings(c, &pick, &c->globals, bad, want);
    } else if (e->kind == EX_FIELD) {
        for (size_t i = 0; i < sd->fields.len && !pick.ambiguous; i++) {
            FieldDef *f = *(FieldDef **)vecAt(&sd->fields, i);
            if ((!f->isPrivate || sd->modName == home) && diagOneEdit(bad, f->name))
                consider(&pick, f->name, f->type, want);
        }
    } else {
        bool method = e->kind == EX_METHOD;
        if (method && !sd) return;
        Vec *funcs = method ? &sd->methods : &c->m->funcs;
        Vec *args = method ? &e->u.method.args : &e->u.call.args;
        size_t argc = args->len;
        if (!method) {
            const char *output[] = {"print", "println"};
            for (size_t i = 0; i < 2; i++)
                if (diagOneEdit(bad, output[i]) && !lookup(c, output[i]) && !findFunc(c, output[i]))
                    consider(&pick, output[i], ttVoid(c->tt), want);
        }
        for (size_t i = 0; i < funcs->len && !pick.ambiguous; i++) {
            FuncDef *f = *(FuncDef **)vecAt(funcs, i);
            if (!diagOneEdit(bad, f->name) || planTemplate(f) || f->params.len < (size_t)method ||
                (f->isPrivate && f->modName != home)) continue;
            if (!method && (f->owner || f->modName != home || lookup(c, f->name) || findFunc(c, f->name) != f)) continue;
            if (argc < ckMinArgsFor(f, method) || argc > f->params.len - method) continue;
            /* Only use already checked operands. Inference, borrowing and
             * coercions belong to a fresh check of the proposed edit. */
            size_t j = 0;
            for (; j < argc; j++) {
                Type *got = (*(Expr **)vecAt(args, j))->type;
                Type *param = (*(Param **)vecAt(&f->params, j + method))->type;
                if (!got || !param || ttIsError(got) || !ttEquals(got, param)) break;
            }
            if (j == argc) consider(&pick, f->name, f->ret ? f->ret : ttVoid(c->tt), want);
        }
    }
    diagSuggest(ctx, before, bad, pick);
}
