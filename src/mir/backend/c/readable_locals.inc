/* Place declarations on the final structured control flow, before renaming.
 * We only consume uninitialized, automatic slots from the function prologue.
 * The initializer, if any, always runs at the original assignment. */
typedef struct RcLocalSlot RcLocalSlot;
typedef struct RcLocalLine RcLocalLine;
struct RcLocalLine {
    const char *start, *text, *end;
    RcLocalLine *parent, *close, *skipUntil, *lastBackEdge, *restart;
    RcLocalSlot *before, *init, *decl;
    bool moved;
};

typedef struct RcLocalJump {
    size_t id;
    RcLocalLine *first, *label;
    struct RcLocalJump *next;
} RcLocalJump;

static RcLocalJump *rcLocalTarget(Arena *a, RcLocalJump **head, size_t id) {
    for (RcLocalJump *j = *head; j; j = j->next)
        if (j->id == id) return j;
    RcLocalJump *j = arenaAlloc(a, sizeof *j);
    *j = (RcLocalJump){.id=id, .next=*head};
    return *head = j;
}

struct RcLocalSlot {
    RcLocalSlot *hashNext, *next;
    const char *name;
    size_t len;
    RcLocalLine *decl, *outer, *first, *last, *scope;
    bool scalar, store, merge, pinned;
};

/* Only xN slots and uninitialized vN join slots. In particular, a zero
 * initializer may be visible to root tracking even before the first store. */
static const char *rcLocalDecl(const char *s, bool *scalar) {
    const char *base = !strncmp(s, "const ", 6) ? s + 6 : s;
    const char *p = rcExprScalar(base);
    if (!strncmp(base, "double ", 7)) p = base + 6;
    if (!strncmp(base, "float ", 6)) p = base + 5;
    *scalar = p != base;
    if (!*scalar) p = rcExprNumber(base, 't');
    if (p == base) return NULL;
    if (!strncmp(p, " * ", 3)) p += 2;
    else if (base != s) return NULL;
    if (*p++ != ' ' || (*p != 'x' && *p != 'v')) return NULL;
    const char *q = rcExprNumber(p, *p);
    if (q == p || *q != ';') return NULL;
    if (q[1] == '\n') return p;
    if (*p != 'v') return NULL;
    if (strncmp(q, "; (void)&", 9) || strncmp(q + 9, p, q - p)) return NULL;
    return !strncmp(q + 9 + (q-p), ";\n", 2) ? p : NULL;
}

static bool rcLocalAddress(const char *start, const char *p) {
    while (p > start && (p[-1] == '(' || isspace((unsigned char)p[-1]))) --p;
    return p > start && p[-1] == '&' && (p == start+1 || p[-2] != '&');
}

/* A non-VLA's storage duration starts on entry to its enclosing block.
 * Re-executing even a bare declaration can make the value indeterminate
 * (C11 6.8p3), so keep it before any enclosing back edge. Never narrow the block, or
 * create an initializer, when the address of the slot is observable.
 * Narrow a scalar into a child only when its first occurrence is
 * a direct assignment there, every use is inside that block, and no label
 * can enter past the assignment. This also proves reinitialization on every
 * iteration. Otherwise keep the declaration before the outer statement. */
static const char *rcLocalize(Arena *arena, const char *body) {
    const char *start = strchr(body, '\n');
    if (!start || start == body || start[-1] != '{') return body;
    size_t count = 1;
    for (const char *p = start; *p; ++p) count += *p == '\n';
    RcLocalLine *lines = arenaAllocZero(arena, count * sizeof *lines);
    RcLocalSlot **slots = arenaAllocZero(arena, count * sizeof *slots);
    RcLocalJump **jumps = arenaAllocZero(arena, count * sizeof *jumps);
    RcLocalLine **stack = arenaAlloc(arena, count * sizeof *stack);
    RcLocalLine *outer = NULL;
    size_t depth = 0, n = 0;
    bool statement = true;
    const char *s = start + 1;
    while (*s) {
        RcLocalLine *line = lines + n++;
        line->start = s;
        while (*s == ' ') ++s;
        line->text = s;
        const char *end = strchr(s, '\n');
        if (!end) end = s + strlen(s);
        line->end = end + (*end != 0);
        if (end > s && end[-1] == '\\') return body;
        if (*s == '#') {
            /* The emitter's optional stack probe precedes every local. */
            if (!strncmp(s, "#ifdef EXTC_MIR_FRAME\n", 22) ||
                !strncmp(s, "#else\n", 6) || !strncmp(s, "#endif\n", 7)) {
                s = line->end;
                continue;
            }
            return body;
        }
        if (!depth && *s == '}') {
            if (end != s+1 || *line->end) return body;
            break;
        }
        if (s == end) { s = line->end; continue; }
        /* A label may lead into the enclosing block but not into a child
         * selected for narrowing. Directives and switch bodies opt out. */
        const char *lead = rcToken(s, end);
        if (rcAlpha(*s) && lead < end && *lead == ':') {
            if (depth || *s != 'b') return body;
            size_t id = rcIndex(s+1, lead);
            RcLocalJump *j = rcLocalTarget(arena, jumps + id % count, id);
            j->label = line;
            if (j->first) j->first->skipUntil = line;
        }
        if ((lead-s == 6 && !memcmp(s, "switch", 6)) ||
            (lead-s == 4 && !memcmp(s, "case", 4))) return body;
        if (!depth && statement) outer = line;
        bool scalar;
        const char *name = !depth && statement ? rcLocalDecl(s, &scalar) : NULL;
        if (name) {
            const char *q = rcExprNumber(name, *name);
            size_t key = rcIndex(name+1, q) % count;
            RcLocalSlot *slot = arenaAllocZero(arena, sizeof *slot);
            *slot = (RcLocalSlot){.name=name, .len=(size_t)(q-name), .decl=line,
                                  .scalar=scalar, .hashNext=slots[key]};
            slots[key] = line->decl = slot;
        }
        int braces = 0;
        for (const char *p = s, *q; p < end; p = q) {
            q = rcToken(p, end);
            if (*p == '/' && p[1] == '*') return body;
            if (*p == '{') ++braces;
            if (*p == '}') --braces;
            if (q-p == 4 && !memcmp(p, "goto", 4)) {
                if (*q != ' ' || q[1] != 'b') return body;
                const char *target = rcExprNumber(q+1, 'b');
                if (*target != ';') return body;
                size_t id = rcIndex(q+2, target);
                RcLocalJump *j = rcLocalTarget(arena, jumps + id % count, id);
                if (j->label) j->label->lastBackEdge = line;
                else if (!j->first) j->first = line;
            }
            if (name || (*p != 'x' && *p != 'v') || !rcDigit(p[1]) || rcExprMember(s, p)) continue;
            size_t key = rcIndex(p+1, q) % count;
            for (RcLocalSlot *v = slots[key]; v; v = v->hashNext) {
                if (v->len != (size_t)(q-p) || memcmp(v->name, p, v->len)) continue;
                if (rcLocalAddress(body, p)) v->pinned = true;
                if (!v->first) {
                    v->outer = outer;
                    v->first = line;
                    v->scope = depth ? stack[depth-1] : NULL;
                    v->store = statement && p == s && end[-1] == ';' && !strncmp(q, " = ", 3);
                    v->merge = v->store && v->name[v->len + 1] == '\n';
                } else if (v->first == line) {
                    /* Don't infer a definition from a self-reference. The
                     * only extra occurrence accepted here is a final cast
                     * to void that the emitter adds to suppress warnings. */
                    if (p-s < 8 || memcmp(p-8, "; (void)", 8) || q+1 != end || *q != ';')
                        v->merge = false;
                }
                v->last = line;
                break;
            }
        }
        bool alternate = !strncmp(s, "} else {\n", 9);
        if (braces < -1 || braces > 1) return body;
        if (braces < 0 || alternate) {
            if (!depth) return body;
            stack[--depth]->close = line;
        }
        if (braces > 0 || alternate) {
            line->parent = depth ? stack[depth-1] : NULL;
            stack[depth++] = line;
        }
        statement = end[-1] == ';' || end[-1] == '{' || end[-1] == '}';
        s = line->end;
    }
    if (depth) return body;
    /* Forward jumps to root labels can skip stores, but shouldn't jump
     * across the initialization of a new C declaration. Mark the union
     * of their intervals. No root label can enter a nested block. */
    RcLocalLine *until = lines, *restart = NULL, *last = lines;
    for (size_t j = 0; j < n; ++j) {
        if (lines[j].skipUntil && lines[j].skipUntil > until) until = lines[j].skipUntil;
        lines[j].skipUntil = until;
        /* Merge intersecting back edges, including jumps between loops. */
        if (lines[j].lastBackEdge) {
            if (last < lines+j || !restart) restart = lines+j;
            if (last < lines[j].lastBackEdge) last = lines[j].lastBackEdge;
        }
        if (lines+j <= last) lines[j].restart = restart;
    }
    bool changed = false;
    for (size_t j = n; j--;) {
        RcLocalSlot *v = lines[j].decl;
        /* A textual read before a store can be fed by a later predecessor
         * jumping backwards. Keep those join slots before the control flow. */
        if (!v || !v->store || !v->outer || v->outer <= v->decl) continue;
        RcLocalLine *to = v->outer;
        bool canInit = v->scope ? v->scalar : v->first->skipUntil <= v->first;
        if (!v->pinned && v->merge && canInit) {
            /* A plain block enclosing the assignment may also compute a
             * condition. If later uses are outside, keep that scope intact
             * and place the declaration just ahead of it. Never cross the
             * header of an if/else, loop or labelled block in this walk. */
            RcLocalLine *scope = v->scope, *place = v->first;
            while (scope && v->last >= scope->close && !strncmp(scope->text, "{\n", 2)) {
                place = scope;
                scope = scope->parent;
            }
            if (!scope || v->last < scope->close) {
                if (place == v->first) {
                    place->init = v;
                    to = NULL;
                } else to = place;
            }
        }
        if (to) {
            if (to->restart) to = to->restart;
            if (to <= v->decl) continue;
            v->next = to->before;
            to->before = v;
        }
        changed = true;
        lines[j].moved = true;
    }
    if (!changed) return body;
    Buf result;
    bufInit(&result, arena);
    bufPutn(&result, body, start+1-body);
    for (size_t i = 0; i < n; ++i) {
        RcLocalLine *line = lines+i;
        for (RcLocalSlot *v = line->before; v; v = v->next) {
            if (line->restart == line) bufPuts(&result, "    ");
            else bufPutn(&result, line->start, line->text - line->start);
            bufPutn(&result, v->decl->text, v->decl->end - v->decl->text);
        }
        if (line->moved) continue;
        bufPutn(&result, line->start, line->text - line->start);
        if (line->init) {
            const char *type = line->init->decl->text;
            bufPutn(&result, type, line->init->name - type);
        }
        bufPutn(&result, line->text, line->end-line->text);
    }
    return bufCstr(&result);
}
