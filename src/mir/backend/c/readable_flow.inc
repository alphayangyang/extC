/* RC4. Read only mcBody's closed block grammar, before any symbol renaming.
 * Keep instruction ranges opaque, including all root, drain and trap code.
 * An unknown terminator, private bypass or resume dispatch opts out. */
typedef struct RcFlowBlock RcFlowBlock;
typedef struct {
    RcFlowBlock *first, *last;
    const char *transfer;
} RcFlowPath;

struct RcFlowBlock {
    const char *label, *code, *end, *condition, *close;
    size_t id, target[2], incoming, back, seen, conditionLen;
    RcFlowBlock *edge[2], *next;
    RcFlowPath arms[2];
    bool active, done, loop, placed, fragment;
};

typedef struct {
    Arena *arena;
    size_t count, epoch, placed;
    bool failed;
} RcFlowGraph;

static bool rcFlowId(const char **cursor, size_t *id) {
    const char *p = *cursor;
    if (*p < '0' || *p > '9') return false;
    *id = 0;
    do {
        unsigned digit = (unsigned)(*p++ - '0');
        if (*id > (SIZE_MAX - digit) / 10) return false;
        *id = *id * 10 + digit;
    } while (*p >= '0' && *p <= '9');
    *cursor = p;
    return true;
}

/* Only a complete, single-line terminator can supply edges. In particular
 * never guess whether an unknown final statement returns or falls through. */
static bool rcFlowRead(RcFlowBlock *b, const char *p) {
    b->label = p++;
    if (!rcFlowId(&p, &b->id) || strncmp(p, ": {\n", 4)) return false;
    p += 4;
    b->code = p;
    const char *jump = NULL;
    for (;;) {
        const char *e = strchr(p, '\n');
        if (!e || p[0] == '#' || (e != p && e[-1] == '\\')) return false;
        for (const char *q = p, *next; q < e; q = next) {
            next = rcToken(q, e);
            if (next-q == 4 && !memcmp(q, "goto", 4)) {
                jump = q;
                break;
            }
        }
        if (!strncmp(e + 1, "}\n", 2)) {
            b->close = e + 1;
            break;
        }
        if (jump) return false;
        p = e + 1;
    }
    b->end = p;
    if (!strncmp(p, "    goto b", 10)) {
        p += 10;
    } else if (!strncmp(p, "    if (", 8) && jump && jump >= p + 11 &&
               !strncmp(jump - 2, ") goto b", 8)) {
        b->condition = p + 8;
        b->conditionLen = (size_t)(jump - 2 - b->condition);
        p = jump + 6;
        if (!rcFlowId(&p, &b->target[0]) || strncmp(p, "; else goto b", 13)) return false;
        p += 13;
    } else {
        b->end = b->close;
        return !jump &&
               (!strncmp(p, "    return ", 11) || !strncmp(p, "    return;\n", 12) ||
                !strncmp(p, "    trap_end();\n", 16));
    }
    return rcFlowId(&p, &b->target[b->condition != NULL]) &&
           !strncmp(p, ";\n", 2) && p + 2 == b->close;
}

static RcFlowBlock *rcFlowFind(RcFlowBlock *blocks, size_t count, size_t id) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (blocks[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < count && blocks[lo].id == id ? blocks + lo : NULL;
}

/* Forward predecessor counts let an arm stop at a shared continuation.
 * A back edge is usable only if later consumed by its own enclosing loop. */
static void rcFlowVisit(RcFlowBlock *b) {
    if (b->active) {
        ++b->back;
        return;
    }
    if (b->done) return;
    b->active = true;
    for (int i = 0; i < 2 && b->edge[i]; ++i) rcFlowVisit(b->edge[i]);
    b->active = false;
    b->done = true;
    b->incoming -= b->back;
}

static bool rcFlowReaches(RcFlowBlock *b, RcFlowBlock *head, size_t epoch) {
    if (!b || b->placed || b->seen == epoch) return false;
    if (b == head) return true;
    b->seen = epoch;
    return rcFlowReaches(b->edge[0], head, epoch) || rcFlowReaches(b->edge[1], head, epoch);
}

static void rcFlowAppend(RcFlowPath *path, RcFlowBlock *b) {
    if (path->last) path->last->next = b;
    else path->first = b;
    path->last = b;
}

/* A path owns each completed node once and returns its sole unconsumed
 * successor. Two arms may coalesce equal destinations, never unequal ones.
 * Leave irreducible regions and multiple live loop exits to the flat writer. */
static RcFlowBlock *rcFlowBuild(RcFlowGraph *g, RcFlowPath *path, RcFlowBlock *b,
                                RcFlowBlock *head, RcFlowBlock *exit, unsigned depth) {
    if (depth > 48) g->failed = true;
    while (b && !g->failed) {
        if (b == exit) {
            path->transfer = "break;";
            if (!exit->incoming) g->failed = true;
            else --exit->incoming;
            return NULL;
        }
        if (b == head && b->placed) {
            path->transfer = "continue;";
            if (!head->back) g->failed = true;
            else --head->back;
            return NULL;
        }
        if (b->placed || !b->incoming) {
            g->failed = true;
            return NULL;
        }
        if (b->incoming > 1) return b;
        if (b->back && b != head) {
            RcFlowBlock *test = b, *after = NULL;
            for (size_t k = 0; k < g->count && test->edge[0] && !test->condition; ++k)
                test = test->edge[0];
            if (test->condition) {
                bool yes = rcFlowReaches(test->edge[0], b, ++g->epoch);
                bool no = rcFlowReaches(test->edge[1], b, ++g->epoch);
                /* The arm unable to reach the header is a candidate
                 * exit. Every back edge and join must still check out. */
                if (yes != no) after = test->edge[yes ? 1 : 0];
            }
            RcFlowBlock *loop = arenaAllocZero(g->arena, sizeof *loop);
            loop->loop = true;
            rcFlowAppend(path, loop);
            if (rcFlowBuild(g, &loop->arms[0], b, b, after, depth + 1) || b->back)
                g->failed = true;
            if (after) ++after->incoming;
            b = after;
            continue;
        }
        b->placed = true;
        ++g->placed;
        if (b->end != b->code || b->condition) rcFlowAppend(path, b);
        if (!b->condition) {
            b = b->edge[0];
            continue;
        }
        RcFlowBlock *yes = rcFlowBuild(g, b->arms, b->edge[0], head, exit, depth + 1);
        RcFlowBlock *no = rcFlowBuild(g, b->arms + 1, b->edge[1], head, exit, depth + 1);
        if (yes && no) {
            if (yes != no) g->failed = true;
            else --yes->incoming;
        }
        b = yes ? yes : no;
    }
    return NULL;
}

static void rcFlowIndent(Buf *out, unsigned depth) {
    for (unsigned i = 0; i < depth; ++i) bufPuts(out, "    ");
}

static void rcFlowLine(Buf *out, unsigned depth, const char *s) {
    rcFlowIndent(out, depth);
    bufPuts(out, s);
    bufPutc(out, '\n');
}

static void rcFlowCode(Buf *out, RcFlowBlock *b, unsigned depth) {
    for (const char *p = b->code; p < b->end;) {
        const char *next = strchr(p, '\n') + 1;
        rcFlowIndent(out, depth - 1);
        bufPutn(out, p, next - p);
        p = next;
    }
}

static bool rcFlowEmpty(RcFlowPath *path) {
    return !path->first && !path->transfer;
}

/* Only simple stores, direct calls and private, unaddressed scalar SSA
 * names may share the enclosing C scope. Keep separate lifetimes for
 * aggregate temporaries, compound literals and frame storage. */
static bool rcFlowOpen(RcFlowBlock *b, unsigned depth) {
    const char *limit = b->condition ? b->close : b->end;
    for (const char *p = b->code; p < limit;) {
        const char *end = strchr(p, '\n');
        if (strncmp(p, "    ", 4) || end == p || end[-1] != ';' ||
            memchr(p, '{', end-p) || memchr(p, '"', end-p)) return false;
        for (const char *q = p; q < end; ++q)
            if (*q == '&' && (q[1] == 'v' || (q[1] == '(' && q[2] == 'v'))) return false;
        if (p == b->end) break;
        if (memchr(p, ';', end-p) != end-1) return false;
        const char *s = p + 4;
        const char *type = rcExprScalar(s);
        if (type != s) {
            /* A jump to a later shared label must not bypass an initializer. */
            if (depth == 1 && b->fragment) return false;
            if (*type != ' ' || *++type != 'v' ||
                strncmp(rcExprNumber(type, 'v'), " = ", 3)) return false;
        } else if (strncmp(s, "return ", 7) && strncmp(s, "return;", 7) &&
                   !(*s == 'f' && *rcExprNumber(s, 'f') == '(') &&
                   !(*s == 'x' && rcExprDigit(s[1])) && !(*s == 'g' && rcExprDigit(s[1])) &&
                   !(*s == 'v' && rcExprDigit(s[1])) && strncmp(s, "(*", 2) &&
                   strncmp(s, "++x", 3) && strncmp(s, "--x", 3)) return false;
        p = end+1;
    }
    return true;
}

static bool rcFlowReturns(const RcFlowPath *path) {
    const RcFlowBlock *b = path->last;
    return b && !b->loop && !b->condition && b->end == b->close &&
           !path->transfer && b->code < b->end;
}

static void rcFlowTest(Buf *out, const char *cond, size_t n, bool flip) {
    const char *inverted = flip ? rcInvertTest(out->arena, cond, n) : NULL;
    if (inverted) bufPrintf(out, "if (%s)", inverted);
    else if (flip && (rcExprPlace(cond) == cond+n ||
             (n > 13 && !strncmp(cond, "extc_rc_test_", 13) && strspn(cond+13, "0123456789") == n-13)))
        bufPrintf(out, "if (!%.*s)", (int)n, cond);
    else {
        bufPuts(out, flip ? "if (!(" : "if (");
        bufPutn(out, cond, n);
        bufPuts(out, flip ? "))" : ")");
    }
}

static void rcFlowWrite(Buf *out, RcFlowPath *path, unsigned depth, bool enclosed, bool loopTail) {
    for (RcFlowBlock *b = path->first; b; b = b->next) {
        if (b->loop) {
            rcFlowLine(out, depth, "for (;;) {");
            rcFlowWrite(out, b->arms, depth + 1, true, true);
            rcFlowLine(out, depth, "}");
            continue;
        }
        if (!b->condition) {
            /* Reuse the enclosing braces only for an isolated statement
             * block. Consecutive blocks retain disjoint object lifetimes. */
            bool wrap = !enclosed || b != path->first || b->next;
            if (b->end == b->close && !strncmp(b->code, "    return", 10) &&
                strchr(b->code, '\n') + 1 == b->end)
                wrap = false;
            if (wrap && rcFlowOpen(b, depth)) wrap = false;
            if (wrap) rcFlowLine(out, depth, "{");
            rcFlowCode(out, b, depth + wrap);
            if (wrap) rcFlowLine(out, depth, "}");
            continue;
        }
        const char *cond = b->condition;
        size_t n = b->conditionLen;
        if (b->code != b->end && rcFlowOpen(b, depth)) {
            rcFlowCode(out, b, depth);
        } else if (b->code != b->end || memchr(cond, '{', n)) {
            /* Only the truth value may cross the end of this C scope. */
            const char *name = arenaPrintf(out->arena, "extc_rc_test_%zu", b->id);
            rcFlowIndent(out, depth);
            bufPrintf(out, "bool %s;\n", name);
            rcFlowLine(out, depth, "{");
            rcFlowCode(out, b, depth + 1);
            rcFlowIndent(out, depth + 1);
            bufPrintf(out, "%s = (", name);
            bufPutn(out, cond, n);
            bufPuts(out, ");\n");
            rcFlowLine(out, depth, "}");
            cond = name;
            n = strlen(name);
        }
        bool flip = rcFlowEmpty(b->arms) && !rcFlowEmpty(b->arms + 1);
        /* Put a bare loop exit first, leaving the body one level shallower. */
        bool guard = (!b->arms[0].first && b->arms[0].transfer) ||
                     (!b->arms[1].first && b->arms[1].transfer);
        if (guard) flip = !b->arms[1].first && b->arms[1].transfer;
        rcFlowIndent(out, depth);
        rcFlowTest(out, cond, n, flip);
        bufPutc(out, ' ');
        bool atEnd = loopTail && !b->next && !path->transfer;
        if (guard) {
            bufPrintf(out, "%s\n", b->arms[flip].transfer);
            rcFlowWrite(out, b->arms + !flip, depth, false, atEnd);
            continue;
        }
        bufPuts(out, "{\n");
        rcFlowWrite(out, b->arms + flip, depth + 1, true, atEnd);
        if (rcFlowReturns(b->arms + flip) && !rcFlowEmpty(b->arms + !flip)) {
            rcFlowLine(out, depth, "}");
            rcFlowWrite(out, b->arms + !flip, depth, false, atEnd);
            continue;
        }
        if (!rcFlowEmpty(b->arms + !flip)) {
            rcFlowLine(out, depth, "} else {");
            rcFlowWrite(out, b->arms + !flip, depth + 1, true, atEnd);
        }
        rcFlowLine(out, depth, "}");
    }
    if (path->transfer && !(loopTail && !strcmp(path->transfer, "continue;")))
        rcFlowLine(out, depth, path->transfer);
}

/* A function can have irreducible loops or several distinct loop exits
 * while still containing ordinary if/return regions. Cut at joins, then
 * inline ONLY nodes with one predecessor. Each path consumes a disjoint
 * tree and reports its single live successor, or NULL for a terminal. */
static const char *rcFlowJump(RcFlowGraph *g, RcFlowBlock *target) {
    ++target->seen;
    return arenaPrintf(g->arena, "goto b%zu;", target->id);
}

static RcFlowBlock *rcFlowFragment(RcFlowGraph *g, RcFlowPath *path, RcFlowBlock *b, unsigned depth) {
    if (depth > 12) g->failed = true;
    while (b && !g->failed) {
        if (depth && b->incoming > 1) return b;
        if (b->placed) { g->failed = true; return NULL; }
        b->placed = true;
        ++g->placed;
        if (b->end != b->code || b->condition) rcFlowAppend(path, b);
        if (!b->condition) {
            b = b->edge[0];
            if (b && b->incoming > 1) return b;
            continue;
        }
        RcFlowBlock *yes = rcFlowFragment(g, b->arms, b->edge[0], depth+1);
        RcFlowBlock *no = rcFlowFragment(g, b->arms+1, b->edge[1], depth+1);
        if (!yes || yes == no) return no;
        if (!no) return yes;
        /* Keep the earlier join as the continuation. All explicit jumps
         * target top-level labels, never the inside of an arm or scope. */
        if (yes->id < no->id) {
            b->arms[1].transfer = rcFlowJump(g, no);
            return yes;
        }
        b->arms[0].transfer = rcFlowJump(g, yes);
        return no;
    }
    return NULL;
}

static bool rcFlowRegions(Buf *out, RcFlowBlock *blocks, size_t count, RcFlowBlock *root) {
    RcFlowGraph g = {.arena = out->arena, .count = count};
    RcFlowPath *paths = arenaAllocZero(g.arena, count * sizeof *paths);
    RcFlowBlock **order = arenaAlloc(g.arena, count * sizeof *order);
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        RcFlowBlock *b = blocks+i;
        b->fragment = true;
        b->placed = false;
        b->seen = b->incoming = 0;
        b->next = NULL;
        memset(b->arms, 0, sizeof b->arms);
    }
    ++root->incoming;
    for (size_t i = 0; i < count; ++i)
        for (int j = 0; j < 2 && blocks[i].edge[j]; ++j)
            ++blocks[i].edge[j]->incoming;
    order[n++] = root;
    for (size_t i = 0; i < count; ++i)
        if (blocks+i != root && blocks[i].incoming > 1) order[n++] = blocks+i;
    for (size_t i = 0; i < n && !g.failed; ++i) {
        RcFlowBlock *next = rcFlowFragment(&g, paths+i, order[i], 0);
        if (next && (i+1 == n || order[i+1] != next)) paths[i].transfer = rcFlowJump(&g, next);
    }
    if (g.failed || g.placed != count) return false;
    for (size_t i = 0; i < n; ++i) {
        if (order[i]->seen) bufPrintf(out, "b%zu: ;\n", order[i]->id);
        rcFlowWrite(out, paths+i, 1, false, false);
    }
    return true;
}

static const char *rcFlow(Arena *arena, const char *body) {
    const char *entry = strstr(body, "\n    goto b");
    if (!entry || strstr(body, "goto") != entry + 5 || strstr(body, "extc_rc_test_")) return body;
    const char *p = entry + 11;
    size_t start;
    if (!rcFlowId(&p, &start) || strncmp(p, ";\n", 2)) return body;
    p += 2;
    const char *first = p;
    Vec parsed;
    vecInit(&parsed, arena, sizeof(RcFlowBlock));
    while (*p == 'b') {
        RcFlowBlock b = {0};
        if (!rcFlowRead(&b, p)) return body;
        if (parsed.len && ((RcFlowBlock *)vecAt(&parsed, parsed.len - 1))->id >= b.id) return body;
        *(RcFlowBlock *)vecPush(&parsed) = b;
        p = b.close + 2;
    }
    if (!parsed.len || (strcmp(p, "}\n") && strcmp(p, "}"))) return body;
    size_t count = parsed.len;
    RcFlowBlock *blocks = (RcFlowBlock *)parsed.data;
    RcFlowBlock *root = rcFlowFind(blocks, count, start);
    if (!root) return body;
    ++root->incoming;
    for (size_t i = 0; i < count; ++i) {
        RcFlowBlock *b = blocks + i;
        if (b->end == b->close) continue;
        for (int j = 0; j <= (b->condition != NULL); ++j) {
            b->edge[j] = rcFlowFind(blocks, count, b->target[j]);
            if (!b->edge[j]) return body;
            ++b->edge[j]->incoming;
        }
    }
    Buf out;
    bufInit(&out, arena);
    bufPutn(&out, body, entry + 1 - body);
    /* Bound DFS stack usage and tree depth independently. */
    if (count <= 1024) {
        RcFlowGraph g = {.arena = arena, .count = count};
        RcFlowPath path = {0};
        rcFlowVisit(root);
        if (!rcFlowBuild(&g, &path, root, NULL, NULL, 0) && !g.failed && g.placed == count) {
            rcFlowWrite(&out, &path, 1, false, false);
            bufPuts(&out, p);
            return bufCstr(&out);
        }
    }
    if (rcFlowRegions(&out, blocks, count, root)) {
        bufPuts(&out, p);
        return bufCstr(&out);
    }
    /* Without a complete reduction, retain original order and all scopes.
     * Fall through one edge to the next block when possible. If both
     * edges agree, keep the test itself, including any call it performs. */
    for (size_t i = 0; i < count; ++i) blocks[i].incoming = 0;
    if (root != blocks) {
        ++root->incoming;
        bufPutn(&out, entry + 1, first - entry - 1);
    }
    for (size_t i = 0; i < count; ++i) {
        RcFlowBlock *b = blocks + i;
        if (b->edge[0] && b->edge[0] != b+1) ++b->edge[0]->incoming;
        if (b->edge[1] && (b->edge[1] != b+1 || b->edge[0] == b+1)) ++b->edge[1]->incoming;
    }
    for (size_t i = 0; i < count; ++i) {
        RcFlowBlock *b = blocks + i;
        bool drop = !b->condition && b->edge[0] == b + 1;
        if (b->incoming) bufPrintf(&out, "b%zu:\n", b->id);
        else if (drop && b->code == b->end) continue;
        bool wrap = b->incoming || !rcFlowOpen(b, 1);
        if (wrap) rcFlowLine(&out, 1, "{");
        unsigned depth = 1 + wrap;
        rcFlowCode(&out, b, depth);
        if (b->condition && (b->edge[0] == b+1 || b->edge[1] == b+1)) {
            bool flip = b->edge[0] == b+1;
            rcFlowIndent(&out, depth);
            rcFlowTest(&out, b->condition, b->conditionLen, flip);
            bufPrintf(&out, " goto b%zu;\n", b->target[flip]);
        } else if (!drop && b->end != b->close) {
            rcFlowIndent(&out, depth-1);
            bufPutn(&out, b->end, b->close-b->end);
        }
        if (wrap) rcFlowLine(&out, 1, "}");
    }
    bufPuts(&out, p);
    return bufCstr(&out);
}
