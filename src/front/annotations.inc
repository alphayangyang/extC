/* Declaration annotations. See parser.c for the declarations they decorate.
 * Keep the spelling, possible targets and protocol bits in one table. Context
 * checks here concern syntax. Type ownership, capabilities and signature checks
 * stay with their respective declarations. */

typedef enum {
    A_PRIVATE, A_INLINE, A_UNCHECKED, A_BUILTIN, A_EXPORT, A_MODULE, A_COMPTIME,
    A_NOCOPY, A_VALUE, A_BUFFER, A_OWNING, A_SHARED, A_FROZEN, A_EXT, A_OVERWRITE,
    A_DISPLAY, A_INVALIDATES, A_DROP, A_COPY, A_CLONE, A_FROM, A_EMPTY, A_TAKE,
    A_SWAP, A_RELEASE, A_PURE, A_NOALLOC, A_COUNT
} AnnotationTag;

typedef enum {
    AD_FUNC   = 1 << 0,  AD_EXTERN = 1 << 1,  AD_STRUCT = 1 << 2,
    AD_IMPL   = 1 << 3,  AD_TYPE   = 1 << 4,  AD_GLOBAL = 1 << 5,
    AD_METHOD = 1 << 6,  AD_FIELD  = 1 << 7,  AD_EXT_FN = 1 << 8,
    AD_LOCAL  = 1 << 9,  AD_TRAIT  = 1 << 10, AD_CTEXT  = 1 << 11
} AnnotationTarget;

typedef enum { AS_TOP, AS_MEMBER, AS_IMPL, AS_LOCAL } AnnotationScope;

typedef struct {
    const char *name;
    unsigned targets;
    unsigned role;
} AnnotationSpec;

static const AnnotationSpec annotationSpecs[A_COUNT] = {
    [A_PRIVATE]     = {"private", AD_FUNC | AD_EXTERN | AD_GLOBAL | AD_STRUCT | AD_TYPE |
                                  AD_METHOD | AD_FIELD | AD_EXT_FN, 0},
    [A_INLINE]      = {"inline",      AD_FUNC | AD_METHOD | AD_EXT_FN, 0},
    [A_UNCHECKED]   = {"unchecked",   AD_FUNC | AD_METHOD | AD_EXT_FN, 0},
    [A_BUILTIN]     = {"builtin",     AD_FUNC, 0},
    [A_EXPORT]      = {"export",      AD_FUNC, 0},
    [A_MODULE]      = {"module",      AD_FUNC, 0},
    [A_COMPTIME]    = {"comptime",    AD_FUNC | AD_GLOBAL | AD_METHOD | AD_EXT_FN, 0},
    [A_NOCOPY]      = {"noCopy",      AD_STRUCT, 0},
    [A_VALUE]       = {"value",       AD_STRUCT, 0},
    [A_BUFFER]      = {"buffer",      AD_STRUCT, 0},
    [A_OWNING]      = {"owning",      AD_STRUCT, 0},
    [A_SHARED]      = {"sharesStorage", AD_STRUCT, 0},
    [A_FROZEN]      = {"frozen",      AD_STRUCT, 0},
    [A_EXT]         = {"ext",         AD_IMPL, 0},
    [A_OVERWRITE]   = {"overwrite",   AD_LOCAL, 0},
    [A_DISPLAY]     = {"display",     AD_METHOD | AD_EXT_FN, 0},
    [A_INVALIDATES] = {"invalidates", AD_METHOD, 0},
    [A_DROP]        = {"drop",        AD_METHOD, 0},
    [A_COPY]        = {"copy",        AD_METHOD, RP_COPY},
    [A_CLONE]       = {"clone",       AD_METHOD, RP_CLONE},
    [A_FROM]        = {"from",        AD_METHOD, RP_FROM},
    [A_EMPTY]       = {"empty",       AD_METHOD, RP_EMPTY},
    [A_TAKE]        = {"take",        AD_METHOD, RP_TAKE},
    [A_SWAP]        = {"swap",        AD_METHOD, RP_SWAP},
    [A_RELEASE]     = {"release",     AD_METHOD, RP_RELEASE},
    [A_PURE]        = {"pure",        AD_METHOD, RP_PURE},
    [A_NOALLOC]     = {"noalloc",     AD_METHOD, RP_NOALLOC}
};

typedef struct {
    AnnotationTag tag;
    int line;
    SourceSpan span;
} AnnotationSite;

typedef struct {
    bool has[A_COUNT];
    bool checked;
    unsigned protocol;
    const char *moduleName, *moduleDesc, *field;
} Annotations;

/** @brief Resolve the declaration after all annotations, including their arguments. */
static AnnotationTarget annotationTarget(Parser *p, AnnotationScope scope) {
    if (scope == AS_LOCAL) return AD_LOCAL;
    if (scope == AS_IMPL) return AD_EXT_FN;
    if (scope == AS_MEMBER) return at(p, "fn") ? AD_METHOD : AD_FIELD;
    if (at(p, "fn")) return AD_FUNC;
    if (at(p, "struct")) return AD_STRUCT;
    if (at(p, "impl")) return AD_IMPL;
    if (at(p, "trait")) return AD_TRAIT;
    if (at(p, "type") || at(p, "alias")) return AD_TYPE;
    if (at(p, "extern")) return AD_EXTERN;
    if (at(p, "inline_c")) return AD_CTEXT;
    if (at(p, "global") || at(p, "let") || at(p, "var") || at(p, "const")) return AD_GLOBAL;
    return 0; /* The enclosing declaration parser reports a missing keyword. */
}

/** @brief Explain an annotation on the wrong declaration without blaming the next token. */
static void misplacedAnnotation(Parser *p, AnnotationTag tag, AnnotationTarget target,
                                int line, SourceSpan span) {
    const AnnotationSpec *spec = &annotationSpecs[tag];
    const char *message;
    if (target == AD_CTEXT)
        message = "an annotation cannot be attached to `inline_c` (`@%s`)";
    else if (target == AD_TRAIT)
        message = "no annotation applies to a `trait` declaration (`@%s`)";
    else if (target == AD_IMPL)
        message = "no annotation applies to an `impl` block except `@ext` (found `@%s`)";
    else if (target == AD_LOCAL)
        message = "`@%s` cannot annotate a local declaration (only `@overwrite` is valid here)";
    else if (target == AD_EXTERN && tag == A_EXPORT)
        message = "`@%s` and `extern!` contradict each other";
    else if (target == AD_EXTERN && (tag == A_INLINE || tag == A_UNCHECKED || tag == A_MODULE))
        message = "`@%s` needs a body, and an `extern!` declaration has none";
    else if (tag == A_INLINE || tag == A_UNCHECKED) {
        const char *place = target == AD_FIELD ? "field" : target == AD_GLOBAL ? "global" :
                            target == AD_STRUCT ? "`struct`" : "`type`";
        ctxErrorAt(p->ctx, line, span, "Mark the individual function or method whose body this describes.",
                   "`@%s` applies to a function, not to a %s", spec->name, place);
        return;
    } else if (spec->targets == AD_STRUCT)
        message = "`@%s` goes on a `struct`";
    else if (spec->targets == AD_FUNC) {
        if (target == AD_METHOD || target == AD_EXT_FN)
            message = "`@%s` goes on a free function, not on a method";
        else if (tag == A_EXPORT)
            message = "`@%s` goes on a function";
        else
            message = "`@%s` goes on a free function";
    } else if (tag == A_EXT)
        message = "`@%s` applies only to an `impl` block";
    else if (tag == A_COMPTIME)
        message = "`@%s` requires a function with a body or a module-level binding";
    else if (tag == A_OVERWRITE)
        message = "`@%s` requires a local declaration";
    else if (tag == A_DISPLAY)
        message = "`@%s` requires a public display method";
    else if (spec->role)
        message = "`@%s` requires a method inside a struct";
    else
        message = "`@%s` applies to a method of a `struct`";
    const char *note = NULL;
    if (tag == A_DROP || (spec->role && tag != A_PURE && tag != A_NOALLOC))
        note = "Declare the operation on a method inside the type that owns the resource.";
    else if (tag == A_PURE || tag == A_NOALLOC)
        note = "Put the assertion on a resource protocol method inside its struct.";
    else if (target == AD_EXTERN && (tag == A_INLINE || tag == A_UNCHECKED))
        note = "Mark the extC wrapper that contains the call.";
    else if (spec->targets == AD_STRUCT)
        note = "Move the annotation to the declaration of the struct it describes.";
    ctxErrorAt(p->ctx, line, span, note, message, spec->name);
}

/** @brief Show both occurrences and offer removal only for a plain repeated marker.
 * Arguments or intervening comments require the author to choose what to keep. */
static void duplicateAnnotation(Parser *p, AnnotationSite first, AnnotationSite repeat) {
    AnnotationTag tag = repeat.tag;
    const char *name = annotationSpecs[tag].name;
    DiagLabel *related = arenaAlloc(p->arena, sizeof(*related));
    *related = (DiagLabel){.location = {
        .line = first.line, .span = first.span, .msg = "first annotation here"}};
    Diag d = {.line = repeat.line, .span = repeat.span, .related = related,
              .msg = arenaPrintf(p->arena, "`@%s` appears twice", name)};
    if (tag != A_MODULE && tag != A_INVALIDATES && tag != A_RELEASE &&
        !at(p, "(") && repeat.span.end - repeat.span.begin == 1 + strlen(name)) {
        d.help = "remove this repeated annotation";
        d.replacement = "";
    }
    ctxReport(p->ctx, d);
}

/** @brief Read the optional dispatcher name and description as literal strings. */
static bool moduleArguments(Parser *p, Annotations *out) {
    skipJunk(p);
    if (!accept(p, "(")) return true;
    skipJunk(p);
    Token *s = cur(p);
    if (s->kind != TK_STRING) {
        ctxErrorAt(p->ctx, s->line, s->span, "Write a string literal such as `@module(\"demo\")`.",
                   "`@module` takes an optional string name");
        return false;
    }
    out->moduleName = take(p)->text;
    skipJunk(p);
    if (accept(p, ",")) {
        skipJunk(p);
        Token *d = cur(p);
        if (d->kind != TK_STRING) {
            ctxErrorAt(p->ctx, d->line, d->span, NULL, "`@module` takes an optional string description");
            return false;
        }
        out->moduleDesc = take(p)->text;
        skipJunk(p);
    }
    return expect(p, ")", "Use `@module(\"name\", \"description\")`.");
}

/** @brief Bare comptime is contextual. Quoted text is always data. */
static bool stageKeyword(Parser *p) {
    return cur(p)->kind == TK_IDENT && at(p, "comptime");
}

/** @brief A declaration modifier is contextual. A field named comptime
 * keeps its usual spelling, as does a parameter with the same name. */
static bool stageDeclaration(Parser *p, AnnotationScope scope) {
    if (scope == AS_LOCAL || !stageKeyword(p)) return false;
    return scope == AS_TOP || strcmp(pk(p, 1)->text, ":");
}

/** @brief Parse names once, then validate against the actual declaration.
 * The saved tokens are local to this call and never enter the AST. */
static bool parseAnnotations(Parser *p, AnnotationScope scope, Annotations *out) {
    AnnotationSite sites[A_COUNT];
    size_t count = 0;
    while (at(p, "@") || stageDeclaration(p, scope)) {
        Token *a = take(p);
        Token *name = !strcmp(a->text, "comptime") ? a : expectIdent(p, "an annotation name");
        if (!name) return false;
        SourceSpan span = {a->span.begin, name->span.end};
        AnnotationTag tag = 0;
        while (tag < A_COUNT && strcmp(annotationSpecs[tag].name, name->text)) ++tag;
        if (tag == A_COUNT) {
            ctxErrorAt(p->ctx, a->line, span, NULL, scope == AS_TOP ?
                       "unknown top-level annotation `@%s`" : "unknown annotation `@%s`", name->text);
            return false;
        }
        AnnotationSite site = {tag, a->line, span};
        if (out->has[tag]) {
            for (size_t k = 0; k < count; ++k)
                if (sites[k].tag == tag) duplicateAnnotation(p, sites[k], site);
            return false;
        }
        out->has[tag] = true;
        sites[count++] = site;
        out->protocol |= annotationSpecs[tag].role;
        if (tag == A_MODULE) {
            if (!moduleArguments(p, out)) return false;
        } else if (tag == A_INVALIDATES) {
            if (!expect(p, "(", NULL)) return false;
            Token *field = expectIdent(p, "a backing field");
            if (!field) return false;
            out->field = field->text;
            if (accept(p, ",")) {
                if (!expect(p, "checked", NULL)) return false;
                out->checked = true;
            }
            if (!expect(p, ")", NULL)) return false;
        } else if (tag == A_RELEASE && accept(p, "(")) {
            if (accept(p, "defer")) out->protocol |= RP_DEFER;
            else if (!accept(p, "now")) {
                ctxErrorAt(p->ctx, a->line, span, NULL, "expected @release(now) or @release(defer)");
                return false;
            }
            if (!expect(p, ")", NULL)) return false;
        } else if (at(p, "(")) {
            ctxErrorAt(p->ctx, a->line, span, NULL, "`@%s` takes no arguments", name->text);
            return false;
        }
        if (scope == AS_TOP) skipJunk(p);
        else skipNl(p);
    }
    AnnotationTarget target = annotationTarget(p, scope);
    for (size_t k = 0; k < count; ++k) {
        AnnotationTag tag = sites[k].tag;
        const AnnotationSpec *spec = &annotationSpecs[tag];
        int line = sites[k].line;
        SourceSpan span = sites[k].span;
        if (target && !(spec->targets & target)) {
            misplacedAnnotation(p, tag, target, line, span);
            return false;
        }
        if (out->has[A_BUILTIN] && target == AD_FUNC &&
            (tag == A_INLINE || tag == A_UNCHECKED || tag == A_MODULE || tag == A_EXPORT)) {
            ctxErrorAt(p->ctx, line, span, NULL, "`@%s` needs a body and cannot accompany `@builtin`", spec->name);
            return false;
        }
    }
    return true;
}
