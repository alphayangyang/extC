#ifndef EXTC_PROVIDER_H
#define EXTC_PROVIDER_H
#include "base.h"

/* Declaration identities live in the compilation arena. A copied spelling or
 * an equal physical layout conveys no authority. No ID reaches the product. */
typedef const struct ProviderLayout *ProviderFamily;
typedef const struct ProviderMethod *ProviderId;
#define PROVIDER_NONE NULL
#define PROVIDER_DATA NULL
extern const struct ProviderLayout providerUnit, providerDomain;
#define PROVIDER_UNIT (&providerUnit)
#define PROVIDER_DOMAIN (&providerDomain)
typedef enum {
    PT_VOID, PT_SELF, PT_ITEM, PT_OPTION, PT_BOOL, PT_INT, PT_VIEW, PT_RELATED
} ProviderType;
typedef enum {
    PH_METHOD, PH_CREATE, PH_COMPLETE, PH_POLL, PH_RELEASE, PH_CLONE
} ProviderHook;
typedef enum {
    PE_NONE, PE_PUBLISH, PE_HOLD, PE_READ
} ProviderEvent;

enum {
    PF_COMPLETION = 1, PF_HANDLE = 2, PF_STATE = 4,
    PF_TRANSFER = 8, PF_RELEASE = 16, PF_CLONE = 32
};
typedef enum { LIB_NONE, LIB_CHANNELS, LIB_VERSIONS } ProviderLibrary;
typedef struct ProviderLayout {
    const char *typeName;
    unsigned flags;
    ProviderFamily related;
    ProviderLibrary library;
    size_t index;
    ProviderId hooks[PH_CLONE + 1];
    ProviderFamily prototype;
    const char *probe; /* Optional completion template of the embedded layout. */
    const char *prefix, *native; /* optional package implementation of a state ABI */
} ProviderLayout;

typedef struct ProviderMethod {
    const char *member, *name, *arg;
    ProviderFamily role;
    ProviderType param, result;
    ProviderHook hook;
    ProviderEvent event;
    bool mutableSelf, writesSelf, transfer, allocates, noTrap, wake;
    const char *code;
    size_t index;
} ProviderMethod;

typedef struct ProviderCatalog {
    Arena *arena;
    Vec families, methods; /* Immutable declaration pointers in program order. */
    Buf declarations;
    const char *executor, *executorBody;
    bool polling, nativeStates;
} ProviderCatalog;

/** @brief Start a private ABI namespace for one compilation. */
ProviderCatalog *providerNew(Arena *arena);
/** @brief Register one explicitly selected contract, or report its first invalid line. */
bool providerLoad(ProviderCatalog *c, const char *path, const char *text, size_t len);
/** @brief Find a family by name during trusted contract resolution only. */
ProviderFamily providerFamily(ProviderCatalog *c, const char *name);
/** @brief Resolve a declared method by its nominal owner. */
ProviderId providerMember(ProviderCatalog *c, ProviderFamily role, const char *member);
/** @brief Check the defining program before consuming an intrinsic's promises. */
bool providerRegistered(const ProviderCatalog *c, ProviderId id);


/** @brief Resolve a prelude layout, returning NULL for all ordinary types. */
static inline const ProviderLayout *providerLayout(ProviderFamily role) {
    return role != PROVIDER_UNIT && role != PROVIDER_DOMAIN ? role : NULL;
}
/** @brief Test a specific capability without treating identity as a privilege. */
static inline bool providerHas(ProviderFamily role, unsigned flag) {
    const ProviderLayout *layout = role == PROVIDER_DATA ? NULL : providerLayout(role);
    return layout && (layout->flags & flag) == flag;
}

/** @brief Return the bound signature or NULL for an ordinary call. */
static inline const ProviderMethod *providerMethod(ProviderId id) { return id; }
/** @brief Find an implicit operation by ownership role, independent of public spelling. */
ProviderId providerHook(ProviderFamily family, ProviderHook hook);

#endif
