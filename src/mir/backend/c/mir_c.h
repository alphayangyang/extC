#ifndef EXTC_MIR_C_H
#define EXTC_MIR_C_H
#include "analysis.h"

#include "product.h"
typedef CProduct MirCProduct;

typedef struct {
    const char *path;
    Buf content;
    bool separate;
} McFile;

typedef struct {
    Vec files; /* McFile* ordered by first appearance in the program */
    bool nativeLink;
    Buf driver;
    size_t length; /* single unit, before the driver adds target layout checks */
} McProject;

/** @brief Emit a readable translation unit from the same validated plan as mirEmitC. */
const char *mirEmitReadableC(MirModule *, MirOrigins *, MirAnalyses *, Buf *, MirCProduct *, McProject *);

/** @brief Map a scalar to its C representation. */
const char *mcScalarType(const MirType *t);

/** @brief Use the backend's real declarations for a closed, fixed-layout query. */
const char *mirLayoutType(Buf *out, MirModule *m, MirTypeId id);
/** @brief Forward-declare aggregate names needed by indirect edges before defining inline layouts. */
void mirDeclareAggregates(Buf *out, MirModule *m, bool local);

/** @brief Generate build-time value serialization for the current program, if needed. */
const char *mirEmitBuildValues(MirModule *m, Buf *out, const char **types,
                               bool state, bool *needed, const MirCProduct *product);

/** @brief Emit a quoted C string, including its delimiters. */
void mirCString(Buf *out, const char *path);
/** @brief Bind the public dynamic encoders using the target's actual types. */
const char *mirEmitJson(MirModule *m, Buf *out, const char **types);

/** @brief Providers whose state is scoped to a program invocation. */
typedef struct {
    bool clock, pool, raw, plate, leases, threads, stackProbe, frames, owned, events, wait, joint, isolated, mixed, jointResults;
} MirRuntime;
/** @brief Emit runtime providers requested by the MIR program. */
void mirEmitRuntime(MirModule *m, Buf *out, MirRuntime *rt);
/** @brief Whether the program requests live dynamic payload statistics. */
bool mirDynamicStats(MirModule *m);
/** @brief Emit typed weak registration and per-Arena holds on successful upgrades. */
void mirEmitWeak(Buf *out);
/** @brief Supply reusable generation records for external views. */
void mirEmitLeases(Buf *out);

/** @brief Resolve the current allocation route for the checked C product. */
const char *mirCAllocationRoute(const MirReclamation *gc, const MirInst *i);

/* Experimental typed MIR backend. On error discard the entire output buffer. */
/** @brief Generate a C translation unit and its link metadata. */
const char *mirEmitC(MirModule *m, MirOrigins *origins, MirAnalyses *a, Buf *out, MirCProduct *product);
#endif
