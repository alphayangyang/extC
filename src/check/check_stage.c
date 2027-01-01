/* Staged functions use the same declaration and signature cache as ordinary
 * generics. Their bodies need distinct trees because selection can change
 * which source statements are present, and the type of a projected place. */
#include "check_internal.h"
#include "constfold.h"
#include "lexer.h"
#include "parser.h"
#include "typelayer.h"
#include "plan.h"
#include <string.h>

typedef struct Descriptor {
    enum { FIELD, VARIANT, PAYLOAD, TYPE_ARGUMENT } kind;
    const char *name;
    Type *owner;
    Type *item;
    int line;
    size_t order;
    Variant *variant;
    MatchArm *arm; /* present only when this variant was selected by an ordinary match */
} Descriptor;

typedef struct Cursor {
    const char *key;
    Descriptor value;
    bool integer;
    int64_t number;
    size_t scope;
    struct Cursor *parent;
} Cursor;

typedef struct {
    Checker *checker;
    FuncDef *fn;
    FuncDef *source;
    Vec *choices; /* one type recipe per return in a type procedure */
    Vec locals; /* run-time names shadow erased arguments only within their scope */
    Stmt *iterating; /* currently expanded iteration body */
    Cursor *cursor;
    void *queries;
    size_t expansions, nextArm;
    bool testing, preview;
    AstExpansion expansion;
} Stage;

/** @brief A generic argument is a concrete type or an erased scalar value. */
static Type *stageArgument(Stage *s, const char *name) {
    if (!name) return NULL;
    Vec *params = funcTParams(s->source);
    for (size_t k = 0; params && k < params->len && k < s->fn->targs.len; k++)
        if (!strcmp(name, *(const char **)vecAt(params, k)))
            return *(Type **)vecAt(&s->fn->targs, k);
    return NULL;
}

static Cursor *bindingFor(Stage *s, const char *name);
static Descriptor *cursorFor(Stage *s, const char *name);

/** @brief Query the type of one descriptor only after its shape is selected. */
static Type *itemType(Stage *s, Descriptor *d) {
    if (!d->item || d->kind == TYPE_ARGUMENT) return d->item;
    return ttQueryMember(s->checker->tt, s->checker->ctx, d->owner, d->item, d->line);
}

/** @brief Project a single nominal layer using the template's authority.
 * The result is a resolved type identity. Never skip a private parent. */
static Type *representationType(Stage *s, Type *t, int line) {
    Checker *c = s->checker;
    if (!t || (!t->scalarBase && !(t->sdef && t->sdef->derived))) {
        ckError(c, line, NULL, "representation requires a derived type");
        return ttError(c->tt);
    }
    if (!ckConcreteUse(c, t, s->fn->modName, line, DERIVE_UNPACK)) return ttError(c->tt);
    if (t->scalarBase) return t->scalarParent;
    FieldDef *f = *(FieldDef **)vecAt(&t->sdef->fields, 0);
    return ttQueryMember(c->tt, c->ctx, t, f->type, f->line);
}

/** @brief Keep generated signatures, local annotations and type arguments in agreement. */
static Type *elementOf(Type *t) {
    if (!t) return NULL;
    if (t->kind == TY_REF || t->kind == TY_ARRAY) return t->inner;
    if (ttIsViewType(t) || (ttIsTuple(t) && t->targs.len == 1))
        return *(Type **)vecAt(&t->targs, 0);
    return NULL;
}

/** @brief Signature projections are one-argument type applications. Resolve
 * only after substitution and always in the generator's lexical module. */
Type *ckSignatureProjection(Checker *seed, Type *use) {
    FuncDef *owner = use->projectionOwner;
    Checker c = *seed;
    if (owner->ctx) c.ctx = owner->ctx;
    Type *t = *(Type **)vecAt(&use->targs, 0);
    if (!strcmp(use->projection, "representation"))
        return representationType(&(Stage){.checker = &c, .fn = owner}, t, use->applicationLine);
    Type *element = elementOf(t);
    if (element) return element;
    ckErrorAt(&c, use->applicationLine, use->nameSpan, NULL, "%s has no element type", typeStr(&c, t));
    return ttError(c.tt);
}

/** @brief Select a type from known metadata with no name reconstruction. */
static Type *projectType(Stage *s, Type *t) {
    Descriptor *d = cursorFor(s, t->name);
    if (d && !strcmp(t->projection, "type") && d->item) return itemType(s, d);
    if (d && !strcmp(t->projection, "owner")) return d->owner;
    Type *base = stageArgument(s, t->name);
    if (base && !strcmp(t->projection, "representation"))
        return representationType(s, base, s->fn->line);
    if (base && !strcmp(t->projection, "element")) {
        Type *element = elementOf(base);
        if (element) return element;
    }
    ckError(s->checker, s->fn->line, NULL, "invalid type projection %s.%s", t->name, t->projection);
    return ttError(s->checker->tt);
}

/** @brief Substitute names before checking annotations in the concrete body. */
static Type *stageType(void *ctx, Type *t) {
    Stage *s = ctx;
    Checker *c = s->checker;
    if (t->projection) return projectType(s, t);
    if (t->applicationLine) return NULL;
    if (t->kind == TY_ARRAY && t->param && t->asize < 0) {
        Cursor *it = bindingFor(s, t->param);
        Type *arg = it && it->integer ? ttValueArg(c->tt, c->tI64, it->number) : stageArgument(s, t->param);
        if (!arg) return NULL;
        if (arg->kind != TY_VALUE || !ttIs(arg->inner, "i64") || arg->number <= 0) {
            ckError(c, s->fn->line, NULL, "array length %s must be a positive i64", t->param);
            return ttError(c->tt);
        }
        return typeArray(c->arena, arg->number, astExpandType(&s->expansion, t->inner));
    }
    if (t->kind == TY_UNRESOLVED && !t->targs.len) return stageArgument(s, t->name);
    if (t->kind == TY_PARAM) return stageArgument(s, t->param);
    return NULL;
}

/** @brief A descriptor is visible only inside its expansion and cannot be forged
 * by an ordinary variable or a spelling imported from elsewhere. */
static Cursor *bindingFor(Stage *s, const char *name) {
    for (Cursor *it = s->cursor; it; it = it->parent) {
        if (strcmp(it->key, name)) continue;
        for (size_t j = it->scope; j < s->locals.len; j++)
            if (!strcmp(*(const char **)vecAt(&s->locals, j), name)) return NULL;
        return it;
    }
    return NULL;
}

/** @brief Integer bindings have no descriptor fields or type projections. */
static Descriptor *cursorFor(Stage *s, const char *name) {
    Cursor *it = bindingFor(s, name);
    return it && !it->integer ? &it->value : NULL;
}

/** @brief Fetch an already selected descriptor from a query operand. */
static Descriptor *descriptor(Stage *s, Expr *e) {
    return e && e->kind == EX_IDENT ? cursorFor(s, e->u.ident.name) : NULL;
}

/** @brief Resolve identities only. The name used for display is never a type key. */
static Type *queryType(Stage *s, Expr *e) {
    if (!e) return NULL;
    if (e->kind == EX_IDENT) {
        if (e->typeArg)
            return ttResolve(s->checker->tt, s->checker->ctx, astExpandType(&s->expansion, e->typeArg),
                             e->line, NULL);
        const char *name = e->u.ident.name;
        for (size_t j = 0; j < s->locals.len; j++)
            if (!strcmp(name, *(const char **)vecAt(&s->locals, j))) return NULL;
        if (bindingFor(s, name)) return NULL;
        Type *t = stageArgument(s, name);
        if (t) return t->kind == TY_VALUE ? NULL : t;
        TypeTable *tt = s->checker->tt;
        t = ttFromName(tt, name);
        if (!t || (!t->targs.len && ((t->sdef && t->sdef->typeParams.len) ||
                                     (t->edef && t->edef->typeParams.len)))) return NULL;
        if (t->sdef && t->sdef->isPrivate && t->sdef->modName != s->fn->modName) return NULL;
        if (t->edef && t->edef->isPrivate && t->edef->modName != s->fn->modName) return NULL;
        if (s->fn->modName && t->sdef && !t->sdef->modName && !t->sdef->reserved) return NULL;
        return t;
    }
    if (e->kind != EX_FIELD || e->projectedMember) return NULL;
    const char *key = e->u.field.name;
    Descriptor *d = descriptor(s, e->u.field.obj);
    if (d && !strcmp(key, "type")) return itemType(s, d);
    if (d && !strcmp(key, "owner")) return d->owner;
    if (!strcmp(key, "representation")) {
        Type *base = queryType(s, e->u.field.obj);
        if (base) return representationType(s, base, e->line);
    }
    if (!strcmp(key, "element")) return elementOf(queryType(s, e->u.field.obj));
    return NULL;
}

/** @brief Distinguish semantic type families independently of their C representation. */
static const char *family(Type *t) {
    if (t->scalarBase || (t->sdef && t->sdef->derived)) return "derived";
    if (ttIsViewType(t)) return "view";
    if (ttIsTuple(t)) return "tuple";
    if (t->kind == TY_STRUCT || t->kind == TY_GENERIC) return "struct";
    if (t->kind == TY_ENUM) return "enum";
    if (t->kind == TY_REF) return "ref";
    if (t->kind == TY_ARRAY) return "array";
    if (t->kind == TY_FN) return "fn";
    if (t->kind == TY_ANY) return "any";
    if (t->kind == TY_DYN) return "dyn";
    if (t->kind == TY_NEVER) return "never";
    if (t->kind == TY_VOID) return "void";
    if (ttIs(t, "bool")) return "bool";
    if (ttIsInteger(t)) return "int";
    if (ttIsFloat(t)) return "float";
    return "opaque";
}

/** @brief Keep the storage key for projection and offset lookup, but
 * expose one-based positions to metadata consumers. */
static const char *descriptorName(Descriptor *d) {
    return d->kind == FIELD && ttIsTuple(d->owner) ? d->name + 1 : d->name;
}

static bool staticNames(void *ctx, Expr *e);

/** @brief Use the intersection of definition and caller visibility. The
 * position in a reply is never a raw index into a compiler declaration. */
static bool selectedFields(Stage *s, Expr *e, Vec *out) {
    Checker *c = s->checker;
    Expr *callee = e->u.call.callee;
    if (!callee || callee->kind != EX_IDENT || !ckHasFieldSelection(c, callee->u.ident.name)) return false;
    Type *app = typeNamed(c->arena, callee->u.ident.name);
    app->applicationLine = e->line;
    vecInit(&app->targs, c->arena, sizeof(Type *));
    for (size_t i = 0; i < e->u.call.args.len; i++) {
        Expr *arg = astExpandExpr(&s->expansion, *(Expr **)vecAt(&e->u.call.args, i));
        if (!staticNames(s, arg)) return false;
        Type *t = ckTypeArgument(c, arg, true);
        if (!t || ttIsError(t)) return false;
        *(Type **)vecPush(&app->targs) = t;
    }
    Type *owner;
    Vec selected;
    if (!ckSelectedFields(c, app, s->fn->modName, &owner, &selected)) return false;
    vecInit(out, c->arena, sizeof(Descriptor));
    for (size_t i = 0; i < selected.len; ++i) {
        SelectedField *selectedField = vecAt(&selected, i);
        FieldDef *fd = selectedField->field;
        *(Descriptor *)vecPush(out) = (Descriptor){.kind = FIELD, .name = fd->name, .line = fd->line,
            .owner = owner, .item = fd->type, .order = selectedField->order};
    }
    return true;
}

/** @brief Return the ordered set of members visible from the defining function.
 * The result is data, with concrete types substituted before it can be consumed. */
static bool queryList(Stage *s, Expr *e, Vec *out) {
    if (e && e->kind == EX_CALL) return selectedFields(s, e, out);
    if (!e || e->kind != EX_FIELD || e->projectedMember) return false;
    Checker *c = s->checker;
    vecInit(out, c->arena, sizeof(Descriptor));
    const char *key = e->u.field.name;
    Expr *base = e->u.field.obj;
    Descriptor *parent = descriptor(s, base);
    if (parent && parent->kind == VARIANT && !strcmp(key, "payloads")) {
        Type *t = parent->owner;
        Variant *v = parent->variant;
        for (size_t k = 0; k < v->types.len; k++) {
            Type *item = *(Type **)vecAt(&v->types, k);
            *(Descriptor *)vecPush(out) = (Descriptor){.kind = PAYLOAD, .name = arenaPrintf(c->arena, "%zu", k),
                .owner = t, .order = k, .item = item, .variant = v, .line = v->line, .arm = parent->arm};
        }
        return true;
    }
    Type *t = queryType(s, base);
    if (!t) return false;
    if (t->forming) {
        ckError(c, e->line, NULL, "cyclic type dependency while querying members");
        return false;
    }
    if (!strcmp(key, "fields") && t->sdef && !t->sdef->derived && !ttIsViewType(t)) {
        StructDef *sd = t->sdef;
        for (size_t j = 0; j < sd->fields.len; j++) {
            FieldDef *fd = *(FieldDef **)vecAt(&sd->fields, j);
            if (fd->isPrivate && sd->modName != s->fn->modName) continue;
            Type *item = fd->type;
            size_t order = out->len;
            *(Descriptor *)vecPush(out) = (Descriptor){.kind = FIELD, .name = fd->name,
                .owner = t, .item = item, .order = order, .line = fd->line};
        }
        return true;
    }
    if (!strcmp(key, "variants") && t->edef) {
        for (size_t j = 0; j < t->edef->variants.len; j++) {
            Variant *v = *(Variant **)vecAt(&t->edef->variants, j);
            *(Descriptor *)vecPush(out) = (Descriptor){.kind = VARIANT, .name = v->name,
                .owner = t, .order = j, .variant = v};
        }
        return true;
    }
    if (!strcmp(key, "arguments")) {
        for (size_t j = 0; j < t->targs.len; j++) {
            Type *item = *(Type **)vecAt(&t->targs, j);
            *(Descriptor *)vecPush(out) = (Descriptor){.kind = TYPE_ARGUMENT, .item = item,
                .name = typeStr(c, item), .owner = t, .order = j};
        }
        return true;
    }
    return false;
}

/** @brief A capability describes type-level availability. A use still has to
 * satisfy the ordinary location, permission and lifetime checks. */
static Expr *capability(Stage *s, Type *t, const char *key, int line) {
    Checker *c = s->checker;
    CapabilityAnswer answer = ckTypeCapability(c->tt, c->ctx, &s->queries, t, key);
    if (answer == CAP_UNKNOWN)
        ckError(c, line, NULL, "unknown type capability %s", key);
    else if (answer == CAP_UNRESOLVED)
        ckError(c, line, NULL, "no type-level evidence for %s.%s", typeStr(c, t), key);
    return exprBoolNew(c->arena, answer == CAP_YES, line);
}

/** @brief The target compiler is queried lazily, once per concrete type in this
 * compilation. Querying size and then every offset uses the same result. */
static Expr *layoutQuery(Stage *s, Type *t, int line, bool alignment, const char *field) {
    Checker *c = s->checker;
    TypeTable *tt = c->tt;
    DataLayout *result = tt->layouts;
    while (result && !ttEquals(result->subject, t)) result = result->next;
    if (!result && tt->measure && !t->forming && !ttHasParam(t)) {
        result = arenaAllocZero(tt->arena, sizeof *result);
        result->subject = t;
        result->next = tt->layouts;
        tt->layouts = result; /* a dependency on this unfinished query must fail */
        if (!ttFiniteShape(tt, c->ctx, t, line) || !tt->measure(tt, c->ctx, result)) result = NULL;
    }
    if (result && result->size) {
        if (!field) return exprStaticInt(c->arena, alignment ? result->alignment : result->size, line);
        for (size_t i = 0; i < result->count; ++i)
            if (!strcmp(result->fields[i], field))
                return exprStaticInt(c->arena, result->offsets[i], line);
    }
    if (!c->ctx->hasError)
        ckError(c, line, "Use a closed data type with a fixed representation and a working target CC.",
                "cannot determine target layout of %s", typeStr(c, t));
    return exprStaticInt(c->arena, 0, line);
}

/** @brief Literal syntax is retained for diagnostics. The value seen by a staged
 * condition must have exactly the bytes that the runtime and match see. */
static size_t stageBytes(Checker *c, const char *text, const unsigned char **data) {
    if (!strchr(text, '\\')) {
        *data = (const unsigned char *)text;
        return strlen(text);
    }
    unsigned char *bytes = arenaAlloc(c->arena, strlen(text) + 1);
    *data = bytes;
    return lexStringBytes(c->ctx, text, bytes);
}

/** @brief Compare decoded bytes, including zeroes after a common prefix. */
static bool stageEqual(Checker *c, const char *a, const char *b) {
    if (!strcmp(a, b)) return true;
    const unsigned char *x, *y;
    size_t n = stageBytes(c, a, &x);
    return n == stageBytes(c, b, &y) && !memcmp(x, y, n);
}

/** @brief Resolve one read-only descriptor query or materialize a typed place.
 * Ordinary fields pass through untouched. */
static Expr *queryField(Stage *s, Expr *e) {
    Checker *c = s->checker;
    Expr *base = e->u.field.obj;
    const char *key = e->u.field.name;
    int line = e->line;
    if (e->projectedMember) {
        Descriptor *d = cursorFor(s, key);
        if (!d || d->kind != FIELD) {
            ckError(c, line, NULL, "projection requires an active reflected field, found %s", key);
            return exprIntNew(c->arena, 0, line);
        }
        if (s->source->packName && base->kind == EX_IDENT &&
            !strcmp(base->u.ident.name, s->source->packName)) {
            if (!ttEquals(d->owner, stageArgument(s, s->source->packShape))) {
                ckError(c, line, NULL, "descriptor does not belong to this pack");
                return exprIntNew(c->arena, 0, line);
            }
            return exprIdent(c->arena, arenaPrintf(c->arena, "$pack%zu", d->order), line);
        }
        return exprProjectedMember(c->arena, e, astExpandExpr(&s->expansion, base), d->owner, d->name);
    }
    Descriptor *d = descriptor(s, base);
    if (d) {
        if (!strcmp(key, "value") && d->kind == PAYLOAD) {
            if (d->arm && d->order < d->arm->binds.len)
                return exprProjectedPayload(c->arena, e, *(const char **)vecAt(&d->arm->binds, d->order));
            ckErrorAt(c, line, e->span, NULL, "a payload value requires its generated match arm");
            return exprIntNew(c->arena, 0, line);
        }
        if (!strcmp(key, "name")) return exprStrNew(c->arena, descriptorName(d), line);
        if (!strcmp(key, "offset") && d->kind == FIELD)
            return layoutQuery(s, d->owner, line, false, d->name);
        if (!strcmp(key, "index")) return exprStaticInt(c->arena, (int64_t)d->order, line);
        if (!strcmp(key, "arity") && d->kind == VARIANT)
            return exprStaticInt(c->arena, (int64_t)d->variant->types.len, line);
        if (!strcmp(key, "type") && d->item) return exprTypeArg(c->arena, key, itemType(s, d), line);
        if (!strcmp(key, "owner")) return exprTypeArg(c->arena, key, d->owner, line);
        ckError(c, line, NULL, "invalid descriptor property %s", key);
        return exprIntNew(c->arena, 0, line);
    }
    if (!strcmp(key, "len") || !strcmp(key, "maxNameLen")) {
        if (s->testing && base->kind == EX_STR && !strcmp(key, "len")) {
            const unsigned char *data;
            return exprStaticInt(c->arena, (int64_t)stageBytes(c, base->u.str.text, &data), line);
        }
        Vec items;
        if (queryList(s, base, &items)) {
            size_t n = items.len;
            if (!strcmp(key, "maxNameLen")) {
                n = 0;
                for (size_t j = 0; j < items.len; ++j) {
                    size_t bytes = strlen(descriptorName(vecAt(&items, j)));
                    if (n < bytes) n = bytes;
                }
            }
            return exprStaticInt(c->arena, (int64_t)n, line);
        }
    }
    if (!strcmp(key, "complete") && base->kind == EX_FIELD && !base->projectedMember &&
        !strcmp(base->u.field.name, "fields")) {
        Type *owner = queryType(s, base->u.field.obj);
        Vec fields;
        if (owner && queryList(s, base, &fields))
            return exprBoolNew(c->arena, fields.len == owner->sdef->fields.len, line);
    }
    if (base->kind == EX_FIELD && !base->projectedMember && !strcmp(base->u.field.name, "caps")) {
        Type *t = queryType(s, base->u.field.obj);
        if (t) return capability(s, t, key, line);
    }
    Type *t = queryType(s, base);
    if (!t) return NULL;
    if (!strcmp(key, "size") || !strcmp(key, "align"))
        return layoutQuery(s, t, line, !strcmp(key, "align"), NULL);
    if (!strcmp(key, "kind")) return exprStrNew(c->arena, family(t), line);
    if (!strcmp(key, "name")) return exprStrNew(c->arena, typeStr(c, t), line);
    if (!strcmp(key, "len") && t->kind == TY_ARRAY) return exprStaticInt(c->arena, t->asize, line);
    if (!strcmp(key, "bits") && (ttIsInteger(t) || ttIsFloat(t))) {
        int bits = ttIsFloat(t) ? (ttIs(t, "f32") ? 32 : 64) : ttIntBits(t);
        return exprStaticInt(c->arena, bits, line);
    }
    if (!strcmp(key, "isScalar")) {
        if (!ckConcreteUse(c, t, s->fn->modName, line, DERIVE_UNPACK))
            return exprBoolNew(c->arena, false, line);
        return exprBoolNew(c->arena, t->kind == TY_BUILTIN, line);
    }
    if (!strcmp(key, "element") || !strcmp(key, "representation")) {
        Type *item = queryType(s, e);
        if (item) return exprTypeArg(c->arena, key, item, line);
    }
    if (!strcmp(key, "fields") || !strcmp(key, "variants") || !strcmp(key, "arguments") || !strcmp(key, "caps")) {
        ckError(c, line, NULL, "metadata %s cannot be used as a run-time value", key);
        return exprIntNew(c->arena, 0, line);
    }
    return NULL;
}

/** @brief Metadata comparisons are available to both native and staged conditions. */
static Expr *knownString(Stage *s, Expr *e) {
    if (e->kind == EX_STR) return e;
    if (e->kind != EX_FIELD || e->projectedMember ||
        (strcmp(e->u.field.name, "kind") && strcmp(e->u.field.name, "name"))) return NULL;
    Expr *v = queryField(s, e);
    return v && v->kind == EX_STR ? v : NULL;
}

/** @brief Fold an expanded constant index using the normal integer rules. */
static bool stageInteger(Stage *s, Expr *expanded, int64_t *out);

/** @brief Re-encode a literal without allowing a quote, NUL or following hex
 * digit to change a byte when the ordinary string emitter sees it. */
static Expr *byteLiteral(Checker *c, const unsigned char *bytes, size_t n, int line) {
    Buf out;
    bufInit(&out, c->arena);
    for (size_t i = 0; i < n; ++i) bufPrintf(&out, "\\x%02x", (unsigned)bytes[i]);
    return exprStrNew(c->arena, n ? bufCstr(&out) : "", line);
}

/** @brief Literal-only, non-overlapping split. No format syntax in the compiler. */
static Expr *byteQuery(Stage *s, Expr *e) {
    Checker *c = s->checker;
    Expr *base = e->u.method.recv;
    if (base->kind != EX_IDENT) return NULL;
    Type *t = stageArgument(s, base->u.ident.name);
    if (!t || t->kind != TY_VALUE || !t->staticBytes) return NULL;
    for (size_t i = 0; i < s->locals.len; ++i)
        if (!strcmp(*(const char **)vecAt(&s->locals, i), base->u.ident.name)) return NULL;
    const char *key = e->u.method.name;
    Vec *args = &e->u.method.args;
    if (!strcmp(key, "len") && !args->len) return exprStaticInt(c->arena, t->number, e->line);
    if (!strcmp(key, "staticConcat")) {
        Buf bytes;
        bufInit(&bytes, c->arena);
        bufPutn(&bytes, (const char *)t->staticBytes, (size_t)t->number);
        for (size_t i = 0; i < args->len; ++i) {
            Expr *part = astExpandExpr(&s->expansion, *(Expr **)vecAt(args, i));
            if (!part || part->kind != EX_STR) {
                ckError(c, e->line, NULL, "staticConcat requires compile-time byte strings");
                return exprStrNew(c->arena, "", e->line);
            }
            const unsigned char *data;
            size_t n = stageBytes(c, part->u.str.text, &data);
            bufPutn(&bytes, (const char *)data, n);
        }
        return byteLiteral(c, (const unsigned char *)bufCstr(&bytes), bytes.len, e->line);
    }
    bool count = !strcmp(key, "staticCount");
    if (!count && strcmp(key, "staticPart")) return NULL;
    Expr *sep = args->len ? *(Expr **)vecAt(args, 0) : NULL;
    int64_t pick = 0;
    if (!sep || sep->kind != EX_STR || !*sep->u.str.text || args->len != (count ? 1u : 2u) ||
        (!count && !stageInteger(s, astExpandExpr(&s->expansion, *(Expr **)vecAt(args, 1)), &pick))) {
        ckError(c, e->line, NULL, "expected a nonempty literal delimiter and static part index");
        return exprIntNew(c->arena, 0, e->line);
    }
    const unsigned char *delimiter;
    size_t m = stageBytes(c, sep->u.str.text, &delimiter);
    size_t start = 0, n = (size_t)t->number;
    int64_t index = 0;
    for (size_t i = 0; m && i + m <= n;) {
        if (memcmp(t->staticBytes + i, delimiter, m)) { ++i; continue; }
        if (!count && index == pick)
            return byteLiteral(c, t->staticBytes + start, i - start, e->line);
        ++index;
        start = i += m;
    }
    if (count) return exprStaticInt(c->arena, index, e->line);
    if (pick != index) ckError(c, e->line, NULL, "static part index out of bounds");
    return byteLiteral(c, t->staticBytes + start, n - start, e->line);
}

/** @brief Inspect a visible method name on a staged type parameter.
 * Keep signature, receiver and ownership checking at the ordinary call site. */
static Expr *methodQuery(Stage *s, Expr *e) {
    Expr *recv = e->u.method.recv;
    if (strcmp(e->u.method.name, "hasMethod") || recv->kind != EX_IDENT ||
        !stageArgument(s, recv->u.ident.name)) return NULL;
    Type *owner = queryType(s, recv);
    if (!owner) return NULL;
    Checker *c = s->checker;
    Vec *args = &e->u.method.args;
    Expr *key = args->len == 1 ? *(Expr **)vecAt(args, 0) : NULL;
    if (!key || key->kind != EX_STR || owner->forming) {
        ckError(c, e->line, NULL, "hasMethod requires a complete type and one literal method name");
        return exprBoolNew(c->arena, false, e->line);
    }
    const unsigned char *data;
    size_t n = stageBytes(c, key->u.str.text, &data);
    if (!n || memchr(data, 0, n)) return exprBoolNew(c->arena, false, e->line);
    FuncDef *method = findMethod(owner, arenaStrndup(c->arena, (const char *)data, n));
    bool visible = method && (!method->isPrivate || method->modName == s->fn->modName);
    return exprBoolNew(c->arena, visible, e->line);
}

/** @brief Resolve erased inputs while preserving a forwarded type until consumption. */
static Expr *stageValue(void *ctx, Expr *e) {
    if (e->kind == EX_METHOD) {
        Expr *method = methodQuery(ctx, e);
        if (method) return method;
        Expr *value = byteQuery(ctx, e);
        if (value) return value;
    }
    Stage *s = ctx;
    Checker *c = s->checker;
    if (!s->choices && e->kind == EX_CALL) {
        Descriptor *d = descriptor(s, e->u.call.callee);
        if (d && d->kind == VARIANT) {
            Vec args = astExpandArguments(&s->expansion, &e->u.call.args);
            Expr *v = exprNew(c->arena, EX_ASSOC, e->line);
            exprRetargetAssoc(c->arena, v, d->owner->name, NULL, d->variant->name, &args);
            exprBindOwner(v, d->owner);
            return v;
        }
    }
    if (e->kind == EX_BIN && !strcmp(e->u.bin.op, "in")) {
        Type *candidate = queryType(s, e->u.bin.left);
        Type *syntax = astExpandType(&s->expansion, e->u.bin.right->typeArg);
        if (!candidate || !syntax) ckError(c, e->line, NULL, "membership requires a compile-time type");
        bool in = candidate && syntax && ckTypeInSet(c, s->fn->modName, candidate, syntax, e->line);
        return exprBoolNew(c->arena, in, e->line);
    }
    if (e->kind == EX_BIN && (!strcmp(e->u.bin.op, "==") || !strcmp(e->u.bin.op, "!="))) {
        Type *x = queryType(s, e->u.bin.left), *y = queryType(s, e->u.bin.right);
        bool eq = !strcmp(e->u.bin.op, "==");
        if (x && y) return exprBoolNew(c->arena, ttEquals(x, y) == eq, e->line);
        if (s->choices) {
            Expr *a = knownString(s, e->u.bin.left), *b = knownString(s, e->u.bin.right);
            if (a && b) return exprBoolNew(c->arena, stageEqual(c, a->u.str.text, b->u.str.text) == eq, e->line);
        }
    }
    /* Only a closed structural query may bypass the staged call check.
     * Do not evaluate a user-defined len() during specialization. */
    if (e->kind == EX_METHOD && !e->u.method.args.len && !strcmp(e->u.method.name, "len")) {
        Expr *base = e->u.method.recv;
        if (s->testing && base->kind == EX_STR) {
            const unsigned char *data;
            return exprStaticInt(c->arena, (int64_t)stageBytes(c, base->u.str.text, &data), e->line);
        }
        Type *t = queryType(s, base);
        if (t && t->kind == TY_ARRAY) return exprStaticInt(c->arena, t->asize, e->line);
    }
    if (s->choices && (exprIsCallKind(e) || e->kind == EX_GENCALL ||
                       e->kind == EX_EXT || e->kind == EX_LAMBDA ||
                       e->kind == EX_DYN || e->kind == EX_NEW)) {
        ckError(c, e->line, NULL, "type procedures cannot call an unverified operation");
        return exprIntNew(c->arena, 0, e->line);
    }
    if (e->kind == EX_FIELD) return queryField(s, e);
    if (e->kind != EX_IDENT) return NULL;
    if (e->typeArg) return exprTypeArg(c->arena, e->u.ident.name, queryType(s, e), e->line);
    Cursor *it = bindingFor(s, e->u.ident.name);
    if (it) {
        if (it->integer) return exprStaticInt(c->arena, it->number, e->line);
        ckError(c, e->line, NULL, "a reflected descriptor cannot be used as a run-time value");
        return exprIntNew(c->arena, 0, e->line);
    }
    for (size_t j = s->locals.len; j; j--)
        if (!strcmp(*(const char **)vecAt(&s->locals, j - 1), e->u.ident.name)) return NULL;
    Type *arg = stageArgument(s, e->u.ident.name);
    if (!arg) {
        if (s->choices)
            ckError(c, e->line, NULL, "type procedures cannot read non-local value %s", e->u.ident.name);
        return NULL;
    }
    if (arg->kind == TY_VALUE && arg->staticBytes)
        return byteLiteral(c, arg->staticBytes, (size_t)arg->number, e->line);
    if (arg->kind == TY_VALUE)
        return ttIs(arg->inner, "bool") ? exprBoolNew(c->arena, !!arg->number, e->line) :
                                         exprStaticInt(c->arena, arg->number, e->line);
    return exprTypeArg(c->arena, e->u.ident.name, arg, e->line);
}

/** @brief Expanded values still belong to the template's lexical module.
 * Keep the original use site for diagnostics on indices and projections. */
static Expr *stageExpr(void *ctx, Expr *source) {
    return exprAtUse(stageValue(ctx, source), source);
}

/** @brief The ordinary function scope is not installed yet. Never let the
 * constant folder resolve a run-time local as a same-named global constant. */
static bool staticNames(void *ctx, Expr *e) {
    Stage *s = ctx;
    if (e->kind == EX_IDENT)
        for (size_t j = s->locals.len; j; j--)
            if (!strcmp(*(const char **)vecAt(&s->locals, j - 1), e->u.ident.name)) return false;
    return astWalkExprChildren(e, &(AstVisit){.expr = staticNames, .ctx = ctx});
}

/** @brief Reuse the checked integer semantics of erased arguments. */
static bool stageInteger(Stage *s, Expr *expanded, int64_t *out) {
    return staticNames(s, expanded) && ckFoldInteger(s->checker, expanded, out, NULL);
}

/** @brief Fold only comparisons of concrete metadata and scalar constants.
 * Function calls are never interpreted by the checker. */
static bool constantTest(Stage *s, Expr *e, bool *out) {
    if (!e) return false;
    if (e->kind == EX_UN && !strcmp(e->u.un.op, "!")) {
        if (!constantTest(s, e->u.un.operand, out)) return false;
        *out = !*out;
        return true;
    }
    if (e->kind != EX_BIN || !strcmp(e->u.bin.op, "in")) {
        Expr *literal = astExpandExpr(&s->expansion, e);
        return staticNames(s, literal) && ckFoldBoolean(s->checker, literal, out);
    }
    const char *op = e->u.bin.op;
    Expr *left = e->u.bin.left, *right = e->u.bin.right;
    if (!strcmp(op, "&&") || !strcmp(op, "||")) {
        if (!constantTest(s, left, out)) return false;
        if (*out == !strcmp(op, "||")) return true;
        return constantTest(s, right, out);
    }
    bool eq = !strcmp(op, "=="), ne = !strcmp(op, "!=");
    Type *a = queryType(s, left), *b = queryType(s, right);
    if (a || b) {
        if (!a || !b || (!eq && !ne)) return false;
        *out = ttEquals(a, b) == eq;
        return true;
    }
    /* The expansion hook can resolve a metadata comparison to a literal.
     * Otherwise both children belong to the same expanded expression. */
    Expr *expanded = astExpandExpr(&s->expansion, e);
    if ((eq || ne) && expanded->kind == EX_BIN) {
        Expr *x = expanded->u.bin.left, *y = expanded->u.bin.right;
        if (x->kind == EX_STR && y->kind == EX_STR) {
            *out = stageEqual(s->checker, x->u.str.text, y->u.str.text) == eq;
            return true;
        }
    }
    return staticNames(s, expanded) && ckFoldBoolean(s->checker, expanded, out);
}

/** @brief Build a normal lexical block with fresh statement storage. */
static Stmt *emptyBlock(Stage *s, int line) {
    Stmt *result = stmtNew(s->checker->arena, ST_BLOCK, line);
    vecInit(&result->u.block.stmts, s->checker->arena, sizeof(Stmt *));
    return result;
}

/** @brief Share scope, budget and substitution for generated statements
 * and arms. Payload access is activated only while checking an arm body. */
static void expandIteration(Stage *s, CtControl *control, int line, Stmt *stmt,
                            MatchArm *pattern, Expr *item, bool fields, Vec *out) {
    Checker *c = s->checker;
    Vec members = {0};
    int64_t lo = 0, hi;
    uint64_t count;
    if (control->end) {
        if (!stageInteger(s, astExpandExpr(&s->expansion, control->sequence), &lo) ||
            !stageInteger(s, astExpandExpr(&s->expansion, control->end), &hi)) {
            ckError(c, line, NULL, "compile-time range requires two constant i64 bounds");
            return;
        }
        count = lo < hi ? (uint64_t)hi - (uint64_t)lo : 0;
    } else {
        if (!queryList(s, control->sequence, &members)) {
            if (!c->ctx->hasError)
                ckError(c, line, NULL, "expected a reflected field, variant, payload or type argument list or a range");
            return;
        }
        count = members.len;
    }
    if (count > 65536 - s->expansions) {
        ckError(c, line, NULL, "compile-time expansion exceeds 65536 iterations in this instance");
        return;
    }
    s->expansions += (size_t)count;
    Cursor it = {.key = control->binding, .parent = s->cursor, .scope = s->locals.len,
                 .integer = control->end != NULL};
    Stmt *outer = s->iterating;
    s->iterating = stmt;
    s->cursor = &it;
    for (size_t i = 0; i < count && !c->ctx->hasError; i++) {
        if (it.integer) it.number = lo + (int64_t)i;
        else it.value = *(Descriptor *)vecAt(&members, i);
        if (item) {
            if (fields && (it.integer || it.value.kind != FIELD)) {
                ckError(c, line, NULL, "record generation requires field descriptors");
                break;
            }
            Expr *value = astExpandExpr(&s->expansion, item);
            if (fields) {
                FieldInit *f = arenaAlloc(c->arena, sizeof *f);
                *f = (FieldInit){.name = it.value.name, .value = value};
                *(FieldInit **)vecPush(out) = f;
            } else *(Expr **)vecPush(out) = value;
            continue;
        }
        if (!pattern) {
            *(Stmt **)vecPush(out) = astExpandStmt(&s->expansion, stmt);
            continue;
        }
        int64_t key = it.number;
        Expr *exact = NULL;
        Variant *variant = it.value.variant;
        if (pattern->constant) {
            /* A projection matches an ordinary value, never a tag. A
             * variant descriptor remains usable as a constructor, but
             * there is no active payload to borrow from a string key. */
            Expr *v = astExpandExpr(&s->expansion, pattern->constant);
            bool test;
            if (v->kind == EX_STR || v->kind == EX_BOOL) exact = v;
            else if (((v->kind == EX_BIN && (isCmpOp(v->u.bin.op) || isLogicOp(v->u.bin.op))) ||
                      (v->kind == EX_UN && !strcmp(v->u.un.op, "!"))) &&
                     constantTest(s, pattern->constant, &test))
                exact = exprAtUse(exprBoolNew(c->arena, test, v->line), v);
            else if (!stageInteger(s, v, &key)) {
                ckErrorAt(c, line, v->span, NULL,
                          "generated pattern needs a compile-time string, bool or i64 key");
                break;
            }
            variant = NULL;
        } else if (!it.integer && it.value.kind != VARIANT) {
            ckError(c, line, "Select a key, for example @comptime for f in T.fields : f.name => ...",
                    "arm generation requires a variant list or a range");
            break;
        }
        MatchArm *arm = astGeneratedArm(c->arena, pattern, it.value.owner, variant,
                                         s->nextArm++, key, exact);
        if (variant) it.value.arm = arm;
        arm->body = astExpandStmt(&s->expansion, pattern->body);
        *(MatchArm **)vecPush(out) = arm;
    }
    s->cursor = it.parent;
    s->iterating = outer;
}

/** @brief Expand in place in the enclosing match's source order. */
static void stageArms(void *ctx, MatchArm *source, Vec *out) {
    expandIteration(ctx, source->generator, source->line, NULL, source, NULL, false, out);
}

/** @brief Materialize one splice of arguments, array elements or initializers. */
static void stageItems(void *ctx, Expr *e, bool fields, Vec *out) {
    expandIteration(ctx, e->u.splice.control, e->line, NULL, NULL, e->u.splice.value, fields, out);
}

/** @brief A diagnostic has the template's lexical authority. In particular a
 * runtime parameter shadowing a global may never read that global here. */
static GlobalDef *messageGlobal(Stage *s, const Expr *id) {
    if (id->kind != EX_IDENT || id->typeArg) return NULL;
    const char *name = id->u.ident.name;
    for (size_t j = 0; j < s->locals.len; j++)
        if (!strcmp(name, *(const char **)vecAt(&s->locals, j))) return NULL;
    Sym *sym = lookup(s->checker, name);
    GlobalDef *g = sym ? sym->moduleSlot : NULL;
    if (!g || !g->isConst || g->mut || (g->isPrivate && g->modName != s->fn->modName) ||
        (s->fn->modName && !g->modName && !g->reserved)) return NULL;
    return g;
}

/** @brief Use only constants already proved by the checker, with their signedness. */
static bool messageInteger(void *ctx, const Expr *id, CxFoldValue *out, const char **why) {
    (void)why;
    return planStaticInteger(messageGlobal(ctx, id), out);
}

/** @brief Check all slots of a selected assertion even on success. Only a
 * failure needs a formatted message. No renderer, user call or evaluator
 * request is generated for this text. */
static bool assertionMessage(Stage *s, Vec *parts, Buf *out) {
    Checker *c = s->checker;
    CxFoldEnv env = {.lookup = messageInteger, .ctx = s, .arena = c->arena};
    for (size_t j = 0; j < parts->len; j++) {
        Expr *source = *(Expr **)vecAt(parts, j);
        int before = c->ctx->diagCount;
        Expr *part = source->kind == EX_STR ? source : astExpandExpr(&s->expansion, source);
        if (c->ctx->diagCount != before) return false;
        GlobalDef *g = messageGlobal(s, part);
        if (g && g->init && g->init->kind == EX_STR && ttEquals(g->ann, c->tSliceU8))
            part = g->init;
        if (part->kind == EX_STR) {
            if (out) bufPuts(out, part->u.str.text);
            continue;
        }
        CxFold value = cxFoldExpr(&env, part);
        if (value.status != CXF_OK) {
            ckErrorAt(c, source->line, source->span, value.why,
                      "assertion message requires a compile-time string or integer");
            return false;
        }
        if (!out) continue;
        /* The magnitude in the syntax for INT64_MIN is unsigned. */
        if (value.value.isSigned || literalFits(part, c->tI64))
            bufPrintf(out, "%lld", (long long)(int64_t)value.value.v);
        else bufPrintf(out, "%llu", (unsigned long long)value.value.v);
    }
    return true;
}

/** @brief Select syntactic regions before checking calls or issuing requests.
 * Every iteration is a separate lexical scope with its own cleanups. */
static Stmt *stageStmt(void *ctx, Stmt *stmt) {
    Stage *s = ctx;
    if (s->choices && s->fn->fieldOwner) {
        if (stmt->kind == ST_YIELD) {
            Descriptor *d = descriptor(s, stmt->u.yield_.value);
            Type *owner = stageArgument(s, s->fn->fieldOwner);
            if (!stmt->u.yield_.bind && d && d->kind == FIELD && ttEquals(d->owner, owner))
                return astFieldYield(s->checker->arena, d->order, stmt->line);
            ckError(s->checker, stmt->line, NULL, "yield requires an active field of the sequence owner");
            return emptyBlock(s, stmt->line);
        }
        if (stmt->kind == ST_RETURN) {
            ckError(s->checker, stmt->line, NULL, "a field selector yields descriptors and completes implicitly");
            return emptyBlock(s, stmt->line);
        }
    }
    if (s->choices && stmt->kind == ST_RETURN) {
        Expr *key = stmt->u.ret.value;
        if (!key || !key->typeArg) {
            ckError(s->checker, stmt->line, NULL, "a type procedure must return a type");
            return emptyBlock(s, stmt->line);
        }
        *(Type **)vecPush(s->choices) = astExpandType(&s->expansion, key->typeArg);
        Stmt *ret = stmtNew(s->checker->arena, ST_RETURN, stmt->line);
        ret->u.ret.value = exprStaticInt(s->checker->arena, (int64_t)s->choices->len, stmt->line);
        return ret;
    }
    if (s->choices && ((stmt->kind == ST_VAR && stmt->u.var.isGlobal) ||
                       stmt->kind == ST_NURSERY || stmt->kind == ST_DOMAIN || stmt->kind == ST_YIELD)) {
        ckError(s->checker, stmt->line, NULL, "type procedures require local, deterministic state");
        return emptyBlock(s, stmt->line);
    }
    CtControl *control = stmt->control;
    if (!control || stmt == s->iterating) return NULL;
    Checker *c = s->checker;
    Stmt *empty = emptyBlock(s, stmt->line);
    /* The final closure type may be needed by an assertion. Only the real
     * instance validates it, after the input signature has been established. */
    if (s->preview && control->operation == CT_ASSERT) return empty;
    if (control->operation == CT_ITERATE) {
        expandIteration(s, control, stmt->line, stmt, NULL, NULL, false, &empty->u.block.stmts);
        return empty;
    }
    if (control->operation == CT_MATCH) {
        Expr *value = astExpandExpr(&s->expansion, stmt->u.match.scrutinee);
        const char *tag = value->kind == EX_STR ? value->u.str.text :
                         value->kind == EX_BOOL ? (value->u.bval ? "true" : "false") : NULL;
        if (!tag) {
            ckError(c, stmt->line, NULL, "compile-time match requires a known kind, name or bool");
            return empty;
        }
        Stmt *selected = NULL;
        for (size_t i = 0; i < stmt->u.match.arms.len; i++) {
            MatchArm *arm = *(MatchArm **)vecAt(&stmt->u.match.arms, i);
            if (arm->generator)
                ckError(c, arm->line, NULL, "arm generation requires a run-time match");
            if (arm->binds.len) ckError(c, arm->line, NULL, "metadata patterns have no run-time payload");
            for (size_t j = 0; j < i; j++) {
                MatchArm *prev = *(MatchArm **)vecAt(&stmt->u.match.arms, j);
                if (stageEqual(c, arm->variant, prev->variant))
                    ckError(c, arm->line, NULL, "duplicate metadata pattern %s", arm->variant);
            }
            if (!selected && (arm->wildcard || stageEqual(c, arm->variant, tag))) selected = arm->body;
        }
        if (selected) return astExpandStmt(&s->expansion, selected);
        ckError(c, stmt->line, NULL, "compile-time match has no arm for %s", tag);
        return empty;
    }
    bool test = false;
    bool assertion = control->operation == CT_ASSERT;
    Expr *cond = assertion ? stmt->u.expr.expr : stmt->kind == ST_IF ? stmt->u.ifs.cond : NULL;
    bool prior = s->testing;
    s->testing = true;
    bool known = stmt->kind == (assertion ? ST_EXPR : ST_IF) && constantTest(s, cond, &test);
    s->testing = prior;
    if (!known) {
        ckError(c, stmt->line, NULL, "compile-time condition requires a known boolean");
        return empty;
    }
    if (assertion) {
        Buf text;
        bufInit(&text, c->arena);
        if (assertionMessage(s, &control->message, test ? NULL : &text) && !test)
            ckErrorAt(c, cond->line, cond->span, text.len ? bufCstr(&text) : NULL,
                      "compile-time assertion failed in %s", FN(s->fn));
        return empty;
    }
    Stmt *chosen = test ? stmt->u.ifs.thenBody : stmt->u.ifs.elseBody;
    return chosen ? astExpandStmt(&s->expansion, chosen) : empty;
}

/** @brief The loader has already checked the visibility of qualified imports. */
static void stageCopied(void *ctx, const Expr *source, Expr *e) {
    Stage *s = ctx;
    const char *owner = source->kind == EX_ASSOC ? source->u.assoc.typeName :
                        source->kind == EX_STRUCTLIT ? source->u.lit.name : NULL;
    Type *t = owner ? stageArgument(s, owner) : NULL;
    if (t && t->kind != TY_VALUE) {
        if (source->kind == EX_ASSOC && source->u.assoc.targs.len)
            ckError(s->checker, source->line, NULL, "%s is already a complete type", owner);
        exprBindOwner(e, t);
    }
    if (anQualified(source)) anSetQualified(e, true);
}

/** @brief An instance owns both its selected statements and their checking results. */
static bool expandSelection(Checker *c, FuncDef *f, FuncDef *source, Vec *choices, bool preview) {
    if (!source) source = f;
    if (!source->body) {
        ckError(c, f->line, NULL, "a staged function must have a native body");
        return false;
    }
    Stage s = {.checker = c, .fn = f, .source = source, .choices = choices, .preview = preview};
    vecInit(&s.locals, c->arena, sizeof(const char *));
    for (size_t j = 0; j < f->params.len; j++) {
        Param *p = *(Param **)vecAt(&f->params, j);
        *(const char **)vecPush(&s.locals) = p->name;
        if (stageArgument(&s, p->name)) {
            ckError(c, p->line, NULL, "duplicate parameter %s", p->name);
            return false;
        }
    }
    s.expansion = (AstExpansion){.arena = c->arena, .ctx = &s, .mapType = stageType,
                                 .bindings = &s.locals, .deferFragments = true,
                                 .expr = stageExpr, .stmt = stageStmt, .copied = stageCopied,
                                 .generateArms = stageArms, .generateItems = stageItems};
    Ctx *saved = c->ctx;
    if (f->ctx) c->ctx = f->ctx;
    f->body = astExpandStmt(&s.expansion, source->body);
    bool success = !c->ctx->hasError;
    if (success && source->pendingMacros)
        success = expandBodyMacros(source->pendingMacros, f, preview) && !c->ctx->hasError;
    c->ctx = saved;
    return success;
}

/** @brief Select and expand the body of the final specialization. */
bool ckExpandSelection(Checker *c, FuncDef *f, FuncDef *source, Vec *choices) {
    return expandSelection(c, f, source, choices, false);
}

/** @brief Infer on the same selected statements as an eventual instance.
 * The callback's own type is still a hole. Never check or cache this view. */
Stmt *ckCallbackSelection(Checker *c, FuncDef *source, Vec *args) {
    FuncDef view = *source;
    view.targs = *args;
    if (source->constParams.len) {
        vecInit(&view.targs, c->arena, sizeof(Type *));
        for (size_t i = 0; i < args->len; i++)
            *(Type **)vecPush(&view.targs) = *(Type **)vecAt(args, i);
        ckNormalizeLengths(c, source, &view.targs);
    }
    return expandSelection(c, &view, source, NULL, true) ? view.body : NULL;
}

/** @brief A normal staged instance has a checked value result, never a selector. */
bool ckExpandBody(Checker *c, FuncDef *f) {
    return ckExpandSelection(c, f, planTemplate(f), NULL);
}
