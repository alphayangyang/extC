#ifndef EXTC_ORIGINS_H
#define EXTC_ORIGINS_H
#include "mir.h"

/* Immutable inputs copied when lowering the checked module. Index by
 * body id or module-wide instruction id, never by AST pointer. */
enum { MIR_HOME = -1 };
/* Only user-visible stores are transfer sites. Compiler temporaries carry
 * the original expression form across splits without introducing new copies. */
typedef enum {
    MIR_USE_INTERNAL, MIR_USE_INIT, MIR_USE_UPDATE, MIR_USE_FIELD, MIR_USE_CAPTURE,
    MIR_USE_ARM, MIR_USE_ARGUMENT, MIR_USE_RETURN, MIR_USE_PAYLOAD, MIR_USE_ELEMENT, MIR_USE_MESSAGE
} MirUseKind;
typedef enum { MIR_FROM_RESULT, MIR_FROM_PLACE, MIR_FROM_LOCAL, MIR_FROM_PARAM, MIR_FROM_TAKE, MIR_FROM_SWAP, MIR_FROM_CLONE, MIR_FROM_INPUT, MIR_FROM_RETURN, MIR_FROM_MOVE } MirSourceForm;
typedef struct {
    MirUseKind store;
    MirSourceForm form;
    bool swapPosition; /* address passed to a declared or derived swap */
} MirUseOrigin;

typedef struct {
    MirBodyId body;
    const char *key, *spelling;
} MirBindingOrigin;

typedef struct {
    Vec bindings; /* sparse MirBindingOrigin for generated local names */
    Vec uses; /* MirUseOrigin by instruction uid */
    Vec files;  /* const char* */
    Vec lines;  /* int */
    Vec spans;  /* SourceSpan per instruction, including synthetic operations */
    Vec declarations; /* SourceSpan per body, in the file named by files */
    bool comparePlan; /* diagnostic observations only, never allocation inputs */
    Vec levels; /* empty outside comparison mode, otherwise int by uid */
} MirOrigins;

static inline int mirLine(MirOrigins *o, size_t uid) {
    return uid < o->lines.len ? *(int *)vecAt(&o->lines, uid) : 0;
}

static inline int mirLevel(MirOrigins *o, size_t uid) {
    return o->comparePlan && uid < o->levels.len ? *(int *)vecAt(&o->levels, uid) : 0;
}

/** @brief Resolve the selected arena for an allocation or call. Zero names the
 * supplied home and SIZE_MAX means the input plan has no usable answer. */
size_t mirArenaOperand(MirBody *fn, MirOrigins *o, size_t scope, size_t uid);
#endif
