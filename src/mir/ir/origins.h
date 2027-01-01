#ifndef EXTC_ORIGINS_H
#define EXTC_ORIGINS_H
#include "mir.h"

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
    bool checkBorrow; /* MIR_END must prove each borrow ends at its call */
} MirUseOrigin;

typedef struct {
    MirBodyId body;
    const char *key, *spelling;
} MirBindingOrigin;

/* Immutable inputs copied when lowering the checked module. Index by
 * body id or module-wide instruction id, never by AST pointer. */
typedef struct {
    Vec bindings; /* sparse MirBindingOrigin for generated local names */
    Vec uses; /* MirUseOrigin by instruction uid */
    Vec files;  /* const char* */
    Vec lines;  /* int */
    Vec spans;  /* SourceSpan per instruction, including synthetic operations */
    Vec declarations; /* SourceSpan per body, in the file named by files */
    size_t *runnerSites; /* one-based request starting at each host entry block, or zero */
    Vec queryNames; /* optional source names indexed by body id, editor only */
} MirOrigins;

static inline int mirLine(MirOrigins *o, size_t uid) {
    return uid < o->lines.len ? *(int *)vecAt(&o->lines, uid) : 0;
}
#endif
