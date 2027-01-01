/* Only match complete, known mcInstruction lines. A run consists entirely
 * of ordinary scalar initializers. Every other line ends the run, even an
 * unrecognized load. The last line may consume values before its effect.
 * No rewriting of arbitrary C, including embedded C and frame aliases. */
typedef struct RcExprId {
    const char *name;
    size_t length, occurrences, refs, last;
    const char *type;
    bool assigned;
    const char **definition, *replacement;
    struct RcExprId *next;
} RcExprId;

typedef struct {
    Arena *arena;
    RcExprId **table;
    size_t slots;
} RcExprMap;

static bool rcExprDigit(char c) { return c >= '0' && c <= '9'; }
static bool rcExprWord(char c) {
    return rcExprDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

/* Return p on mismatch. Reject partial names such as v12_bytes. */
static const char *rcExprNumber(const char *p, char prefix) {
    if (*p != prefix || !rcExprDigit(p[1])) return p;
    const char *q = p + 2;
    while (rcExprDigit(*q)) q++;
    return rcExprWord(*q) ? p : q;
}

/* Record fields already have source-derived C names. A field named v2
 * must never be mistaken for a use of instruction v2. */
static bool rcExprMember(const char *start, const char *p) {
    return (p > start && p[-1] == '.') || (p - start >= 2 && p[-2] == '-' && p[-1] == '>');
}

static const char *rcExprField(const char *p) {
    if (!rcExprWord(*p) || rcExprDigit(*p)) return p;
    do p++; while (rcExprWord(*p));
    return p;
}

/* Instruction numbers are module-wide, so a tiny function can have large ids. */
static RcExprId *rcExprLookup(RcExprMap *map, const char *p, const char *end) {
    size_t hash = 0, n = (size_t)(end - p);
    for (size_t j = 0; j < n; ++j) hash = hash * 31 + (unsigned char)p[j];
    RcExprId **head = &map->table[hash % map->slots];
    for (RcExprId *id = *head; id; id = id->next)
        if (id->length == n && !memcmp(id->name, p, n)) return id;
    RcExprId *id = arenaAllocZero(map->arena, sizeof *id);
    id->name = p;
    id->length = n;
    id->next = *head;
    return *head = id;
}

/* Count ALL occurrences, even in otherwise unknown statements, including
 * writes, addresses, roots, sizeof and checks. Use a separate count for
 * removing warning suppressions on variables already read elsewhere. */
static void rcExprCount(RcExprMap *map, const char *line, size_t index) {
    for (const char *p = line; *p;) {
        if (*p == '"' || *p == '\'') {
            char quote = *p++;
            while (*p && *p != quote) p += (*p == '\\' && p[1]) ? 2 : 1;
            if (*p) p++;
        } else if (rcExprWord(*p)) {
            const char *end = (*p == 'v' || *p == 'x') ? rcExprNumber(p, *p) : p;
            if (end != p && !rcExprMember(line, p)) {
                RcExprId *id = rcExprLookup(map, p, end);
                id->occurrences++;
                id->last = index;
                bool silence = *end == ';' &&
                    ((p - line >= 6 && !memcmp(p - 6, "(void)", 6)) ||
                     (p - line >= 7 && !memcmp(p - 7, "(void)&", 7)));
                /* A declaration alone is not a read. Retain warning
                 * suppressions for partial writes through array fields. */
                const char *start = line;
                while (*start == ' ') ++start;
                bool write = !strncmp(end, " = ", 3) && (*p == 'x' || p == start);
                if (write) id->assigned = true;
                if (*end == '.' && strstr(end, " = ")) write = true;
                if (!silence && !write) id->refs++;
            }
            while (rcExprWord(*p)) p++;
        } else p++;
    }
}

static const char *rcExprScalar(const char *p) {
    const char *q = p + (*p == 'u');
    if (!strncmp(q, "int", 3)) {
        q += 3;
        if (!strncmp(q, "8_t", 3)) return q + 3;
        if (!strncmp(q, "16_t", 4) || !strncmp(q, "32_t", 4) ||
            !strncmp(q, "64_t", 4)) return q + 4;
    }
    return !strncmp(p, "bool", 4) ? p + 4 : p;
}

/* Only accept arithmetic with the original unsigned carrier and explicit
 * result cast. Division, shifts, floating point and short-circuit operators
 * stay in their own statements, as do all their checks. */
static bool rcExprArithmetic(const char *p, const char *type) {
    if (*p++ != '(' || strncmp(p, type, strlen(type))) return false;
    p += strlen(type);
    if (strncmp(p, ")(", 2)) return false;
    p += 2;
    for (int j = 0; j < 2; ++j) {
        if (strncmp(p, "(uint64_t)", 10)) return false;
        p += 10;
        const char *end = rcExprNumber(p, 'v');
        if (end == p) return false;
        p = end;
        if (!j) {
            if (p[0] != ' ' || !p[1] || !strchr("+-*&|^", p[1]) || p[2] != ' ') return false;
            p += 3;
        }
    }
    return !strcmp(p, ")");
}

/* A final direct call can consume by-value arguments. No expressions,
 * addresses, nested calls or macro invocations are accepted here. */
static bool rcExprCall(const char *p) {
    const char *q = rcExprNumber(p, 'f');
    if (q == p || *q++ != '(') return false;
    if (!strcmp(q, ")")) return true;
    for (;;) {
        p = rcExprNumber(q, 'v');
        if (p == q) return false;
        if (!strcmp(p, ")")) return true;
        if (strncmp(p, ", ", 2)) return false;
        q = p + 2;
    }
}

/* Look through a final integer conversion or unsigned negation. Even
 * when the input is a narrow integer the emitter's cast must stay. */
static bool rcExprUnary(const char *p) {
    if (*p++ != '(') return false;
    const char *q = rcExprScalar(p);
    if (q == p || *q != ')') return false;
    p = q + 1;
    if (*p == 'v') return !*rcExprNumber(p, 'v');
    if (strncmp(p, "(-(uint64_t)v", 13) && strncmp(p, "(~(uint64_t)v", 13)) return false;
    return !strcmp(rcExprNumber(p+12, 'v'), ")");
}

/* An existing check stays before this expression. Allow its operands to
 * be spelled in place, never move a division or a shift to a later line. */
static bool rcExprChecked(const char *p) {
    if (*p++ != '(') return false;
    const char *q = rcExprScalar(p);
    if (q == p || strncmp(q, ")(", 2)) return false;
    p = q + 2;
    for (int i = 0; i < 2; ++i) {
        if (*p++ != '(') return false;
        q = rcExprScalar(p);
        if (q == p || *q != ')' || q[1] != 'v') return false;
        p = rcExprNumber(q+1, 'v');
        if (!i) {
            if (!strncmp(p, " / ", 3) || !strncmp(p, " % ", 3)) p += 3;
            else if (!strncmp(p, " << ", 4) || !strncmp(p, " >> ", 4)) p += 4;
            else return false;
        }
    }
    return !strcmp(p, ")");
}

/* Exactly the projections emitted by mcLvalue. A store through a pointer
 * consumes the pointer, a direct assignment to a slot never consumes it. */
static const char *rcExprPlace(const char *p) {
    const char *start = p;
    bool deref = !strncmp(p, "(*", 2);
    if (deref) p += 2;
    if (*p != 'x' && *p != 'v' && *p != 'g') return start;
    const char *q = rcExprNumber(p, *p);
    if (q == p) return start;
    if (deref) return *q == ')' ? q + 1 : start;
    while (*q == '.' || !strncmp(q, "->", 2)) {
        p = q + (*q == '.' ? 1 : 2);
        q = rcExprField(p);
        if (q == p) return start;
        if (*q == '[') {
            p = q + 1;
            q = rcExprNumber(p, 'v');
            if (q == p || *q != ']') return start;
            ++q;
        }
    }
    return q;
}

typedef enum {
    RC_EXPR_STOP, RC_EXPR_SINK, RC_EXPR_ASSIGN, RC_EXPR_RETURN, RC_EXPR_IF, RC_EXPR_CALL,
    RC_EXPR_TEST, RC_EXPR_RESULT, RC_EXPR_EXACT, RC_EXPR_CONVERT
} RcExprKind;

typedef struct {
    RcExprKind kind;
    RcExprId *id, *silenced;
    const char *stmt, *type, *rhs;
    size_t suffix;
} RcExprLine;

static bool rcExprTag(const char *p) {
    if (strncmp(p, "{ .tag = ", 9) || !rcDigit(p[9])) return false;
    p += 9;
    while (rcDigit(*p)) ++p;
    if (*p++ != 'U') return false;
    if (!strcmp(p, " }")) return true;
    if (strncmp(p, ", .data.v", 9)) return false;
    p = rcExprNumber(p+8, 'v');
    if (strncmp(p, ".f0 = v", 7)) return false;
    return !strcmp(rcExprNumber(p+6, 'v'), " }");
}

static bool rcExprScalarCopy(RcExprMap *map, const char *p, const char *type) {
    RcExprId *src = rcExprLookup(map, p, p + strlen(p));
    return src->type && !strcmp(src->type, type);
}

/* Classify complete emitter statements before replacing any operand. */
static RcExprKind rcExprClassify(RcExprMap *map, RcExprLine *line) {
    const char *p = line->stmt;
    const char *q = rcExprPlace(p);
    if (!strncmp(p, "return ", 7)) {
        line->rhs = p + 7;
        q = rcExprNumber(line->rhs, 'v');
        return q != line->rhs && !*q ? RC_EXPR_RETURN : RC_EXPR_STOP;
    }
    if (q != p && !strncmp(q, " = ", 3)) {
        line->rhs = q + 3;
        const char *value = rcExprNumber(line->rhs, 'v');
        if (value == line->rhs || *value) return RC_EXPR_STOP;
        if (*p == 'x' && rcExprNumber(p, 'x') == q) return RC_EXPR_ASSIGN;
        /* A dereference or a subscript may use an earlier pure operand.
         * No call is moved into a store with a computed destination. */
        /* Keep an aggregate destination itself, but visit its subscript
         * as well as the RHS. Both can consume the same forwarded slot. */
        const char *base = rcExprNumber(p, 'v');
        line->rhs = *base == '-' ? p : base;
        return RC_EXPR_SINK;
    }
    if (!strncmp(p, "if (v", 5)) {
        line->rhs = p + 4;
        q = rcExprNumber(line->rhs, 'v');
        if (q == line->rhs || strncmp(q, ") goto b", 8)) return RC_EXPR_STOP;
        q = rcExprNumber(q + 7, 'b');
        if (strncmp(q, "; else goto b", 13)) return RC_EXPR_STOP;
        return !*rcExprNumber(q + 12, 'b') ? RC_EXPR_IF : RC_EXPR_STOP;
    }
    if (rcExprCall(p)) {
        line->rhs = p;
        return RC_EXPR_SINK;
    }

    const char *base = !strncmp(p, "const ", 6) ? p + 6 : p;
    q = rcExprScalar(base);
    bool record = q == base;
    if (record) q = !strncmp(base, "Bytes ", 6) ? base + 5 : rcExprNumber(base, 't');
    if (q == base) return RC_EXPR_STOP;
    bool pointer = !strncmp(q, " *", 2);
    if (pointer) q += 2;
    if (*q != ' ' || (!pointer && base != p)) return RC_EXPR_STOP;
    const char *end = rcExprNumber(q + 1, 'v');
    if (end == q + 1 || strncmp(end, " = ", 3)) return RC_EXPR_STOP;
    line->id = rcExprLookup(map, q + 1, end);
    line->type = arenaStrndup(map->arena, p, (size_t)(q - p));
    line->id->type = line->type;
    p = line->rhs = end + 3;
    if (rcExprCall(p)) return RC_EXPR_CALL;
    if (record && !pointer) {
        if (*p == 'x' && !*rcExprNumber(p, 'x')) return RC_EXPR_RESULT;
        if (rcExprTag(p)) return RC_EXPR_RESULT;
        return RC_EXPR_STOP;
    }
    if (pointer && !strncmp(p, "&(", 2)) {
        q = rcExprPlace(p + 2);
        /* Never substitute an object whose own address is observed. */
        if (q == p + 2 || strcmp(q, ")")) return RC_EXPR_STOP;
        if (p[2] == 'v' && strncmp(rcExprNumber(p + 2, 'v'), "->", 2)) return RC_EXPR_STOP;
        return RC_EXPR_EXACT;
    }
    q = rcExprPlace(p);
    if (q != p && !*q) {
        if (*p == 'v' && rcExprNumber(p, 'v') == q && !rcExprScalarCopy(map, p, line->type))
            return RC_EXPR_CONVERT;
        return RC_EXPR_EXACT;
    }
    if (pointer) return RC_EXPR_STOP;
    if (rcExprUnary(p)) return RC_EXPR_EXACT;
    if (rcExprChecked(p)) return RC_EXPR_SINK;
    if (!strcmp(line->type, "bool")) {
        if (*p == '!' && p[1] == 'v' && !*rcExprNumber(p + 1, 'v')) return RC_EXPR_EXACT;
        const char *end = rcExprNumber(p, 'v');
        const char *ops[] = {" == ", " != ", " < ", " <= ", " > ", " >= "};
        for (size_t j = 0; end != p && j < sizeof ops / sizeof *ops; ++j) {
            if (strncmp(end, ops[j], strlen(ops[j]))) continue;
            const char *second = end + strlen(ops[j]);
            if (*second && !*rcExprNumber(second, 'v')) return RC_EXPR_TEST;
        }
    }
    if (rcExprArithmetic(p, line->type)) return RC_EXPR_EXACT;
    if (!strcmp(p, "true") || !strcmp(p, "false") || !strcmp(p, "INT64_MIN"))
        return RC_EXPR_CONVERT;
    q = p + (*p == '-');
    if (!rcExprDigit(*q)) return RC_EXPR_STOP;
    while (rcExprDigit(*q)) q++;
    return !strcmp(q, "LL") || !strcmp(q, "ULL") ? RC_EXPR_CONVERT : RC_EXPR_STOP;
}

/* Forward only pre-validated operands from the current run. */
static const char *rcExprSubstitute(RcExprMap *map, const char *rhs) {
    Buf out;
    bufInit(&out, map->arena);
    const char *from = rhs;
    for (const char *p = rhs; *p; ++p) {
        const char *end = rcExprNumber(p, 'v');
        if (end == p || (p != rhs && rcExprWord(p[-1])) || rcExprMember(rhs, p)) continue;
        RcExprId *id = rcExprLookup(map, p, end);
        if (!id->definition) continue;
        bufPutn(&out, from, (size_t)(p - from));
        const char *value = id->replacement;
        if (*value == '&' && !strncmp(end, "->", 2)) {
            bufPuts(&out, value+1);
            bufPutc(&out, '.');
            end += 2;
        } else bufPuts(&out, value);
        *id->definition = NULL;
        from = end;
        p = end - 1;
    }
    if (from == rhs) return rhs;
    bufPuts(&out, from);
    return bufCstr(&out);
}

static const char *rcFold(Arena *arena, const char *body) {
    const char *limit = body + strlen(body);
    for (const char *p = body, *q; p < limit; p = q) {
        q = rcToken(p, limit);
        if ((*p == '/' && (p[1] == '/' || p[1] == '*')) ||
            (*p == '#' && !strncmp(p, "#define", 7)) ||
            (q-p == 8 && !memcmp(p, "volatile", 8)) ||
            (q-p == 7 && !memcmp(p, "_Atomic", 7))) return body;
    }
    if (strstr(body, "\\\n")) return body;
    Arena temp;
    arenaInit(&temp, 4096);
    size_t n = 1;
    for (const char *p = body; *p; ++p) n += *p == '\n';
    const char **lines = arenaAlloc(&temp, n * sizeof *lines);
    RcExprMap map = {&temp, arenaAllocZero(&temp, n * sizeof *map.table), n};
    char *text = arenaStrndup(&temp, body, strlen(body));
    for (size_t j = 0; j < n; ++j) {
        lines[j] = text;
        char *end = strchr(text, '\n');
        if (end) *end = 0;
        rcExprCount(&map, text, j);
        if (end) text = end + 1;
    }
    RcExprLine *ops = arenaAllocZero(&temp, n * sizeof *ops);
    for (size_t j = 0; j < n; ++j) {
        const char *s = lines[j];
        size_t len = strlen(s);
        if (*s == 'f' && *rcExprNumber(s, 'f') == '(') {
            lines[j] = s = arenaPrintf(&temp, "    %s", s);
            len += 4;
        }
        if (len < 5 || strncmp(s, "    ", 4) || s[len - 1] != ';') {
            continue;
        }
        const char *end = s + len - 1, *tail = strrchr(s, ' ') + 1;
        RcExprId *silenced = NULL;
        const char *name = !strncmp(tail, "(void)&v", 8) ? tail+7 :
                           !strncmp(tail, "(void)", 6) ? tail+6 : NULL;
        if (name && (*name == 'v' || *name == 'x') &&
            rcExprNumber(name, *name) == end && (tail == s + 4 || tail[-2] == ';')) {
            silenced = rcExprLookup(&map, name, end);
            if (tail == s + 4) {
                if (silenced->refs > 1) lines[j] = NULL;
                continue;
            }
            end = tail - 2;
            if (silenced->refs > 1) lines[j] = arenaStrndup(&temp, s, (size_t)(end - s + 1));
        }
        RcExprLine *op = ops + j;
        op->stmt = arenaStrndup(&temp, s + 4, (size_t)(end - s - 4));
        op->suffix = end - s;
        op->silenced = silenced;
        op->kind = rcExprClassify(&map, op);
    }

    /* Work within runs that end at the first call, test or store. A
     * run's final statement can consume pure inputs before its effect.
     * Only trivial, stable slot names may be repeated within a run. */
    size_t stop = 0;
    for (size_t j = 0; j < n; ++j) {
        RcExprLine *op = ops + j;
        if (op->kind == RC_EXPR_STOP) { stop = j + 1; continue; }
        if (stop <= j) {
            stop = j;
            while (stop < n && ops[stop].kind >= RC_EXPR_EXACT) ++stop;
        }
        const char *rhs = rcExprSubstitute(&map, op->rhs);
        if (rhs != op->rhs)
            lines[j] = arenaPrintf(&temp, "    %.*s%s%s", (int)(op->rhs - op->stmt),
                                   op->stmt, rhs, lines[j] + op->suffix);
        RcExprId *id = op->id;
        if (!id || id != op->silenced || id->assigned || id->occurrences < 3 || strlen(rhs) > 155) continue;
        bool adjacent = id->last == j + 1 && id->occurrences == 3;
        RcExprKind next = adjacent ? ops[j + 1].kind : RC_EXPR_STOP;
        if (op->kind == RC_EXPR_CALL || op->kind == RC_EXPR_TEST || op->kind == RC_EXPR_RESULT) {
            /* A call can only replace a whole value at its original
             * sequence point. Never nest calls, even in a direct call. */
            if (next != RC_EXPR_RETURN && next != RC_EXPR_ASSIGN && next != RC_EXPR_IF) continue;
            if (next == RC_EXPR_IF && strcmp(op->type, "bool")) continue;
            if (op->kind == RC_EXPR_RESULT && *rhs == '{')
                rhs = arenaPrintf(&temp, "(%s)%s", op->type, rhs);
        } else {
            if (op->kind < RC_EXPR_EXACT || id->last > stop ||
                ops[id->last].kind == RC_EXPR_STOP) continue;
            bool slot = *rhs == 'x' && !*rcExprNumber(rhs, 'x');
            if (*op->rhs == '&' && op->kind == RC_EXPR_EXACT)
                rhs = arenaPrintf(&temp, "&%.*s", (int)strlen(rhs)-3, rhs+2);
            bool address = !strncmp(rhs, "&x", 2) && !*rcExprNumber(rhs+1, 'x');
            if (id->occurrences > 3 && !slot && !address) continue;
            if (op->kind == RC_EXPR_CONVERT) {
                const char *format = strchr(op->type, '*') ? "((%s)%s)" : "(%s)%s";
                rhs = arenaPrintf(&temp, format, op->type, rhs);
            }
        }
        id->definition = lines + j;
        id->replacement = rhs;
    }
    Buf result;
    bufInit(&result, arena);
    for (size_t j = 0; j < n; ++j) if (lines[j]) {
        bufPuts(&result, lines[j]);
        if (j + 1 < n) bufPutc(&result, '\n');
    }
    arenaReset(&temp);
    return bufCstr(&result);
}
