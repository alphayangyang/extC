#ifndef EXTC_SEMANTIC_H
#define EXTC_SEMANTIC_H
#include "editor.h"
#include "ast.h"
struct Sym;
/** @brief Record a binding and its lexical scope at declaration time. */
void editorBinding(Ctx *, struct Sym *, SourceSpan, ExtcKind, Expr *, Stmt *);
/** @brief Observe the binding or member selected by expression checking. */
void editorExpression(Ctx *, Expr *);
/** @brief Publish the selected signature and source argument ranges. */
void editorCallee(Ctx *, Expr *, FuncDef *);
/** @brief Collect root and imported declarations for the current analysis. */
void editorDeclarations(Ctx *, Module *);
#endif
