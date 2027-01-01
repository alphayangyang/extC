#include "provider.h"
#include <stdio.h>
#include <string.h>

const ProviderLayout providerUnit = { .typeName = "unit" };
const ProviderLayout providerDomain = { .typeName = "domain" };

/** @brief Look up a nominal receiver in the current compilation. */
ProviderFamily providerFamily(ProviderCatalog *c, const char *name) {
    for (size_t n = 0; n < c->families.len; ++n) {
        ProviderFamily f = *(ProviderFamily *)vecAt(&c->families, n);
        if (!strcmp(f->typeName, name)) return f;
    }
    return NULL;
}

/** @brief Find a member under its exact receiver. */
ProviderId providerMember(ProviderCatalog *c, ProviderFamily role, const char *member) {
    for (size_t n = 0; n < c->methods.len; ++n) {
        ProviderId id = *(ProviderId *)vecAt(&c->methods, n);
        if (id->role == role && !strcmp(id->member, member)) return id;
    }
    return NULL;
}

/** @brief Check a declaration pointer without dereferencing untrusted operands. */
bool providerRegistered(const ProviderCatalog *c, ProviderId id) {
    /* Check identity before inspecting a possibly foreign MIR operand. */
    if (c && id)
        for (size_t n = 0; n < c->methods.len; ++n)
            if (((ProviderId *)c->methods.data)[n] == id) return true;
    return false;
}

/** @brief Look up the unique operation for an implicit lifecycle event. */
ProviderId providerHook(ProviderFamily family, ProviderHook hook) {
    return providerLayout(family) && hook > PH_METHOD && hook <= PH_CLONE ? family->hooks[hook] : NULL;
}

/** @brief Define a new nominal receiver, separate from the source of its ABI. */
static ProviderLayout *defineFamily(ProviderCatalog *c, const char *name, ProviderLayout layout) {
    ProviderLayout *role = arenaAlloc(c->arena, sizeof *role);
    *role = layout;
    role->typeName = name;
    role->index = c->families.len;
    *(ProviderFamily *)vecPush(&c->families) = role;
    return role;
}

/** @brief Bind the concrete method and its optional implicit operation atomically. */
static void defineMethod(ProviderCatalog *c, ProviderLayout *owner, ProviderMethod method) {
    ProviderMethod *id = arenaAlloc(c->arena, sizeof *id);
    *id = method;
    id->index = c->methods.len;
    id->role = owner;
    *(ProviderId *)vecPush(&c->methods) = id;
    if (id->hook != PH_METHOD) owner->hooks[id->hook] = id;
}

/** @brief ABI names are single ASCII identifiers, never fragments of source. */
static bool identifier(const char *s) {
    if (!s || !*s) return false;
    for (const char *p = s; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (p != s && (*p == '_' || (*p >= '0' && *p <= '9'))))) return false;
    return true;
}

/** @brief Read one bounded directive without changing process-global tokenizer state. */
static int fields(char *line, char **words, int max) {
    int n = 0;
    while (*line) {
        line += strspn(line, " \r\t");
        if (!*line || *line == '#') break;
        if (n == max) return -1;
        words[n++] = line;
        line += strcspn(line, " \r\t");
        if (*line) *line++ = 0;
    }
    return n;
}

/** @brief Take the original lines, including the final newline, up to an exact terminator. */
static char *fragment(char **next, size_t *lineNo, const char *end) {
    char *begin = *next;
    size_t length = strlen(end);
    while (**next) {
        char *line = *next;
        ++*lineNo;
        *next += strcspn(line, "\n");
        size_t width = (size_t)(*next - line);
        if (**next) ++*next;
        if (width && line[width-1] == '\r') --width;
        if (width == length && !memcmp(line, end, length)) {
            *line = 0;
            return line == begin ? NULL : begin;
        }
    }
    return NULL;
}

/** @brief Only the embedded prelude can originate a representation or permission. */
static bool layoutDirective(ProviderCatalog *c, char **v, int n) {
    if ((n != 3 && n != 4) || !identifier(v[1]) || providerFamily(c, v[1])) return false;
    ProviderLayout role = {0};
    if (n == 4 && !strcmp(v[2], "publisher")) {
        role.related = providerFamily(c, v[3]);
        if (!providerHas(role.related, PF_RELEASE | PF_CLONE)) return false;
        role.flags = PF_STATE;
        role.library = LIB_VERSIONS;
    } else if (n != 3) return false;
    else if (!strcmp(v[2], "completion")) role.flags = PF_COMPLETION | PF_HANDLE;
    else if (!strcmp(v[2], "transfer")) {
        role.flags = PF_STATE | PF_TRANSFER;
        role.library = LIB_CHANNELS;
    } else if (!strcmp(v[2], "lease")) {
        role.flags = PF_HANDLE | PF_RELEASE | PF_CLONE;
        role.library = LIB_VERSIONS;
    } else return false;
    defineFamily(c, v[1], role);
    return true;
}

/** @brief Read type expressions relative to a nominal receiver and its item. */
static bool shape(const char *name, ProviderType *type) {
    static const char *const names[] = {
        [PT_VOID]="void", [PT_SELF]="self", [PT_ITEM]="item", [PT_OPTION]="option",
        [PT_BOOL]="bool", [PT_INT]="i64", [PT_VIEW]="view", [PT_RELATED]="related"
    };
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i)
        if (!strcmp(name, names[i])) {
            *type = (ProviderType)i;
            return true;
        }
    return false;
}

/** @brief Validate facts before registering a method. Packages can introduce fresh
 * scalar operations. Ownership-changing operations must inherit the entire signature
 * and effect set of a checked prototype via the method directive. */
static bool signature(ProviderMethod *m, ProviderLayout *owner, char **v, int n, bool embedded) {
    if (n < 8 || !identifier(v[1]) || !identifier(v[3]) || (!embedded && !identifier(v[4]))) return false;
    m->member = v[3];
    m->name = v[4];
    if (strcmp(v[5], "-")) {
        if (!identifier(v[5]) || !strcmp(v[5], "self")) return false;
        m->arg = v[5];
    }
    if (!shape(v[6], &m->param) || !shape(v[7], &m->result) ||
        ((m->param == PT_VOID) != !m->arg)) return false;
    if (!embedded && ((m->param != PT_VOID && m->param != PT_INT && m->param != PT_BOOL) ||
                      (m->result != PT_VOID && m->result != PT_INT && m->result != PT_BOOL))) return false;
    for (int k = 8; k < n; ++k) {
        const char *fact = v[k];
        if (!strcmp(fact, "mut") && !m->mutableSelf) m->mutableSelf = true;
        else if (!strcmp(fact, "alloc") && !m->allocates) m->allocates = true;
        else if (!embedded) return false;
        else if (!strcmp(fact, "write") && !m->writesSelf) m->writesSelf = true;
        else if (!strcmp(fact, "transfer") && !m->transfer) m->transfer = true;
        else if (!strcmp(fact, "notrap") && !m->noTrap) m->noTrap = true;
        else if (!strcmp(fact, "wake") && !m->wake) m->wake = true;
        else if (!strcmp(fact, "publish") && !m->event) m->event = PE_PUBLISH;
        else if (!strcmp(fact, "hold") && !m->event) m->event = PE_HOLD;
        else if (!strcmp(fact, "read") && !m->event) m->event = PE_READ;
        else if (!strcmp(fact, "create") && !m->hook) m->hook = PH_CREATE;
        else if (!strcmp(fact, "complete") && !m->hook) m->hook = PH_COMPLETE;
        else if (!strcmp(fact, "release") && !m->hook) m->hook = PH_RELEASE;
        else if (!strcmp(fact, "clone") && !m->hook) m->hook = PH_CLONE;
        else return false;
    }
    if ((m->param == PT_RELATED || m->result == PT_RELATED) && !owner->related) return false;
    if (m->writesSelf && !m->mutableSelf) return false;
    if (m->transfer && (!m->mutableSelf || (m->param != PT_ITEM && m->param != PT_RELATED))) return false;
    switch (m->hook) {
    case PH_METHOD: return true;
    case PH_CREATE: return providerHas(owner, PF_STATE) && m->result == PT_SELF &&
                           (m->param == PT_VOID || m->param == PT_INT);
    case PH_COMPLETE: return providerHas(owner, PF_COMPLETION) && m->param == PT_VOID && m->result == PT_ITEM;
    case PH_RELEASE: return providerHas(owner, PF_RELEASE) && m->param == PT_VOID && m->result == PT_VOID;
    case PH_CLONE: return providerHas(owner, PF_CLONE) && m->param == PT_VOID && m->result == PT_SELF;
    default: return false;
    }
}

/** @brief Resolve the embedded and explicitly authorized contracts through a single reader. */
static bool readContract(ProviderCatalog *c, const char *path, const char *text, size_t len, bool embedded) {
    if (!text || memchr(text, 0, len)) {
        fprintf(stderr, "%s: unreadable native contract or embedded NUL\n", path);
        return false;
    }
    size_t first = c->families.len, lineNo = 0;
    char *next = arenaStrndup(c->arena, text, len);
    bool header = false, selected = false, poll = false;
    const char *native = NULL;
    ProviderLayout *driver = NULL;
    const char *why = "expected extc-process 1";
#define REQUIRE(test, error) do { if (!(test)) { why = error; goto fail; } } while (0)
    while (*next) {
        char *line = next;
        ++lineNo;
        next += strcspn(next, "\n");
        if (*next) *next++ = 0;
        char *v[20];
        int n = fields(line, v, 20);
        if (!n) continue;
        if (!header) {
            REQUIRE(n == 2 && !strcmp(v[0], "extc-process") && !strcmp(v[1], "1"), "expected extc-process 1");
            header = true;
        } else if (!strcmp(v[0], "layout")) {
            REQUIRE(embedded && layoutDirective(c, v, n), "invalid or unauthorized native layout");
        } else if (!strcmp(v[0], "probe")) {
            REQUIRE(embedded && n == 2, "only the prelude can define a probe");
            ProviderLayout *role = (ProviderLayout *)providerFamily(c, v[1]);
            REQUIRE(providerHas(role, PF_COMPLETION) && !role->probe, "invalid completion probe");
            role->probe = fragment(&next, &lineNo, "end-bind");
            REQUIRE(role->probe, "empty or unterminated probe");
        } else if (!strcmp(v[0], "bind")) {
            REQUIRE(n >= 8, "expected bind KEY RECEIVER MEMBER LABEL ARG INPUT OUTPUT [FACT...]");
            ProviderLayout *role = (ProviderLayout *)providerFamily(c, v[2]);
            REQUIRE(role && role->index >= first && (embedded || role == driver),
                    "native binding requires its own receiver and implementation");
            ProviderMethod method = {0};
            REQUIRE(signature(&method, role, v, n, embedded), "invalid or unauthorized native signature");
            REQUIRE(!providerMember(c, role, method.member) && !providerHook(role, method.hook),
                    "duplicate native member or lifecycle hook");
            method.code = fragment(&next, &lineNo, "end-bind");
            REQUIRE(method.code, "empty or unterminated native binding");
            defineMethod(c, role, method);
        } else if (!strcmp(v[0], "executor")) {
            REQUIRE(n == 2 && identifier(v[1]), "expected executor PREFIX");
            REQUIRE(!c->executor, "conflicting executor implementations");
            selected = true;
            c->executor = v[1];
        } else if (!strcmp(v[0], "implementation")) {
            REQUIRE(n == 3 && !driver && identifier(v[2]), "expected implementation RECEIVER PREFIX");
            driver = (ProviderLayout *)providerFamily(c, v[1]);
            REQUIRE(driver && driver->index >= first && providerHas(driver, PF_STATE | PF_TRANSFER),
                    "implementation requires an owned transfer family in this contract");
            for (size_t k = 0; k < first; ++k) {
                ProviderFamily f = *(ProviderFamily *)vecAt(&c->families, k);
                REQUIRE(!f->prefix || strcmp(f->prefix, v[2]), "duplicate native prefix");
            }
            driver->prefix = v[2];
        } else if (!strcmp(v[0], "native")) {
            REQUIRE(n == 1 && !native, "expected a single native block");
            native = fragment(&next, &lineNo, "end-native");
            REQUIRE(native, "empty or unterminated native block");
        } else if (!strcmp(v[0], "poll")) {
            REQUIRE(n == 3 && identifier(v[2]), "expected poll RECEIVER MEMBER");
            ProviderLayout *role = (ProviderLayout *)providerFamily(c, v[1]);
            REQUIRE(providerHas(role, PF_COMPLETION) && role->probe && !c->polling && !providerMember(c, role, v[2]),
                    "poll requires one unique completion receiver");
            defineMethod(c, role, (ProviderMethod){.member=v[2], .name="poll", .result=PT_BOOL,
                .hook=PH_POLL, .code=role->probe});
            c->polling = poll = true;
        } else if (!strcmp(v[0], "family")) {
            REQUIRE(n == 3 && identifier(v[1]), "expected family NAME PROTOTYPE");
            ProviderFamily parent = providerFamily(c, v[2]);
            REQUIRE(parent && !parent->prototype && providerHas(parent, PF_STATE),
                    "expected a built-in state owner, never a completion capability");
            REQUIRE(!providerFamily(c, v[1]) && strcmp(v[1], "domain") && strcmp(v[1], "unit"),
                    "duplicate native receiver");
            defineFamily(c, v[1], (ProviderLayout){.prototype=parent, .flags=parent->flags,
                        .library=parent->library, .related=parent->related});
            bufPrintf(&c->declarations, "\nstruct %s<T> { unit: bool }\n", v[1]);
        } else if (!strcmp(v[0], "method")) {
            REQUIRE(n == 4 && identifier(v[2]), "expected method NAME MEMBER PROTOTYPE_MEMBER");
            ProviderLayout *role = (ProviderLayout *)providerFamily(c, v[1]);
            REQUIRE(role && role->index >= first, "receiver must belong to this contract");
            ProviderId source = providerMember(c, role->prototype, v[3]);
            REQUIRE(source && source->hook != PH_COMPLETE, "unknown or inapplicable native operation");
            REQUIRE(!providerMember(c, role, v[2]) && !providerHook(role, source->hook),
                    "duplicate native member or lifecycle hook");
            ProviderMethod method = *source;
            method.member = v[2];
            defineMethod(c, role, method);
        } else {
            REQUIRE(false, "unrecognized native contract directive");
        }
    }
    REQUIRE(header && (c->families.len > first || selected || poll), "missing header or empty contract");
    REQUIRE(!selected || !driver, "executor and state implementation require distinct contracts");
    REQUIRE((selected || driver) == (native != NULL), "expected a matching native implementation block");
    if (selected) c->executorBody = native;
    if (driver) {
        driver->native = native;
        c->nativeStates = true;
    }
    for (size_t i = first; i < c->families.len; ++i) {
        ProviderFamily f = *(ProviderFamily *)vecAt(&c->families, i);
        if (providerHas(f, PF_STATE)) REQUIRE(providerHook(f, PH_CREATE), "missing ownership constructor");
        if (providerHas(f, PF_COMPLETION)) REQUIRE(providerHook(f, PH_COMPLETE), "missing completion operation");
        if (providerHas(f, PF_RELEASE)) REQUIRE(providerHook(f, PH_RELEASE), "missing release operation");
        if (providerHas(f, PF_CLONE)) REQUIRE(providerHook(f, PH_CLONE), "missing clone operation");
    }
#undef REQUIRE
    return true;
fail:
    fprintf(stderr, "%s:%zu: error: %s\n", path, lineNo, why);
    return false;
}

/** @brief Read one explicitly selected package without prelude privileges. */
bool providerLoad(ProviderCatalog *c, const char *path, const char *text, size_t len) {
    return readContract(c, path, text, len, false);
}

/** @brief Construct the per-compilation namespace from embedded standard declarations. */
ProviderCatalog *providerNew(Arena *arena) {
    extern const unsigned char extc_process[];
    extern const unsigned long extc_process_len;
    ProviderCatalog *c = arenaAllocZero(arena, sizeof *c);
    c->arena = arena;
    vecInit(&c->families, arena, sizeof(ProviderFamily));
    vecInit(&c->methods, arena, sizeof(ProviderId));
    bufInit(&c->declarations, arena);
    if (!readContract(c, "<prelude>/process.extabi", (const char *)extc_process,
                      (size_t)extc_process_len, true)) return NULL;
    return c;
}
