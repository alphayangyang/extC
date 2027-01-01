/* The integer part of mcExpression, after single-use folding. Only consume
 * complete expressions in known statement positions. Unsupported operators,
 * calls, macros and non-integer conversions keep their original spelling.
 * No reassociation, cancellation, duplication or motion across statements. */
typedef struct RcIntDecl {
    const char *name, *type;
    size_t length;
    struct RcIntDecl *next;
} RcIntDecl;

typedef struct {
    Arena *a;
    RcIntDecl **table;
    size_t slots;
} RcArith;

typedef struct {
    const char *text, *type;
    const char *number;       /* exact small decimal, before any narrowing */
    const char *asOperand;    /* value consumed by an explicit uint64_t cast */
    const char *carrier;      /* untruncated unsigned calculation */
    const char *left, *right; /* operands for an exact compound assignment */
    bool constant;           /* keep explicit truncation of constant arithmetic */
    char op;
} RcIntValue;

static const char *rcIntType(const char **cursor) {
    const char *p = *cursor;
    if (*p != 'u' && *p != 'i') return NULL;
    static const char *const types[] = {
        "int8_t", "int16_t", "int32_t", "int64_t",
        "uint8_t", "uint16_t", "uint32_t", "uint64_t"
    };
    for (size_t i = 0; i < sizeof types / sizeof *types; ++i) {
        size_t n = strlen(types[i]);
        if (!strncmp(p, types[i], n)) {
            *cursor += n;
            return types[i];
        }
    }
    return NULL;
}

/* In the emitter's namespace xN denotes a slot, vN a result. A direct
 * declaration (including a parameter) gives its exact C type. */
static const char *rcIntSlot(RcArith *r, const char *p, const char *q, const char *type) {
    if (p == q || (*p != 'x' && *p != 'v')) return NULL;
    size_t id = rcIndex(p + 1, q);
    if (id == SIZE_MAX) return NULL;
    RcIntDecl **slot = r->table + (id % r->slots);
    for (RcIntDecl *it = *slot; it; it = it->next)
        if (it->length == (size_t)(q-p) && !memcmp(it->name, p, it->length)) {
            if (type && it->type && strcmp(it->type, type)) it->type = NULL;
            return it->type;
        }
    if (type) {
        RcIntDecl *it = arenaAlloc(r->a, sizeof *it);
        *it = (RcIntDecl){p, type, (size_t)(q-p), *slot};
        *slot = it;
    }
    return type;
}

static bool rcIntIs(const char *type, const char *match) {
    return type && match && !strcmp(type, match);
}

/* Keep decimal suffixes in untyped contexts. A conversion to an integer
 * destination can use the shorter literal only if the value survives each
 * intervening cast, e.g. (int8_t)255LL must not become 255. */
static bool rcIntFits(const char *type, const char *literal) {
    const char *width = type + (*type == 'u') + 3;
    int bits = atoi(width);
    long long n = strtoll(literal, NULL, 10);
    if (*type == 'u') return n >= 0 && (bits >= 32 || n < (1LL << bits));
    return bits >= 32 || (n >= -(1LL << (bits-1)) && n < (1LL << (bits-1)));
}

static RcIntValue rcIntCast(RcArith *r, const char *type, RcIntValue v) {
    if (rcIntIs(type, v.type)) {
        /* Only the outer carrier conversion belongs to this operation.
         * A nested explicit conversion may have started from a float. */
        v.asOperand = NULL;
        return v;
    }
    if (v.number && !rcIntFits(type, v.number)) v.number = NULL;
    /* A 64-bit signed round trip preserves every bit on extC targets.
     * Never peel the intermediate truncation of a narrower result. */
    if (rcIntIs(type, "uint64_t") && v.carrier && rcIntIs(v.type, "int64_t"))
        return (RcIntValue){.type=type, .text=arenaPrintf(r->a, "(%s)", v.carrier),
                            .constant=v.constant};
    const char *inner = v.number ? v.number : v.text;
    const char *text = arenaPrintf(r->a, "(%s)%s", type, inner);
    if (v.carrier && rcIntIs(v.type, "uint64_t")) {
        v.type = type;
        v.text = text;
        v.asOperand = NULL;
        return v;
    }
    return (RcIntValue){.type=type, .text=text, .number=v.number, .constant=v.constant,
                        .asOperand=rcIntIs(type, "uint64_t") ? inner : NULL};
}

static bool rcIntParse(RcArith *, const char **, RcIntValue *, unsigned);

static bool rcIntTerm(RcArith *r, const char **pos, RcIntValue *v, unsigned depth) {
    if (depth > 48) return false;
    const char *p = *pos;
    if (*p == '(') {
        ++p;
        const char *type = rcIntType(&p);
        if (type) {
            if (*p++ != ')' || !rcIntTerm(r, &p, v, depth+1)) return false;
            *v = rcIntCast(r, type, *v);
        } else if (!rcIntParse(r, &p, v, depth+1) || *p++ != ')') return false;
    } else if (*p == 'v' || *p == 'x' || *p == 'g') {
        const char *q = rcExprNumber(p, *p);
        if (q == p) return false;
        v->type = rcIntSlot(r, p, q, NULL);
        while (*q == '.' || !strncmp(q, "->", 2)) {
            q += *q == '.' ? 1 : 2;
            const char *end = rcExprField(q);
            if (end == q) return false;
            q = end;
            v->type = NULL;
        }
        v->text = arenaStrndup(r->a, p, q-p);
        p = q;
    } else {
        const char *start = p;
        if (*p == '-') ++p;
        if (!rcDigit(*p) || (*p == '0' && rcDigit(p[1]))) return false;
        const char *digits = p;
        while (rcDigit(*p)) ++p;
        const char *end = p;
        if (*p == 'U') ++p;
        if (strncmp(p, "LL", 2)) return false;
        p += 2;
        v->text = arenaStrndup(r->a, start, p-start);
        v->constant = true;
        if (!(*start == '-' && *end == 'U') &&
            (end-digits < 10 || (end-digits == 10 && memcmp(digits, "2147483647", 10) <= 0)))
            v->number = arenaStrndup(r->a, start, end-start);
    }
    *pos = p;
    return true;
}

/* The two explicit conversions in an ordinary binary instruction already
 * establish integer operands. One uint64_t operand suffices for usual
 * arithmetic conversions. Do not apply that rule to shifts or comparisons. */
static bool rcIntParse(RcArith *r, const char **pos, RcIntValue *v, unsigned depth) {
    if (!rcIntTerm(r, pos, v, depth)) return false;
    const char *p = *pos;
    if (*p != ' ' || !p[1]) return true;
    /* Division and shift checks are separate statements. Keep both operand
     * types, simplifying only a conversion to the already known type. */
    if (!strncmp(p, " << ", 4) || !strncmp(p, " >> ", 4) ||
        !strncmp(p, " / ", 3) || !strncmp(p, " % ", 3)) {
        const char *sep = p;
        int len = p[1] == '<' || p[1] == '>' ? 4 : 3;
        p += len;
        RcIntValue b = {0};
        if (!rcIntTerm(r, &p, &b, depth) || !rcIntIs(b.type, v->type) ||
            !(rcIntIs(v->type, "int64_t") || rcIntIs(v->type, "uint64_t"))) return false;
        const char *s = arenaPrintf(r->a, "(%s%.*s%s)", v->text, len, sep, b.text);
        *v = (RcIntValue){.type=v->type, .text=s, .constant=v->constant && b.constant};
        *pos = p;
        return true;
    }
    if (!strchr("+-*&|^", p[1]) || p[2] != ' ') return true;
    char op = p[1];
    p += 3;
    RcIntValue b = {0};
    if (!rcIntTerm(r, &p, &b, depth) || !rcIntIs(v->type, "uint64_t") ||
        !rcIntIs(b.type, "uint64_t")) return false;
    const char *aText = v->text, *bText = b.text;
    if (b.asOperand) bText = b.asOperand;
    else if (v->asOperand) aText = v->asOperand;
    const char *calc = arenaPrintf(r->a, "%s %c %s", aText, op, bText);
    const char *rhs = b.number && *b.number != '-' ? arenaPrintf(r->a, "%sULL", b.number) : b.text;
    *v = (RcIntValue){.type="uint64_t", .text=arenaPrintf(r->a, "(%s)", calc),
                      .carrier=calc, .left=v->asOperand ? v->asOperand : v->text, .right=rhs,
                      .constant=v->constant && b.constant, .op=op};
    *pos = p;
    return true;
}

static const char *rcIntCompare(const char *p) {
    static const char *const operators[] = {" == ", " != ", " < ", " > ", " <= ", " >= "};
    for (size_t i = 0; i < sizeof operators / sizeof *operators; ++i)
        if (!strncmp(p, operators[i], strlen(operators[i]))) return operators[i];
    return NULL;
}

/* The flow writer inverts conditions to generate guards. Relational
 * operators on floating inputs are not complements in the presence of NaN. */
static const char *rcInvertTest(Arena *arena, const char *cond, size_t len) {
    const char *end = cond + len;
    if (len > 1 && *cond == '!' && rcExprPlace(cond+1) == end)
        return arenaStrndup(arena, cond+1, len-1);
    int depth = 0;
    const char *op = NULL;
    for (const char *p = cond; p < end;) {
        if (*p == '(') ++depth;
        if (*p == ')') --depth;
        if (!depth && (*p == '?' || *p == ',' || (p+1 < end &&
            (*p == '&' || *p == '|') && p[1] == *p))) return NULL;
        if (!depth && *p == ' ') {
            if (op || end-p < 4 || (memcmp(p," == ",4) && memcmp(p," != ",4))) return NULL;
            op = p;
            p += 4;
        } else p = rcToken(p, end);
    }
    if (!op || depth) return NULL;
    return arenaPrintf(arena, "%.*s %s %.*s", (int)(op-cond), cond, op[1]=='=' ? "!=" : "==",
                       (int)(end-op-4), op+4);
}

static const char *rcIntCmpOperand(RcIntValue x) {
    return x.number && rcIntIs(x.type, "int32_t") ? x.number : x.text;
}

/* Locate the end of a generated place without touching its projections.
 * Only an unprojected slot will have a known type for compound assignment. */
static const char *rcArithPlace(const char *p) {
    for (;;) {
        if (*p == '[') {
            const char *index = p+1;
            if (*index == 'x' || *index == 'v') p = rcExprNumber(index, *index);
            else {
                p = index;
                if (!strncmp(p, "(int32_t)", 9)) p += 9;
                if (!rcDigit(*p)) return index-1;
                while (rcDigit(*p)) ++p;
                if (!strncmp(p, "LL", 2)) p += 2;
            }
            if (*p != ']') return index-1;
            ++p;
        } else if (*p == '.' || !strncmp(p, "->", 2)) {
            p += *p == '.' ? 1 : 2;
            p = rcExprField(p);
        } else return p;
    }
}

static const char *rcArithLine(RcArith *r, const char *s) {
    const char *p = s;
    while (*p == ' ') ++p;
    const char *stmt = p, *slot = NULL, *type = NULL;
    size_t n = 0;
    bool test = !strncmp(p, "if (", 4);
    bool negated = test && !strncmp(p+4, "!(", 2);
    if (test) p += negated ? 6 : 4;
    else if (!strncmp(p, "return ", 7)) p += 7;
    else {
        const char *decl = rcIntType(&p);
        if (decl && *p++ != ' ') return s;
        if (!decl && !strncmp(p, "bool ", 5)) p += 5;
        slot = p;
        if (*p != 'x' && *p != 'v' && *p != 'g') return s;
        p = rcExprNumber(p, *p);
        if (slot == p) return s;
        p = rcArithPlace(p);
        n = p-slot;
        type = decl ? decl : rcIntSlot(r, slot, p, NULL);
        if (strncmp(p, " = ", 3)) return s;
        p += 3;
    }
    const char *rhs = p;
    if (!test && (!strncmp(p, "(bool)true;", 11) || !strncmp(p, "(bool)false;", 12)))
        return arenaPrintf(r->a, "%.*s%s", (int)(rhs-s), s, p+6);
    RcIntValue v = {0};
    if (!rcIntParse(r, &p, &v, 0)) return s;
    const char *text = v.text, *op = rcIntCompare(p);
    if (negated && !op) return s;
    if (op) {
        p += strlen(op);
        RcIntValue b = {0};
        if (!rcIntParse(r, &p, &b, 0)) return s;
        if (negated) {
            /* Only integer comparisons have a total order. Projections
             * without an explicit type and floating values opt out. */
            if (!v.type || !b.type || *p != ')') return s;
            if (op[1] == '<') op = op[2] == '=' ? " > " : " >= ";
            else if (op[1] == '>') op = op[2] == '=' ? " < " : " <= ";
            else return s;
            rhs -= 2;
            ++p;
        }
        text = arenaPrintf(r->a, "%s%s%s", rcIntCmpOperand(v), op, rcIntCmpOperand(b));
    } else if (v.number && !test && (type || v.type)) text = v.number;
    /* An explicit result cast documents intentional wraparound, and
     * prevents C compilers diagnosing an overflowing constant initializer. */
    else if (v.carrier && (rcIntIs(v.type, "uint64_t") || (!v.constant && rcIntIs(v.type, type))))
        text = v.carrier;
    if (test ? strncmp(p, ") ", 2) : *p != ';') return s;
    if (!op && v.op && stmt == slot && *slot == 'x' && rcIntIs(type, v.type) &&
        strlen(v.left) == n && !memcmp(slot, v.left, n)) {
        if (rcIntIs(type, "uint64_t") && (v.op == '+' || v.op == '-') && !strcmp(v.right, "1ULL"))
            return arenaPrintf(r->a, "%.*s%c%c%.*s%s", (int)(stmt-s), s, v.op, v.op, (int)n, slot, p);
        return arenaPrintf(r->a, "%.*s %c= %s%s", (int)(slot+n-s), s, v.op, v.right, p);
    }
    return arenaPrintf(r->a, "%.*s%s%s", (int)(rhs-s), s, text, p);
}

static const char *rcArithmetic(Arena *a, const char *body) {
    if (strstr(body, "#define") || strstr(body, "\\\n")) return body;
    RcArith r = {.a=a, .slots=1+strlen(body)/32};
    r.table = arenaAllocZero(a, r.slots * sizeof *r.table);
    const char *limit = body + strlen(body);
    for (const char *p = body, *end; p < limit; p = end) {
        end = rcToken(p, limit);
        if (*p == '#' && strncmp(p, "#ifdef EXTC_MIR_FRAME", 21) &&
            strncmp(p, "#else", 5) && strncmp(p, "#endif", 6)) return body;
        if ((*p == '/' && (p[1]=='/' || p[1]=='*')) ||
            (end-p == 8 && !memcmp(p, "volatile", 8)) ||
            (end-p == 7 && !memcmp(p, "_Atomic", 7))) return body;
        const char *q = p;
        const char *type = rcIntType(&q);
        if (type && *q == ' ' && (q[1] == 'v' || q[1] == 'x'))
            rcIntSlot(&r, q+1, rcExprNumber(q+1, q[1]), type);
    }
    Buf out;
    bufInit(&out, a);
    char *copy = arenaStrndup(a, body, limit-body);
    for (char *s = copy, *next; s; s = next) {
        next = strchr(s, '\n');
        if (next) *next++ = 0;
        bufPuts(&out, rcArithLine(&r, s));
        if (next) bufPutc(&out, '\n');
    }
    return bufCstr(&out);
}
