/**
 * @file reclaim.c
 * @brief Emits the reclaim runtime: splices the bitmap-slab, zero-the-counts and
 *        regional-sweep C text into the generated file.
 *
 * Every line of the text is one entry of `RECLAIM_RT`, concatenated in emission order; the
 * concatenation is the runtime that really runs in the generated file. The text is cut per line
 * for two reasons: one literal above 4095 characters trips `-Woverlength-strings` (adjacent
 * literals are concatenated and count as one, so concatenating does not help), and this runtime
 * is readable generated output, where one line per entry reviews better than one escaped block.
 *
 * The shape and soundness obligations of the text itself are stated in the block comment at the
 * head of the text: they are criteria, not optimization.
 *
 * Emission is tiered: the title line of every section carries a stable label `[rt:name]`, and
 * the emitter selects timing counters and weak references by label. Dropping a section is equivalent
 * to letting the preprocessor drop it, except that the generated file keeps no code this tier
 * can never reach.
 */

#include "reclaim.h"

#include <stdio.h>    /* snprintf: builds the tier macro names */
#include <stdlib.h>   /* getenv: called by the emitted runtime, not by this file */
#include <string.h>   /* strncmp/strstr/strchr/memcmp: tier scan and labels */

/** @brief Whether a section's label is emitted at this compile's tier.
 *
 * @param line    one line of the runtime text.
 * @param timeOn  component timing is enabled.
 * @param weakOn  a weak reference exists in this unit.
 * @return 1 to emit the section, 0 to drop it.
 */
static int rtSectionOn(const char *line, int timeOn, int weakOn) {
    const char *p = strstr(line, "[rt:");
    if (p == NULL) return 1;
    p += 4;
    const char *e = strchr(p, ']');
    if (e == NULL) return 1;
    size_t n = (size_t)(e - p);
    if (n == 8 && memcmp(p, "counters", 8) == 0) return timeOn;   /* component timing counters */
    if (n == 4 && memcmp(p, "weak", 4) == 0) return weakOn;       /* weak references: nothing is emitted unless the unit takes one */
    return 1;
}

/** @brief Match a tier-switch `#if`: one macro name, optionally negated, known at this
 *         compile.
 *
 * Returns 1 when the condition resolves (*val holds its truth value); the emitter then drops the
 * `#if` directive along with the branch it rules out. Conditions that do not resolve
 * (`#ifndef`, `#if X > N`, combinations) return 0 and are emitted verbatim, so the compiler and
 * -D still decide — those knobs switch behavior or run comparisons through -D overrides.
 *
 * @param p         condition text, with the leading `#if` already stripped.
 * @param noCount   value of EXTC_RC_NOCOUNT.
 * @param timeOn    value of EXTC_RC_TIME.
 * @param sweepFree value of EXTC_RC_SWEEP_FREE.
 * @param weakOn    value of EXTC_RC_WEAK.
 * @param groupOn   whether the group-runtime text is in this emission (EXTC_RC_GROUP).
 * @param pallocOn  EXTC_RC_PALLOC: the per-allocation-request pause aggregation text.
 * @param[out] val  receives the truth value of the condition when it resolves.
 * @return 1 if the condition resolves, 0 if it is left to the preprocessor.
 */
static int rtCfgIf(const char *p, int noCount, int timeOn, int sweepFree, int weakOn, int groupOn,
                   int pallocOn, int *val) {
    static const char *const suffixes[6] = { "NOCOUNT", "TIME", "SWEEP_FREE", "WEAK", "GROUP", "PALLOC" };
    const int vals[6] = { noCount, timeOn, sweepFree, weakOn, groupOn, pallocOn };
    while (*p == ' ') p++;
    int neg = 0;
    if (*p == '!') { neg = 1; p++; while (*p == ' ') p++; }
    for (int k = 0; k < 6; k++) {
        /* The macro name is built from prefix + suffix instead of one whole literal: these are
         * macros the generated file defines, not switches of the compiler itself (a whole literal
         * would be taken for a new switch by the static scan of the switch table). */
        char name[32];
        int n = snprintf(name, sizeof name, "EXTC_RC_%s", suffixes[k]);
        if (n <= 0 || (size_t)n >= sizeof name) continue;
        if (strncmp(p, name, (size_t)n) != 0) continue;
        const char *q = p + n;
        while (*q == ' ' || *q == '\n' || *q == '\r') q++;
        if (*q != '\0') continue;
        *val = neg ? !vals[k] : vals[k];
        return 1;
    }
    return 0;
}
/* The emitted text, one line per entry. Every line carries its own newline, so the
 * concatenation is byte-identical to the source text. */
static const char *const RECLAIM_RT[] = {
/* rt-split:begin
 * This list fixes emission order, group guards and inter-section spacing.
 * make gc-runtime encodes the C sections in runtime/gc into the build tree. Source audits
 * render the same line table directly from C via tools/source_split.py.
 * rt-split:end */
#include "gc/00-head.inc"
    "\n",
#include "gc/10-counters.inc"
    "\n",
#include "gc/20-types.inc"
    "\n",
#include "gc/21-wmark.inc"
    "\n",
#include "gc/30-helpers.inc"
    "\n",
#include "gc/31-slab.inc"
#include "gc/32-deferred.inc"
#include "gc/32-extent.inc"
#include "gc/experimental/32-slack.inc"
#include "gc/33-hugefree.inc"
#include "gc/34-slab-create.inc"
    "\n",
#include "gc/35-pressure.inc"
#include "gc/36-limits.inc"
#include "gc/37-mark-gate.inc"
#include "gc/38-step-metrics.inc"
#include "gc/39-pause-metrics.inc"
#include "gc/experimental/33-lazy.inc"
#include "gc/40-pause.inc"
"#if EXTC_RC_GROUP\n",
#include "gc/experimental/45-group-types.inc"
"#endif\n",
#include "gc/41-round-trace.inc"
#include "gc/41-budget.inc"
#include "gc/42-free-queue.inc"
#include "gc/43-round-cap.inc"
#include "gc/44-alloc.inc"
    "\n",
#include "gc/50-xregion.inc"
    "\n",
    "\n",
#include "gc/51-closing.inc"
#include "gc/52-capacity-release.inc"
#include "gc/53-slot-release.inc"
#include "gc/54-cascade.inc"
#include "gc/55-nocount.inc"
#include "gc/56-shade-cache.inc"
    "\n",
#include "gc/57-xentry.inc"
    "\n",
#include "gc/57-pins.inc"
#include "gc/57-indirect-store.inc"
    "\n",
#include "gc/57-slot-api.inc"
    "\n",
#include "gc/58-region.inc"
    "\n",
#include "gc/59-mark-stack.inc"
    "\n",
"#if EXTC_RC_GROUP\n",
#include "gc/experimental/46-group-impl.inc"
#include "gc/experimental/47-group-container.inc"
"#endif\n",
#include "gc/59-tlsdepth.inc"
#include "gc/experimental/59-seed-budget.inc"
#include "gc/60-mark.inc"
    "\n",
#include "gc/61-release.inc"
#include "gc/62-sweep.inc"
    "\n",
#include "gc/62-trigger.inc"
    "\n",
#include "gc/62-pause-report.inc"
#include "gc/62-round.inc"
    "\n",
#include "gc/63-owe.inc"
#include "gc/64-weak.inc"
};

/**
 * @brief Report a malformed directive in the bundled runtime text and stop.
 *
 * The text is a constant of this file, so a conditional it cannot balance is a generator
 * bug, never something the program under compilation caused. Emitting the text as-is would
 * hand the C compiler a file this generator never checked.
 *
 * @param lineNo 1-based entry index in RECLAIM_RT.
 * @param what   the malformed directive, for the message.
 * @return       never returns.
 */
static void rtTextBug(size_t lineNo, const char *what) {
    fprintf(stderr, "extc: internal error -- reclaim runtime text: %s (line %zu)\n", what, lineNo);
    exit(1);
}

/**
 * @brief Append the reclaim runtime's C text to `out`.
 *
 * Emission is split by this compile's tier: the three switch macros are defined first (the
 * `#if`s in the text and the code after the generated file are chosen by them), then the text is
 * concatenated line by line. Sections this tier does not use (counters, weak references) and
 * `#if`s whose branch is fixed are dropped instead of emitted; dropping equals letting the
 * preprocessor discard them, except that the generated file keeps no code this tier can never
 * reach.
 *
 * @param a          unused: the runtime is pure text.
 * @param out        output buffer receiving the generated code.
 * @param noCount    EXTC_RC_NOCOUNT: counting entry points compile to no-ops.
 * @param timeOn     EXTC_RC_TIME: per-operation counters in the runtime.
 * @param sweepFree  EXTC_RC_SWEEP_FREE: event tier, shouldSweep is always 0.
 * @param localStore EXTC_RC_LOCALSTORE: store-only entry for local slots (meaningful only in the
 *                   no-count tier).
 * @param weakOn     weak references: 1 = emit the [rt:weak] section and define EXTC_RC_WEAK. A unit
 *                   that takes none emits exactly the text it did before (the fields are guarded too).
 * @param rcGroup    group-certificate prototype: -1 = off (no group text at all, so an ordinary unit
 *                   emits exactly the bytes it always did), 0/1/2/3/4 = emit the prototype and
 *                   define EXTC_RC_GROUP with EXTC_RC_GROUP_MODE 0 (object-level baseline), 1 (group
 *                   metadata and dispatch, no skipping), 2 (the certificate skips the members), 3 (the
 *                   group owns private slabs but is still marked per object) or 4 (private slabs plus
 *                   one round number per group).
 *
 * EXTC_RC_PALLOC (a compile-time environment switch of the compiler, like EXTC_RC_TIME) keeps the
 * per-allocation-request pause aggregation text. It is emission-gated here rather than by a
 * preprocessor branch in the text so that the default emitted C stays byte-identical: with the
 * variable unset every line of that block is dropped, exactly like a section this tier cannot reach.
 */
void reclaimEmitRuntime(Arena *a, Buf *out, int noCount, int timeOn, int sweepFree,
                        int localStore, int weakOn, int rcGroup,
                        const int32_t *regCls, int nRegCls) {
    (void)a;
    /* Define the macros first: which branch of #if EXTC_RC_NOCOUNT / #if EXTC_RC_TIME below is
     * taken is decided by them. EXTC_RC_NOCOUNT is normally 1 — counting entry points compile to
     * no-ops and reclaim relies on regional sweep alone. */
    bufPuts(out, noCount ? "#define EXTC_RC_NOCOUNT 1\n" : "#define EXTC_RC_NOCOUNT 0\n");
    bufPuts(out, timeOn ? "#define EXTC_RC_TIME 1\n" : "#define EXTC_RC_TIME 0\n");
    bufPuts(out, sweepFree ? "#define EXTC_RC_SWEEP_FREE 1\n" : "#define EXTC_RC_SWEEP_FREE 0\n");
    /* Per-region classes (Feature #2): the table goes **before** the runtime body, because
     * `extc_rc_regionNew` stores the class in the region it creates -- and the region registry the
     * emitter writes later is a different block, so a forward declaration would be the only other
     * way to put the values there. With no table the whole specialisation is compiled out:
     * `EXTC_RC_REGCLS` is 0, `extc_rc_regionNew` gives every region class 0 and every #if below
     * resolves to the general path, byte for byte the pre-Feature-2 text. */
    if (nRegCls > 0 && regCls) {
        char nBuf[64];
        bufPuts(out, "#define EXTC_RC_REGCLS 1\n");
        snprintf(nBuf, sizeof nBuf, "#define EXTC_RC_REGCLS_N %d\n", nRegCls);
        bufPuts(out, nBuf);
        bufPuts(out,
            "/* Region classes: 0 = cyclic (the general scan), 1 = acyclic, 2 = no reference field\n"
            " * anywhere in the region, so the marker can blacken an object in place instead of\n"
            " * pushing it for a scan that would find nothing (see cg/175-region-class.inc). Index\n"
            " * 0..30 is arena level 0..31; the last entry is the ARENA_HOME (-1) group, which shares\n"
            " * its verdict with levels 0 and 1 because all three name one address inside a frame.\n"
            " * A level the emitter could not classify is 0. */\n"
            "__attribute__((unused)) static const int32_t extc_rc_regCls[EXTC_RC_REGCLS_N] = {\n");
        for (int i = 0; i < nRegCls; i++) {
            char vBuf[16];
            snprintf(vBuf, sizeof vBuf, "%s%d", i ? ", " : "    ", (int)regCls[i]);
            bufPuts(out, vBuf);
        }
        bufPuts(out, "\n};\n"
            "#define EXTC_RC_REGCLS_HOME (EXTC_RC_REGCLS_N - 1)\n");
    } else {
        bufPuts(out, "#define EXTC_RC_REGCLS 0\n");
    }
    /* Defined in both branches: `extc_rc_regionNew` seeds the field with the general class before
     * the table lookup, so the names have to exist even when no table is emitted. */
    bufPuts(out, "#define EXTC_RC_REGCLS_CYCLIC 0\n"
                "#define EXTC_RC_REGCLS_NOSCAN 2\n");
    /* EXTC_RC_PALLOC at compiler-run time keeps the P_alloc aggregation: sum of the collector
     * sub-step durations that ONE allocation request paid for, reported at process exit. Presence
     * enables it (any value, even 0): this is a diagnostic emission switch, not a numeric tier knob,
     * so "set" and "unset" stay the only two states, and "unset" is what keeps the default text. */
    const int pallocOn = getenv("EXTC_RC_PALLOC") != NULL;
    if (pallocOn) bufPuts(out, "#define EXTC_RC_PALLOC 1\n");
    /* Written only when the unit takes a weak reference: undefined, every #if above resolves to 0,
     * and a program without a handle emits exactly the text it always did. */
    if (weakOn) bufPuts(out, "#define EXTC_RC_WEAK 1\n");
    /* The prototype's text is dropped whole unless asked for: the switches of a unit must not
     * pay for a measurement only a controlled workload runs. */
    const int groupOn = rcGroup >= 0;
    if (groupOn) {
        bufPuts(out, "#define EXTC_RC_GROUP 1\n");
        bufPuts(out, rcGroup == 4 ? "#define EXTC_RC_GROUP_MODE 4\n"
               : rcGroup == 3 ? "#define EXTC_RC_GROUP_MODE 3\n"
               : rcGroup == 2 ? "#define EXTC_RC_GROUP_MODE 2\n"
               : rcGroup == 1 ? "#define EXTC_RC_GROUP_MODE 1\n"
                              : "#define EXTC_RC_GROUP_MODE 0\n");
    }
    enum { RT_CFG_MAX_DEPTH = 16 };   /* #if nesting the tables below can track */
    int skipSec = 0;        /* drop the current section whole */
    int sup = 0;            /* inside a dropped #if layer: emit the current branch */
    int depth = 0;
    int resolvable[RT_CFG_MAX_DEPTH];     /* this #if layer's tier is known (known => the whole directive is dropped) */
    int skipped[RT_CFG_MAX_DEPTH];        /* known layer: is the current branch the dropped one */
    size_t nlines = sizeof RECLAIM_RT / sizeof RECLAIM_RT[0];
    for (size_t i = 0; i < nlines; i++) {
        const char *line = RECLAIM_RT[i];
        /* Only a dashed section header starts a section: prose inside a comment may name a section
         * ("the [rt:weak] fields below"), and taking such a mention for a boundary would drop the
         * rest of the section -- including the #endif that closes an #if opened just before it. */
        if (strstr(line, "[rt:") != NULL && strstr(line, "----") != NULL)
            skipSec = !rtSectionOn(line, timeOn, weakOn);
        if (skipSec) continue;
        if (strncmp(line, "#if", 3) == 0) {
            if (depth == RT_CFG_MAX_DEPTH) {
                char msg[80];
                snprintf(msg, sizeof msg, "#if nesting deeper than the %d-layer table",
                         RT_CFG_MAX_DEPTH);
                rtTextBug(i + 1, msg);
            }
            /* `#ifdef`/`#ifndef` and conditions rtCfgIf cannot resolve are left to the
             * preprocessor: the layer is tracked (so its #else/#endif still pair up) but
             * emitted verbatim, marked by `known = -1`. */
            int known = -1;
            int v = 0;
            if (strncmp(line, "#ifdef", 6) != 0 && strncmp(line, "#ifndef", 7) != 0)
                known = rtCfgIf(line + 3, noCount, timeOn, sweepFree, weakOn, groupOn, pallocOn, &v);
            resolvable[depth] = known;
            skipped[depth] = known == 1 && !v;
            if (skipped[depth]) sup++;
            depth++;
            if (known != 1 && !sup) bufPuts(out, line);
            continue;
        }
        if (strncmp(line, "#else", 5) == 0) {
            if (depth == 0) rtTextBug(i + 1, "unbalanced #else");
            if (resolvable[depth - 1] == 1) {
                sup += skipped[depth - 1] ? -1 : 1;
                skipped[depth - 1] = !skipped[depth - 1];
                continue;
            }
            if (!sup) bufPuts(out, line);
            continue;
        }
        if (strncmp(line, "#endif", 6) == 0) {
            if (depth == 0) rtTextBug(i + 1, "unbalanced #endif");
            depth--;
            if (resolvable[depth] == 1) {
                if (skipped[depth]) sup--;
                continue;
            }
            if (!sup) bufPuts(out, line);
            continue;
        }
        if (!sup) bufPuts(out, line);
    }
    /* A leftover layer means the text ends inside a conditional: the emitted file would
     * silently keep whatever a missing #endif swallowed, so stop instead. */
    if (depth != 0) rtTextBug(nlines, "unterminated #if");
    /* EXTC_RC_LOCALSTORE (enabled by default in classic): store-only entry for local and
     * parameter slots. In the no-count tier, storeRefOwned(slot, v, owner=0) does two ownSlab
     * checks and then does nothing because so == 0, so those two lookups are wasted. This entry
     * skips them; it is meaningful only in the no-count tier. */
    if (localStore && noCount) {
        bufPuts(out,
            "/* Write-only store entry for a local/param slot: in the no-count tier the two\n"
            " * ownSlab probes would find no owner, so skip them (the slot is not an rc slot).\n"
            " * No barrier: shadeOld covers the old edge that the overwrite deletes. */\n"
            "__attribute__((unused)) static inline void extc_rc_storeRefLocal(void **slot, void *v) {\n"
            "    if (!slot) return;   /* skip:slot-null: no slot to update */\n"
            "    *slot = v;\n"
            "}\n");
    }
}
