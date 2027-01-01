/* Soft line width for generated functions only, after names have their final
 * lengths. Work at token boundaries. Never reflow a directive, a native
 * section or a continuation. Indivisible tokens can exceed the margin. */
static void rcSpaces(Buf *out, size_t n) {
    while (n--) bufPutc(out, ' ');
}

static void rcWrap(Buf *out, const char *p, const char *end, size_t indent) {
    const size_t continuation = indent + 4;
    while (p < end) {
        const char *cut = end;
        if (indent + (size_t)(end-p) > 100) {
            /* Prefer separating arguments over breaking a subexpression.
             * Use the first available break if one argument is very long. */
            int best = 0;
            for (const char *q = p; q < end; q = rcToken(q, end)) {
                bool over = indent + (size_t)(q-p) > 100;
                if (over && best) break;
                if (*q != ' ' || q == p) continue;
                int rank = q[-1] == ',' ? 3 :
                           q[-1] == '=' ? 2 :
                           strchr("+-*/%&|^<>", q[-1]) ? 1 : 0;
                if (rank && rank >= best) {
                    best = rank;
                    cut = q;
                }
            }
        }
        rcSpaces(out, indent);
        bufPutn(out, p, cut-p);
        if (cut == end) break;
        bufPutc(out, '\n');
        p = cut+1;
        indent = continuation;
    }
}

/* Match the pointer declarators used in signatures and local declarations.
 * The stars in arithmetic expressions have ordinary operand names on the left. */
static bool rcPointerBase(const char *p, const char *q) {
    return rcExprScalar(p) == q || !strncmp(p, "Type_", 5) || !strncmp(p, "Array_", 6) ||
           ((q-p == 5) && (!memcmp(p, "Bytes", 5) || !memcmp(p, "float", 5))) ||
           (q-p == 6 && !memcmp(p, "double", 6));
}

/* A generated trap is a complete sequence of calls in one C block.
 * Expand just those blocks. Quoted semicolons, commas and braces are data. */
static void rcFormatLine(Buf *out, const char *line, const char *end) {
    const char *p = line;
    while (p < end && *p == ' ') ++p;
    if (p == end || *p == '#') {
        bufPutn(out, line, end-line);
        return;
    }
    size_t indent = p-line;
    bool inTrap = false;
    const char *start = p;
    for (; p < end; p = rcToken(p, end)) {
        if (*p == '{' && end-p >= 13 && !memcmp(p, "{ trap_begin(", 13)) {
            rcWrap(out, start, p+1, indent);
            bufPutc(out, '\n');
            indent += 4;
            inTrap = true;
            start = p+2;
        } else if (*p == ';' && p+1 < end && p[1] == ' ' &&
                   (inTrap || !strncmp(p+2, "j_stack = ", 10))) {
            rcWrap(out, start, p+1, indent);
            bufPutc(out, '\n');
            start = p+2;
            if (inTrap && start < end && *start == '}') {
                indent -= 4;
                inTrap = false;
            }
        } else if (p > start && *p == ' ' && p[-1] == ')' &&
                   !strncmp(p+1, "trap_text(", 10) && !strncmp(start, "if (", 4)) {
            rcWrap(out, start, p, indent);
            bufPutc(out, '\n');
            indent += 4;
            start = p+1;
        }
    }
    rcWrap(out, start, end, indent);
}

static void rcFormat(Buf *out, Arena *scratch, RcNames *names, const char *body, size_t n) {
    Buf text;
    bufInit(&text, scratch);
    rcWrite(&text, names, body, n, false);
    const char *p = bufCstr(&text), *end = p + text.len;
    if (strstr(p, "\\\n") || strstr(p, "/*") || strstr(p, "__LINE__")) {
        bufPutn(out, p, text.len);
        return;
    }
    /* Insert spaces in dense frame initializers, and attach the pointer
     * star to the parameter. Don't enter string tokens or macro bodies. */
    Buf spaced;
    bufInit(&spaced, scratch);
    const char *from = p;
    for (const char *q; p < end; p = q) {
        if (*p == '#') {
            q = strchr(p, '\n');
            if (!q) break;
            continue;
        }
        q = rcToken(p, end);
        if (*p == ',' && q < end && *q != ' ' && *q != '\n' && *q != '}') {
            bufPutn(&spaced, from, q-from);
            bufPutc(&spaced, ' ');
            from = q;
        } else if (end-q > 3 && !memcmp(q, " * ", 3) && rcAlpha(q[3]) && rcPointerBase(p, q)) {
            bufPutn(&spaced, from, q+2-from);
            from = q += 3;
        }
    }
    bufPutn(&spaced, from, end-from);
    p = bufCstr(&spaced);
    end = p + spaced.len;
    static const char probe[] =
        "#ifdef EXTC_MIR_FRAME\n    if (task_stack_full(EXTC_MIR_FRAME())\n"
        "#else\n    unsigned char probe = 0; if (task_stack_full(&probe)\n#endif\n) ";
    while (p < end) {
        /* End each preprocessor branch with a complete condition. */
        if (*p == '#' && !strncmp(p, probe, sizeof probe-1) &&
            !strncmp(p+sizeof probe-1, "trap_text(", 10)) {
            bufPuts(out, "#ifdef EXTC_MIR_FRAME\n    if (task_stack_full(EXTC_MIR_FRAME()))\n"
                         "#else\n    unsigned char probe = 0;\n    if (task_stack_full(&probe))\n"
                         "#endif\n        ");
            p += sizeof probe-1;
        }
        const char *stop = strchr(p, '\n');
        rcFormatLine(out, p, stop ? stop : end);
        if (!stop) break;
        bufPutc(out, '\n');
        p = stop+1;
    }
}
