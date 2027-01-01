/**
 * @file check_cbody.c
 * @brief The checker half of `inline_c`: where a C body may appear, and what its signature may say.
 *
 * `inline_c` gives one standard-library leaf function a body written in C: the signature, the
 * effects and every call site stay extC, and only the text between the braces is C. The point is
 * not to write more C -- it is to make the C the run time already contains visible to the compiler
 * that can check it. This file answers the three questions a C body raises while the program is
 * being checked.
 *
 *   1. Where may one be written? Standard-library files only. `-fallow-c` opens the door for the
 *      compiler fixtures, which is how the diagnostics below are exercised.
 *   2. What shape may it have? A free function that is not generic, not a coroutine, not a
 *      method, and not `@export`ed. The C symbol is `extc_` plus the name as written, and the
 *      name as written is the only name a hand-written body can spell.
 *   3. What may the signature be? One C word in, one C word out: the fixed-width scalars, `bool`,
 *      `ref T`, and -- in a parameter -- `slice<T>`, which the generator spells as the pair
 *      `T *name_data, int64_t name_len`. A return value cannot be a view: building one is an
 *      arena operation, and a C body has no arena.
 *
 * The body itself is not checked here. It is C, so the C compiler checks it:
 * `tools/check_inline_c.py` compiles every body as a translation unit of its own, which means a
 * body that does not build is a gate failure rather than a language diagnostic.
 */

#include "check_internal.h"

#include "plan.h"

#include <string.h>

/**
 * @brief Check one function that carries a C body.
 *
 * The reason a C body exists is that the runtime it serves is C, and that text is reviewed
 * together with the runtime. Everything else writes extC, or binds C with `extern!`; both keep
 * the whole body readable by the compiler.
 *
 * @param c  The checker; diagnostics go through its current `Ctx`.
 * @param f  The function carrying the C body.
 */
void checkCBodyDecl(Checker *c, FuncDef *f) {
    /* The declaration may come from a standard-library file while the entry file is the user
     * program, so the diagnostic has to be routed through the declaring file context -- the same
     * switch `checkFunc` makes before checking a body. */
    Ctx *savedCtx = c->ctx;
    if (f->ctx) c->ctx = f->ctx;
    const char *name = cBodyBaseName(f);
    if (!planIsStdlib(f) && !c->allowC)
        ckErrorAt(c, f->line, f->nameSpan,
                "A C body is text the compiler cannot read, so it lives where it is reviewed"
                " together with the runtime it serves. Anywhere else, write extC, or declare the"
                " C function with `extern!` and call it.",
                "a C body is only allowed in the standard library");
    if (f->owner)
        ckErrorAt(c, f->line, f->nameSpan,
                "A method symbol carries its type, and a hand-written body cannot spell that"
                " name. Write a free function and call it from the method.",
                "a C body cannot be a method");
    if (f->typeParams.len > 0)
        ckErrorAt(c, f->line, f->nameSpan,
                "One C text cannot serve every instantiation, and the body is written once."
                " Write a non-generic function with a C body, and make the generic one a thin"
                " extC wrapper around it.",
                "a C body cannot be generic");
    if (planIsCoro(f))
        ckErrorAt(c, f->line, f->nameSpan,
                "A coroutine is a frame the compiler lays out and resumes; a C body has no"
                " frame to save.",
                "a C body cannot be a coroutine");
    if (f->isExport)
        ckErrorAt(c, f->line, f->nameSpan,
                "An exported function becomes the body itself in that case, and the export"
                " surface is the extC signature; keep the two apart.",
                "a C body cannot be @exported");
    if (!f->ret)
        ckErrorAt(c, f->line, f->nameSpan,
                "A C body says everything about its result, so the declaration has to name the"
                " type; write `-> void` when it returns nothing.",
                "C body `%s` has no return type", name);
    else if (ttIsViewType(f->ret))
        ckErrorAt(c, f->line, f->nameSpan,
                "Building a view is an arena operation, and a C body is handed no arena. Return"
                " `ref T` and a length, or write the wrapper in extC.",
                "a C body cannot use the caller arena");
    else if (!ttCBodySigType(f->ret, false))
        ckErrorAt(c, f->line, f->nameSpan,
                "A C body signature may use the fixed-width scalars, `bool`, `ref T`, and in a"
                " parameter `slice<T>`. An aggregate by value would have to name a generated"
                " typedef that does not exist yet where the body sits.",
                "C body return type `%s` cannot be written in C", typeStr(c, f->ret));
    for (size_t i = 0; i < f->params.len; i++) {
        Param *p = *(Param **)vecAt(&f->params, i);
        if (ttCBodySigType(p->type, true)) continue;
        ckErrorAt(c, p->line, p->nameSpan,
                "The generator writes one C parameter per scalar or reference, and two"
                " parameters (data and length) for a view. A struct by value is refused because"
                " the body declaration is read before the generated types exist.",
                "C body argument %zu has type `%s`, which cannot be written in C", i + 1,
                typeStr(c, p->type));
    }
    c->ctx = savedCtx;
}

/**
 * @brief Check the C bodies of a whole module against each other.
 *
 * Two checks need the whole module to be visible: the C symbol a body is emitted under is not
 * mangled, so two bodies that share a name would collide, and a file-level block has to obey the
 * same standard-library rule as a function body.
 *
 * @param c  The checker; `allowC` says whether the fixture escape hatch is open.
 * @param m  The module, with the loaded units already merged into it.
 */
void checkCBodies(Checker *c, Module *m) {
    for (size_t i = 0; i < m->funcs.len; i++) {
        FuncDef *f = *(FuncDef **)vecAt(&m->funcs, i);
        if (!f->cBody) continue;
        for (size_t j = 0; j < i; j++) {
            FuncDef *o = *(FuncDef **)vecAt(&m->funcs, j);
            if (!o->cBody) continue;
            if (strcmp(cBodyBaseName(o), cBodyBaseName(f)) != 0) continue;
            Ctx *savedCtx = c->ctx;
            if (f->ctx) c->ctx = f->ctx;
            ckErrorAt(c, f->line, f->nameSpan,
                    "A C body is emitted under `extc_` plus the name as written; the module part"
                    " is not added, because the body cannot know it. Two bodies with the same"
                    " name therefore name one C function.",
                    "two C bodies are both called `extc_%s`", cBodyBaseName(f));
            c->ctx = savedCtx;
            break;
        }
    }
    for (size_t i = 0; i < m->cprologues.len; i++) {
        CBodyDecl *d = *(CBodyDecl **)vecAt(&m->cprologues, i);
        if (d->fromStdlib || c->allowC) continue;
        Ctx *savedCtx = c->ctx;
        if (d->ctx) c->ctx = d->ctx;
        ckErrorAt(c, d->line, d->keyword,
                "A file-level C block is text the compiler cannot read, so it lives where it is"
                " reviewed together with the runtime it serves. Anywhere else, bind the C"
                " function with `extern!` instead.",
                "a C body is only allowed in the standard library");
        c->ctx = savedCtx;
    }
}
