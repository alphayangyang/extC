/**
 * @file contract.c
 * @brief Exact compile-time feasibility for an SLA contract, and the corner-optimal knobs.
 *
 * This file recomputes the roofline model
 * in integers so that the verdict is a decision, not an estimate:
 *
 *     P(b)        = b*tau_t + W_s*W_64*tau_s + c_0                     (picoseconds)
 *     b_max(P)    = min(bCap, (P - W_s*W_64*tau_s - c_0) / tau_t)
 *     r_min(b)    = 1 + g*K/b
 *     r_max(M)    = 1 + (M - L - B)/(kappa_M*L)
 *     heapOK(b,M) <=> (L*kn)*(gn*K) + ((L+B)*kd)*(gd*b) <= (M*kd)*(gd*b)
 *     M_min(b)    = L + B + ceil(L*kn*gn*K / (kd*gd*b))
 *     lambda(r)   = c_sF + (c_t + c_sF)/(r - 1)
 *
 * No division decides a verdict: `heapOK` is a cross-multiplied integer comparison, and
 * `b_max` divides exactly as the proof's `Nat` division does (truncating, with `P` below the
 * fixed term reading as batch 0 -- the empty policy set the proof's §9 counterexample is
 * about). Floating point appears only in the *presentation* of `r` and `lambda`, and even
 * there the digits are produced by integer scaling and rounding.
 *
 * The products do not fit in 64 bits (a 64 GiB live set with the calibrated constants
 * already needs 96), hence the small 128-bit type below.
 *
 * Three properties are worth stating because the emitted C relies on them:
 *
 *   1. **`b*` is the corner.** `thm:optimal` puts the optimum at the largest feasible batch
 *      `b* = b_max(P_max)` together with `r* = r_max(M_max)`: raising the batch lowers the
 *      live-set multiplier and therefore the memory floor, so the pause budget is spent down
 *      to the last whole slot.
 *   2. **`M_min` is exact.** It is the ceiling of the same rational the inequality divides by,
 *      which is why it can be reported to the byte and compared with the budget.
 *   3. **`P_min` is a search, not a formula.** The smallest batch that fits a memory budget
 *      has no closed form once `c_0` is in the pause law (`thm:optimal`'s own counterexample
 *      to the paper's closed form), so the search runs upward from 1 and stops at the first
 *      batch that fits -- `bCap` steps at most.
 *
 * The synthesized knobs are written **ahead of** the reclamation runtime text, because that
 * text guards each knob with `#ifndef`: the contract wins over the default, and a conflicting
 * `-D` on the C compiler command line fails the build instead of silently weakening the
 * promise.
 */
#include "contract.h"

#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- 128-bit integers
 * `unsigned __int128`, with the pedantic diagnostic switched off around the typedef only: the
 * generated C never sees this type, it exists to keep the *compiler's* verdict exact. The rest
 * of the build stays strict ISO C11 (`-Wall -Wextra -Wpedantic`), and the pragma is what keeps
 * that flag honest for the file as a whole.
 */
#if !defined(__SIZEOF_INT128__)
#error "the contract solver needs a 128-bit integer type; it is built by the same GNU-compatible C compiler the emitted runtime already requires"
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
typedef unsigned __int128 ContractU128;
#pragma GCC diagnostic pop

/**
 * @brief Multiply two 64-bit values into a 128-bit product (never wraps).
 * @param a  First factor.
 * @param b  Second factor.
 * @return   `a * b`.
 */
static ContractU128 u128Mul64(unsigned long long a, unsigned long long b) {
    return (ContractU128)a * (ContractU128)b;
}

/**
 * @brief Multiply a 128-bit value by a 64-bit one (never wraps below 2^127).
 * @param a  Multiplicand.
 * @param b  Multiplier.
 * @return   `a * b`.
 */
static ContractU128 u128MulSmall(ContractU128 a, unsigned long long b) {
    return a * (ContractU128)b;
}

/**
 * @brief Add two 128-bit values (the solver's sums stay below 2^127).
 * @param a  First addend.
 * @param b  Second addend.
 * @return   `a + b`.
 */
static ContractU128 u128Add(ContractU128 a, ContractU128 b) { return a + b; }

/**
 * @brief Divide a 128-bit value by a 128-bit divisor, rounding half up.
 * @param n  Dividend.
 * @param d  Divisor, greater than zero.
 * @return   `floor(n / d + 1/2)`.
 */
static ContractU128 u128Round(ContractU128 n, ContractU128 d) {
    return n / d + ((n % d) * 2 >= d ? 1 : 0);
}

/* ---------------------------------------------------------------- calibration
 * Calibrated roofline parameters, as exact integers:
 * kappa_M = 1010/1000, g = 276/100, c_t = 4114/10000 ns/B, c_sF = 1404/100000 ns/B.
 * `tests/reclaim-contract/roofline.py --constants` holds this table, the runtime's `#define`s
 * and the proof's calibration note together, so a constant that moves in one place and not the
 * others is a red gate rather than a wrong contract.
 */
const ContractCalib contractCalibDefault = {
    524288,   /* B     : EXTC_RC_SLAB_SIZE, 512 KiB */
    1010,     /* kn    : kappa_M numerator */
    1000,     /* kd    : kappa_M denominator */
    276,      /* gn    : g numerator */
    100,      /* gd    : g denominator */
    64,       /* K     : EXTC_RC_MARK_EVERY */
    17490,    /* tauT  : 17.49 ns per popped slot, in ps */
    8,        /* Ws    : EXTC_RC_SWEEP_BUDGET */
    64,       /* W64   : slots per bitmap word */
    458,      /* tauS  : 0.458 ns per swept word, in ps */
    0,        /* c0    : fixed per-step cost, ps */
    256,      /* bCap  : EXTC_RC_MARK_BATCH_MAX */
    4114,     /* ctNum : c_t = 0.4114 ns per byte */
    10000,    /* ctDen */
    1404,     /* csfNum: c_sF = 0.01404 ns per byte */
    100000,   /* csfDen */
};

/* ---- runtime defaults the synthesis is relative to ---------------------------------
 * Each is a `#define` in `runtime/gc/`; the copy here is the baseline the contract is
 * expressed against, and `tests/reclaim-contract/roofline.py --constants` compares the two.
 */
#define CONTRACT_MARK_BATCH_POP_DEFAULT 200   /* EXTC_RC_MARK_BATCH_POP in 36-limits.c */
#define CONTRACT_MARK_COLD_BATCH_DEFAULT 32   /* EXTC_RC_MARK_COLD_BATCH in 36-limits.c */
#define CONTRACT_MARK_STEP_POP_DEFAULT 512    /* EXTC_RC_MARK_STEP_POP_MAX in 36-limits.c */
#define CONTRACT_SEG_DEADLINE_DEFAULT_US 40   /* EXTC_RC_SEG_DEADLINE_US in 60-mark.c */
#define CONTRACT_SCAN_CHUNK_DEFAULT 8192      /* EXTC_RC_SCAN_CHUNK in 60-mark.c */
#define CONTRACT_SCAN_STEP_DEFAULT 8192       /* EXTC_RC_SCAN_STEP_WORDS in 60-mark.c */
/*
 * One scanned pointer word, worst case, in picoseconds. The runtime's step-bound note prices a
 * 65536-word slice at 3.4-12 ns/word, so 12 ns is the conservative end of that scale and the
 * segment knobs below are derived against it.
 */
#define CONTRACT_SCAN_WORD_PS 12000ULL
/* Exact-integer domain of the solver. The bounds are what keeps every intermediate below
 * 2^127: a 64 GiB live set with 2^20-scale constants needs 96 bits, and the rounding step of
 * `lambda` multiplies that by 10^4. */
#define CONTRACT_MAX_BYTES (1ULL << 36)
#define CONTRACT_MAX_PS 10000000000000ULL     /* 10 s */
#define CONTRACT_MAX_CONST 1048576LL          /* 2^20 */

/* ---------------------------------------------------------------- parsing
 * One integer parser for both budgets: digits only, no sign, and an explicit range check so a
 * typo like `--contract-mem 99999999999999999999` is a diagnostic instead of a wrapped budget.
 */

/**
 * @brief Parse a run of decimal digits with an upper bound.
 * @param text  First digit.
 * @param len   Number of digits available.
 * @param cap   Largest accepted value.
 * @param out   Receives the value.
 * @return      `true` when every byte was a digit and the value did not exceed `cap`.
 */
static bool parseDigits(const char *text, size_t len, unsigned long long cap,
                        unsigned long long *out) {
    unsigned long long v = 0;
    if (len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned d;
        if (text[i] < '0' || text[i] > '9') return false;
        d = (unsigned)(text[i] - '0');
        if (v > (cap - d) / 10) return false;
        v = v * 10 + d;
    }
    *out = v;
    return true;
}

/**
 * @brief Case-insensitive comparison of a byte range with a lower-case literal.
 * @param text  First byte.
 * @param len   Length of the range.
 * @param lit   Lower-case literal terminated by NUL.
 * @return      `true` when the range spells `lit` in some case.
 */
static bool eqCi(const char *text, size_t len, const char *lit) {
    size_t i = 0;
    for (; i < len; i++) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!lit[i] || c != lit[i]) return false;
    }
    return lit[i] == 0;
}

/** @brief One accepted unit suffix and its multiplier. */
typedef struct {
    const char        *name;    /*!< lower-case suffix */
    unsigned long long scale;   /*!< multiplier into the base unit */
} ContractUnit;

/* SI and binary spellings are separate on purpose: `4.4MB` and `4.4MiB` differ by 4.6%, which
 * is the difference between a feasible and an infeasible contract at this scale. */
static const ContractUnit CONTRACT_SIZE_UNITS[] = {
    { "", 1ULL }, { "b", 1ULL }, { "byte", 1ULL }, { "bytes", 1ULL },
    { "k", 1000ULL }, { "kb", 1000ULL }, { "m", 1000000ULL }, { "mb", 1000000ULL },
    { "g", 1000000000ULL }, { "gb", 1000000000ULL },
    { "t", 1000000000000ULL }, { "tb", 1000000000000ULL },
    { "kib", 1024ULL }, { "mib", 1024ULL * 1024ULL },
    { "gib", 1024ULL * 1024ULL * 1024ULL },
};
static const ContractUnit CONTRACT_TIME_UNITS[] = {
    { "ps", 1ULL }, { "ns", 1000ULL }, { "us", 1000000ULL },
    { "ms", 1000000000ULL }, { "s", 1000000000000ULL },
};

/**
 * @brief Look a unit suffix up in one of the two tables.
 * @param table  Table to search.
 * @param count  Entries in `table`.
 * @param unit   Suffix bytes.
 * @param len    Suffix length.
 * @return       The multiplier, or 0 when the suffix is not in the table.
 */
static unsigned long long unitScale(const ContractUnit *table, size_t count,
                                    const char *unit, size_t len) {
    for (size_t i = 0; i < count; i++)
        if (eqCi(unit, len, table[i].name)) return table[i].scale;
    return 0;
}

/**
 * @brief Shared body of the two budget parsers: number, unit, multiply, bound.
 *
 * A fractional part is allowed (`4.4MB`, `1.5GiB`) and is multiplied by the unit before it
 * is truncated to whole bytes, so `4.4MB` and `4.40MB` are the same budget spelled twice.
 * Six fraction digits is the cap; beyond that the text is a typo, not a size.
 *
 * @param text    The argument.
 * @param table   Unit table.
 * @param count   Entries in `table`.
 * @param dflt    Multiplier for a bare number.
 * @param cap     Largest accepted value after the multiply.
 * @param out     Receives the scaled value.
 * @param why     Receives the diagnostic on failure.
 * @param whyCap  Capacity of `why`.
 * @return        `true` on success.
 */
static bool parseScaled(const char *text, const ContractUnit *table, size_t count,
                        unsigned long long dflt, unsigned long long cap,
                        unsigned long long *out, char *why, size_t whyCap) {
    unsigned long long whole = 0, fracNum = 0, fracDen = 1, scale, extra, value;
    const char *p;
    size_t digits = 0, unitLen;
    if (!text || !*text) { snprintf(why, whyCap, "an empty value is not a budget"); return false; }
    while (text[digits] >= '0' && text[digits] <= '9') digits++;
    if (digits == 0) {
        snprintf(why, whyCap, "`%s` does not start with a number", text);
        return false;
    }
    if (!parseDigits(text, digits, cap, &whole)) {
        snprintf(why, whyCap, "`%s` is out of range for this budget", text);
        return false;
    }
    p = text + digits;
    if (*p == '.') {
        size_t f = 0;
        p++;
        while (p[f] >= '0' && p[f] <= '9') {
            if (f >= 6) {
                snprintf(why, whyCap, "`%s` has more than six fraction digits", text);
                return false;
            }
            fracNum = fracNum * 10 + (unsigned long long)(p[f] - '0');
            fracDen *= 10;
            f++;
        }
        if (f == 0) {
            snprintf(why, whyCap, "`%s` has a point and no fraction", text);
            return false;
        }
        p += f;
    }
    if (*p == ' ') p++;
    unitLen = strlen(p);
    scale = unitLen == 0 ? dflt : unitScale(table, count, p, unitLen);
    if (scale == 0) {
        snprintf(why, whyCap, "`%s` is not a unit this compiler knows", p);
        return false;
    }
    /* The fraction is priced by the unit before the whole part is added, so neither product
     * can leave the 64-bit range the solver accepts. A fraction of the base unit is dropped. */
    extra = fracNum * scale / fracDen;
    if (extra > cap || whole > (cap - extra) / scale) {
        snprintf(why, whyCap, "`%s` is out of range for this budget", text);
        return false;
    }
    value = whole * scale + extra;
    if (value == 0) {
        snprintf(why, whyCap, "a budget of zero promises nothing");
        return false;
    }
    *out = value;
    return true;
}

void contractSpecInit(ContractSpec *spec) { memset(spec, 0, sizeof *spec); }

/**
 * @brief Parse a memory size into bytes; the accepted units are listed in contract.h.
 *
 * The two budget parsers share one body and differ only in the unit table and in the
 * multiplier a bare number gets, so a size and a duration cannot drift apart in what they
 * accept or in where they draw the range line.
 *
 * @param text    The argument as written on the command line.
 * @param out     Receives the size in bytes.
 * @param why     Receives a one-line explanation when the parse fails.
 * @param whyCap  Capacity of `why`.
 * @return        `true` when `text` was a size.
 */
bool contractParseSize(const char *text, unsigned long long *out, char *why, size_t whyCap) {
    return parseScaled(text, CONTRACT_SIZE_UNITS,
                       sizeof CONTRACT_SIZE_UNITS / sizeof CONTRACT_SIZE_UNITS[0],
                       1ULL, CONTRACT_MAX_BYTES, out, why, whyCap);
}

/**
 * @brief Parse a duration into picoseconds; the accepted units are listed in contract.h.
 *
 * A bare number is picoseconds, which is the unit the solver works in, so `--contract-pause
 * 5000000` and `--contract-pause 5us` are the same budget.
 *
 * @param text    The argument as written on the command line.
 * @param out     Receives the duration in picoseconds.
 * @param why     Receives a one-line explanation when the parse fails.
 * @param whyCap  Capacity of `why`.
 * @return        `true` when `text` was a duration.
 */
bool contractParsePause(const char *text, unsigned long long *out, char *why, size_t whyCap) {
    return parseScaled(text, CONTRACT_TIME_UNITS,
                       sizeof CONTRACT_TIME_UNITS / sizeof CONTRACT_TIME_UNITS[0],
                       1000ULL, CONTRACT_MAX_PS, out, why, whyCap);
}

/**
 * @brief Parse a plain decimal (`1.010`) into an exact numerator/denominator pair.
 *
 * At most six fractional digits: the calibrated constants have four and five, and a longer
 * fraction would only invite a precision the model does not have.
 *
 * @param text  The value.
 * @param num   Receives the numerator.
 * @param den   Receives the denominator.
 * @return      `true` when the text was a decimal with at most six fraction digits.
 */
static bool parseDecimal(const char *text, long long *num, long long *den) {
    unsigned long long whole = 0, frac = 0, scale = 1, value;
    const char *p = text;
    size_t n = 0;
    while (p[n] >= '0' && p[n] <= '9') n++;
    if (n == 0) return false;
    if (!parseDigits(p, n, (unsigned long long)CONTRACT_MAX_CONST, &whole)) return false;
    p += n;
    if (*p == '.') {
        size_t f = 0;
        p++;
        while (p[f] >= '0' && p[f] <= '9') {
            if (f >= 6) return false;
            frac = frac * 10 + (unsigned long long)(p[f] - '0');
            scale *= 10;
            f++;
        }
        if (f == 0) return false;
        p += f;
    }
    if (*p != 0) return false;
    value = whole * scale + frac;
    if (value == 0 || value > (unsigned long long)CONTRACT_MAX_CONST) return false;
    *num = (long long)value;
    *den = (long long)scale;
    return true;
}

/**
 * @brief Reject a calibration that could overflow the solver or has no meaning.
 * @param cal  Constants to test.
 * @param why  Receives the diagnostic.
 * @param cap  Capacity of `why`.
 * @return     `true` when every constant is usable.
 */
static bool calibValid(const ContractCalib *cal, char *why, size_t cap) {
    const long long vals[] = { cal->B, cal->kn, cal->kd, cal->gn, cal->gd, cal->K,
                               cal->tauT, cal->Ws, cal->W64, cal->tauS, cal->bCap,
                               cal->ctDen, cal->csfDen };
    for (size_t i = 0; i < sizeof vals / sizeof vals[0]; i++) {
        if (vals[i] <= 0) {
            snprintf(why, cap, "every calibrated constant has to be positive");
            return false;
        }
        if (vals[i] > CONTRACT_MAX_CONST) {
            snprintf(why, cap, "a calibrated constant is above %lld", CONTRACT_MAX_CONST);
            return false;
        }
    }
    if (cal->c0 < 0 || cal->c0 > CONTRACT_MAX_CONST) {
        snprintf(why, cap, "c_0 has to be between 0 and %lld", CONTRACT_MAX_CONST);
        return false;
    }
    if (cal->ctNum < 0 || cal->csfNum < 0) {
        snprintf(why, cap, "c_t and c_sF cannot be negative");
        return false;
    }
    if (cal->ctNum == 0 && cal->csfNum == 0) {
        snprintf(why, cap, "c_t + c_sF has to be positive: a zero tax has no roofline");
        return false;
    }
    if (cal->Ws * cal->W64 > CONTRACT_MAX_CONST) {
        snprintf(why, cap, "W_s*W_64 is above %lld", CONTRACT_MAX_CONST);
        return false;
    }
    return true;
}

/**
 * @brief Load a `key=value` calibration profile over the built-in constants.
 *
 * Only the keys named in contract.h are accepted, and an unknown one is an error rather than
 * a line to skip: a profile with a typo would otherwise silently judge the contract with the
 * wrong hardware. Integer-valued keys reject a fractional spelling, because a fractional `K`
 * or `bCap` has no meaning and would have been truncated.
 *
 * @param cal     Constants to overwrite in place (start from `contractCalibDefault`).
 * @param path    Profile path.
 * @param why     Receives a one-line explanation when the file is rejected.
 * @param whyCap  Capacity of `why`.
 * @return        `true` when the whole profile was read and every value was in range.
 */
bool contractCalibLoad(ContractCalib *cal, const char *path, char *why, size_t whyCap) {
    char text[16384];
    FILE *f = fopen(path, "rb");
    size_t n, lineNo = 0;
    char *line;
    bool tooBig;
    if (!f) { snprintf(why, whyCap, "cannot read `%s`", path); return false; }
    n = fread(text, 1, sizeof text - 1, f);
    tooBig = !feof(f);
    fclose(f);
    text[n] = 0;
    if (tooBig) {
        snprintf(why, whyCap, "the profile is larger than %zu bytes", sizeof text - 1);
        return false;
    }
    line = text;
    while (*line) {
        char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        char *body, *eq, *key, *val;
        size_t klen, vlen;
        long long num = 0, den = 1;
        unsigned long long ival = 0;
        bool integer, decimalKey;
        lineNo++;
        line[len] = 0;
        body = line;
        while (*body == ' ' || *body == '\t') body++;
        if (!*body || *body == '#') goto nextLine;
        eq = strchr(body, '=');
        if (!eq) {
            snprintf(why, whyCap, "%s:%zu: expected `key=value`", path, lineNo);
            return false;
        }
        *eq = 0;
        key = body;
        val = eq + 1;
        klen = strlen(key);
        while (klen > 0 && (key[klen - 1] == ' ' || key[klen - 1] == '\t')) key[--klen] = 0;
        while (*val == ' ' || *val == '\t') val++;
        vlen = strlen(val);
        while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t' || val[vlen - 1] == '\r'))
            val[--vlen] = 0;
        integer = parseDigits(val, vlen, (unsigned long long)CONTRACT_MAX_CONST, &ival);
        if (integer) {
            num = (long long)ival;
            den = 1;
        } else if (!parseDecimal(val, &num, &den)) {
            snprintf(why, whyCap, "%s:%zu: `%s` is not a number", path, lineNo, val);
            return false;
        }
        decimalKey = strcmp(key, "kappa_M") == 0 || strcmp(key, "g") == 0 ||
                     strcmp(key, "c_t") == 0 || strcmp(key, "c_sF") == 0;
        if (!decimalKey && den != 1) {
            snprintf(why, whyCap, "%s:%zu: `%s` has to be a whole number", path, lineNo, key);
            return false;
        }
        if (strcmp(key, "kappa_M") == 0) { cal->kn = num; cal->kd = den; }
        else if (strcmp(key, "g") == 0) { cal->gn = num; cal->gd = den; }
        else if (strcmp(key, "kn") == 0) cal->kn = num;
        else if (strcmp(key, "kd") == 0) cal->kd = num;
        else if (strcmp(key, "gn") == 0) cal->gn = num;
        else if (strcmp(key, "gd") == 0) cal->gd = num;
        else if (strcmp(key, "K") == 0) cal->K = num;
        else if (strcmp(key, "B") == 0) cal->B = num;
        else if (strcmp(key, "tau_t") == 0) cal->tauT = num;
        else if (strcmp(key, "tau_s") == 0) cal->tauS = num;
        else if (strcmp(key, "W_s") == 0) cal->Ws = num;
        else if (strcmp(key, "W_64") == 0) cal->W64 = num;
        else if (strcmp(key, "c_0") == 0) cal->c0 = num;
        else if (strcmp(key, "bCap") == 0) cal->bCap = num;
        else if (strcmp(key, "c_t") == 0) { cal->ctNum = num; cal->ctDen = den; }
        else if (strcmp(key, "c_sF") == 0) { cal->csfNum = num; cal->csfDen = den; }
        else {
            snprintf(why, whyCap, "%s:%zu: unknown key `%s`", path, lineNo, key);
            return false;
        }
nextLine:
        if (!nl) break;
        *nl = '\n';
        line = nl + 1;
    }
    return calibValid(cal, why, whyCap);
}
/* ---------------------------------------------------------------- the model
 * Four functions, each the proof's own definition. `pauseAt` and `heapOk` are what decide a
 * verdict; `mMinAt` and `lambdaE4` are what a person reads afterwards.
 */

/**
 * @brief P(b): the pause one bounded step of batch `b` costs, in picoseconds.
 *
 * The proof's `pause = b*tauT + Ws*W64*tauS + c0`. The middle term is the sweep words one step
 * frees, which does not depend on `b`, so it is a floor no batch can go below.
 *
 * @param cal  Calibrated constants.
 * @param b    Batch size (popped slots per step).
 * @return     Picoseconds.
 */
static unsigned long long pauseAt(const ContractCalib *cal, long long b) {
    return (unsigned long long)cal->Ws * (unsigned long long)cal->W64 * (unsigned long long)cal->tauS
         + (unsigned long long)cal->c0
         + (unsigned long long)b * (unsigned long long)cal->tauT;
}

/**
 * @brief `heapOK(b, M)`: is the live set plus the runtime's garbage still under the wall?
 *
 * The proof's `feasible_iff_heapOK`, written the way the proof writes it --
 * `(L*kn)*(gn*K) + ((L+B)*kd)*(gd*b) <= (M*kd)*(gd*b)` -- so no division and no rounding is
 * involved in the answer.
 *
 * @param cal   Calibrated constants.
 * @param b     Batch size.
 * @param live  Live set `L`, in bytes.
 * @param mem   Memory budget `M`, in bytes.
 * @return      `true` when a policy with batch `b` fits under `M`.
 */
static bool heapOk(const ContractCalib *cal, long long b, long long live,
                   unsigned long long mem) {
    unsigned long long g = (unsigned long long)cal->gd * (unsigned long long)b;
    ContractU128 lhs = u128Add(
        u128MulSmall(u128Mul64((unsigned long long)live, (unsigned long long)cal->kn),
                     (unsigned long long)(cal->gn * cal->K)),
        u128MulSmall(u128Mul64((unsigned long long)(live + cal->B),
                               (unsigned long long)cal->kd), g));
    ContractU128 rhs = u128MulSmall(u128Mul64(mem, (unsigned long long)cal->kd), g);
    return lhs <= rhs;
}

/**
 * @brief `M_min(b)`: the smallest memory budget batch `b` can meet, to the byte.
 *
 * `L + B + ceil(L*kn*gn*K / (kd*gd*b))`, which is `heapOK` solved for `M` with the ceiling
 * taken, so the answer can be compared with a budget directly.
 *
 * @param cal   Calibrated constants.
 * @param b     Batch size.
 * @param live  Live set `L`, in bytes.
 * @return      Bytes.
 */
static long long mMinAt(const ContractCalib *cal, long long b, long long live) {
    ContractU128 num = u128MulSmall(
        u128Mul64((unsigned long long)live, (unsigned long long)cal->kn),
        (unsigned long long)(cal->gn * cal->K));
    ContractU128 den = u128MulSmall(
        u128Mul64((unsigned long long)cal->kd, (unsigned long long)cal->gd),
        (unsigned long long)b);
    return live + cal->B + (long long)(num / den + ((num % den) != 0 ? 1 : 0));
}

/**
 * @brief `lambda(r)` at `r = rNum/rDen`, in nanoseconds per byte, times 10000 and rounded.
 *
 * `c_sF + (c_t + c_sF)/(r - 1)` with every term kept as an exact rational until the final
 * rounding: `c_sF + (c_t + c_sF)*rDen/(rNum - rDen)`. Only the reported digits are rounded.
 *
 * @param cal   Calibrated constants.
 * @param rNum  `r` numerator (the corner's `r*`).
 * @param rDen  `r` denominator.
 * @return      `lambda * 10000` rounded, or `INT64_MAX` when it exceeds that range.
 */
static long long lambdaE4(const ContractCalib *cal, long long rNum, long long rDen) {
    long long dR = rNum - rDen;
    unsigned long long mix;
    ContractU128 n, d, q;
    if (dR <= 0) return 0;
    mix = (unsigned long long)(cal->ctNum * cal->csfDen)
        + (unsigned long long)(cal->csfNum * cal->ctDen);
    n = u128Add(
        u128MulSmall(u128Mul64((unsigned long long)cal->csfNum, (unsigned long long)cal->ctDen),
                     (unsigned long long)dR),
        u128Mul64(mix, (unsigned long long)rDen));
    d = u128MulSmall(u128Mul64((unsigned long long)cal->ctDen, (unsigned long long)cal->csfDen),
                     (unsigned long long)dR);
    q = u128Round(u128MulSmall(n, 10000ULL), d);
    if (q > (ContractU128)INT64_MAX) return INT64_MAX;
    return (long long)q;
}

void contractSolve(const ContractSpec *spec, const ContractCalib *cal, int tier,
                   ContractResult *out) {
    long long live, b, floorPs;
    unsigned long long mem;
    memset(out, 0, sizeof *out);
    out->status = CONTRACT_OFF;
    out->tier = tier;
    out->live = spec->liveBytes;
    out->memMax = spec->haveMem ? spec->memBytes : 0;
    out->pausePs = spec->havePause ? spec->pausePs : 0;
    out->fail = CONTRACT_FAIL_NONE;
    floorPs = cal->Ws * cal->W64 * cal->tauS + cal->c0;
    out->pOnePs = cal->tauT + floorPs;
    if (!spec->active) return;
    /* A unit with no reclamation runtime cannot pause in a collector: both budgets hold with
     * zero collector work, which is a stronger promise than the contract asked for. */
    if (tier <= 0) { out->status = CONTRACT_ELIDED; return; }
    live = spec->liveBytes;
    mem = out->memMax;
    /* b* = b_max(P_max): the largest batch the pause budget buys. The event tier (1) has no
     * sweep step to bound, so its pause budget costs nothing and its batch is the cap. */
    if (tier == 1 || out->pausePs == 0) {
        b = cal->bCap;
    } else if (out->pausePs < (unsigned long long)floorPs) {
        b = 0;   /* P below the fixed term: the proof's Nat division gives 0, no policy fits */
    } else {
        unsigned long long room =
            (out->pausePs - (unsigned long long)floorPs) / (unsigned long long)cal->tauT;
        b = room > (unsigned long long)cal->bCap ? cal->bCap : (long long)room;
    }
    out->bStar = b;
    if (b < 1) {
        out->status = CONTRACT_INFEASIBLE;
        out->fail = CONTRACT_FAIL_PAUSE;
        return;
    }
    out->rMinNum = cal->gd * b + cal->gn * cal->K;
    out->rMinDen = cal->gd * b;
    out->mMin = mMinAt(cal, b, live);
    if (mem > 0) {
        long long reserve = live + cal->B;
        if (mem <= (unsigned long long)reserve) {
            out->status = CONTRACT_INFEASIBLE;
            out->fail = CONTRACT_FAIL_RESERVE;
            return;
        }
        out->rMaxNum = live * cal->kn
                     + (long long)(mem - (unsigned long long)reserve) * cal->kd;
        out->rMaxDen = live * cal->kn;
        out->lambdaE4 = lambdaE4(cal, out->rMaxNum, out->rMaxDen);
        /* P_min(M_max) is a search: the smallest batch whose garbage still fits the wall. */
        for (long long p = 1; p <= cal->bCap; p++)
            if (heapOk(cal, p, live, mem)) { out->pMinPs = (long long)pauseAt(cal, p); break; }
        if (!heapOk(cal, b, live, mem)) {
            out->status = CONTRACT_INFEASIBLE;
            out->fail = CONTRACT_FAIL_HEAP;
            return;
        }
    }
    out->status = CONTRACT_FEASIBLE;
    /* The corner-optimal policy, as the four mark knobs. The runtime refuses
     * `MARK_COLD_BATCH > MARK_BATCH_MAX` and `MARK_BATCH_POP > MARK_BATCH_MAX`, so a batch
     * below either default clamps both down to it instead of tripping the `#error`. */
    out->defBatchMax = b;
    /* The pause law prices `b` popped slots per step, and the runtime clamps a step's pops to
     * `MARK_STEP_POP_MAX` for every pressure factor up to 4, so the pop ceiling *is* the batch:
     * anything larger would spend a pause the contract never paid for. */
    out->defStepPopMax = b;
    out->defBatchPop = b < CONTRACT_MARK_BATCH_POP_DEFAULT ? b : CONTRACT_MARK_BATCH_POP_DEFAULT;
    out->defColdBatch = b < CONTRACT_MARK_COLD_BATCH_DEFAULT ? b : CONTRACT_MARK_COLD_BATCH_DEFAULT;
    /* Two more decisions the pause budget forces. The sweep pressure factor keeps its default,
     * because the proof's pause constant is computed at that factor (8 x 4 sweep words), so the
     * default is exactly what the model prices; the segment knobs, on the other hand, only earn
     * their place when the budget is tighter than the runtime's own step deadline -- above it the
     * defaults already respect the budget and changing them buys nothing. The per-step word
     * allowance deliberately keeps its default too: the cursor quantum is what shortens a pause,
     * the allowance is what keeps the quota from starving. */
    out->defSegKnobs = tier >= 2 && out->pausePs > 0
                    && out->pausePs < (unsigned long long)CONTRACT_SEG_DEADLINE_DEFAULT_US * 1000000ULL;
    if (out->defSegKnobs) {
        unsigned long long dl = out->pausePs * 3 / 4 / 1000000ULL;
        unsigned long long chunk = out->pausePs / CONTRACT_SCAN_WORD_PS;
        unsigned long long check = out->pausePs / (8 * CONTRACT_SCAN_WORD_PS);
        if (dl < 1) dl = 1;
        if (dl > (unsigned long long)CONTRACT_SEG_DEADLINE_DEFAULT_US) dl = CONTRACT_SEG_DEADLINE_DEFAULT_US;
        if (chunk < 1) chunk = 1;
        if (chunk > (unsigned long long)CONTRACT_SCAN_CHUNK_DEFAULT) chunk = CONTRACT_SCAN_CHUNK_DEFAULT;
        if (check < 1) check = 1;
        if (check > 512) check = 512;
        out->defDeadlineUs = (long long)dl;
        out->defScanChunk = (long long)chunk;
        out->defStepWords = CONTRACT_SCAN_STEP_DEFAULT;
        out->defCheckWords = (long long)check;
    }
}

/* ---------------------------------------------------------------- presentation
 * Everything below only writes down what the solver already decided, and every number is the
 * integer the verdict was made from. The one rounded quantity is `lambda`, which is a rate a
 * person reads, not a boundary anything is compared against.
 */

/**
 * @brief Format a byte count as decimal megabytes with two places (`4.48MB`).
 * @param dst    Destination buffer.
 * @param cap    Capacity of `dst`.
 * @param bytes  Byte count.
 */
static void formatMb(char *dst, size_t cap, long long bytes) {
    unsigned long long v = bytes > 0 ? (unsigned long long)bytes : 0;
    unsigned long long whole = v / 1000000ULL;
    unsigned long long h = (v % 1000000ULL + 5000ULL) / 10000ULL;
    if (h >= 100) { whole++; h -= 100; }
    snprintf(dst, cap, "%llu.%02lluMB", whole, h);
}

/**
 * @brief Format an exact rational with four decimal places (`2.7581`).
 * @param dst  Destination buffer.
 * @param cap  Capacity of `dst`.
 * @param num  Numerator.
 * @param den  Denominator; a non-positive one formats as `n/a`.
 */
static void formatFixed4(char *dst, size_t cap, long long num, long long den) {
    ContractU128 q;
    if (den <= 0) { snprintf(dst, cap, "n/a"); return; }
    q = u128Round(u128Mul64((unsigned long long)num, 10000ULL),
                  (ContractU128)(unsigned long long)den);
    if (q > (ContractU128)INT64_MAX) { snprintf(dst, cap, "huge"); return; }
    snprintf(dst, cap, "%llu.%04llu", (unsigned long long)q / 10000ULL,
             (unsigned long long)q % 10000ULL);
}

/**
 * @brief Format a value already scaled by 10000 (`0.2560`).
 * @param dst  Destination buffer.
 * @param cap  Capacity of `dst`.
 * @param e4   The scaled value, or `INT64_MAX` when the rate is too large to name.
 */
static void formatE4(char *dst, size_t cap, long long e4) {
    if (e4 == INT64_MAX) { snprintf(dst, cap, "huge"); return; }
    snprintf(dst, cap, "%lld.%04lld", e4 / 10000, e4 % 10000);
}

/**
 * @brief Format picoseconds as `251.986ns`.
 * @param dst  Destination buffer.
 * @param cap  Capacity of `dst`.
 * @param ps   Picoseconds; 0 formats as `n/a`.
 */
static void formatPsNs(char *dst, size_t cap, long long ps) {
    if (ps <= 0) { snprintf(dst, cap, "n/a"); return; }
    snprintf(dst, cap, "%lld.%03lldns", ps / 1000, ps % 1000);
}

/**
 * @brief Name a status the way the emitted header comment spells it.
 * @param s  Status.
 * @return   `off`, `elided`, `feasible` or `infeasible`.
 */
static const char *statusName(ContractStatus s) {
    switch (s) {
    case CONTRACT_ELIDED: return "elided";
    case CONTRACT_FEASIBLE: return "feasible";
    case CONTRACT_INFEASIBLE: return "infeasible";
    default: return "off";
    }
}

/**
 * @brief Render the one-line `[contract]` summary (no leading `extc: `, no newline).
 *
 * Every field is `key=value` so a gate can grep it, and a quantity that does not exist for
 * this verdict reads `n/a` rather than `0`: `M_min=0.00MB` would look like a floor of zero.
 *
 * @param dst   Destination buffer.
 * @param cap   Capacity of `dst`.
 * @param res   The solver's verdict.
 */
static void renderSummary(char *dst, size_t cap, const ContractResult *res) {
    char mb[32] = "n/a", bytes[24] = "n/a", b[24] = "n/a", r[24] = "n/a", rmin[24] = "n/a";
    char lam[40] = "n/a", pmin[24] = "n/a", mm[24] = "unset", pm[24] = "unset";
    if (res->bStar >= 1) {
        snprintf(b, sizeof b, "%lld", res->bStar);
        snprintf(bytes, sizeof bytes, "%lld", res->mMin);
        formatMb(mb, sizeof mb, res->mMin);
        formatFixed4(rmin, sizeof rmin, res->rMinNum, res->rMinDen);
    }
    if (res->rMaxDen > 0) {
        char digits[24];
        formatFixed4(r, sizeof r, res->rMaxNum, res->rMaxDen);
        formatE4(digits, sizeof digits, res->lambdaE4);
        snprintf(lam, sizeof lam, "%s ns/B", digits);
    }
    if (res->pMinPs > 0) snprintf(pmin, sizeof pmin, "%lldps", res->pMinPs);
    if (res->memMax > 0) snprintf(mm, sizeof mm, "%llu", res->memMax);
    if (res->pausePs > 0) snprintf(pm, sizeof pm, "%llups", res->pausePs);
    snprintf(dst, cap,
             "[contract] status=%s tier=T%d L=%lld M_max=%s P_max=%s b*=%s r*=%s r_min=%s"
             " M_min=%s M_min_bytes=%s lambda_opt=%s P_min=%s scope=collector-model",
             statusName(res->status), res->tier, res->live, mm, pm, b, r, rmin,
             mb, bytes, lam, pmin);
}

/**
 * @brief Write the machine-readable `[contract]` line into the generated C.
 *
 * One comment line, `key=value` pairs, so a person reading the artifact and a gate grepping
 * it see the same verdict the compiler acted on.
 *
 * @param out   Buffer the generated C is being written to.
 * @param spec  Budgets from the command line.
 * @param res   The solver verdict.
 */
void contractEmitHeader(Buf *out, const ContractSpec *spec, const ContractResult *res) {
    char line[768];
    if (!spec->active) return;
    renderSummary(line, sizeof line, res);
    bufPuts(out, "/* ");
    bufPuts(out, line);
    bufPuts(out, " */\n");
}

/**
 * @brief Write the synthesized `#define` overrides ahead of the reclamation runtime text.
 *
 * The runtime guards every knob with `#ifndef`, so a definition written here wins, and a
 * conflicting `-D` on the C compiler command line becomes a redefinition the build reports
 * instead of a silently weaker contract.
 *
 * @param out   Buffer the generated C is being written to.
 * @param spec  Budgets from the command line.
 * @param res   The solver verdict; only a reclaiming tier emits anything.
 */
void contractEmitDefines(Buf *out, const ContractSpec *spec, const ContractResult *res) {
    if (!spec->active || res->status != CONTRACT_FEASIBLE) return;
    bufPuts(out,
        "/* Compile-time SLA contract: the corner the solver named, as runtime knobs.\n"
        " * b* is the batch one bounded mark step pops; holding it is what keeps P(b) <= P_max.\n"
        " * Every one of these is guarded by `#ifndef` in the runtime below, so a definition here\n"
        " * wins over the default and a conflicting -D on the C compiler command line shows up as\n"
        " * a redefinition instead of silently weakening the contract. */\n");
    bufPrintf(out, "#define EXTC_RC_MARK_BATCH_MAX %lld\n", res->defBatchMax);
    bufPrintf(out, "#define EXTC_RC_MARK_STEP_POP_MAX %lld\n", res->defStepPopMax);
    bufPrintf(out, "#define EXTC_RC_MARK_BATCH_POP %lld\n", res->defBatchPop);
    bufPrintf(out, "#define EXTC_RC_MARK_COLD_BATCH %lld\n", res->defColdBatch);
    if (res->memMax > 0)
        bufPrintf(out, "#define EXTC_RC_MEM_WALL %llu\n", res->memMax);
    if (spec->enforce)
        bufPuts(out, "#define EXTC_RC_ROUND_CAP_ENFORCE 1\n");
    if (res->defSegKnobs) {
        bufPrintf(out, "#define EXTC_RC_SEG_DEADLINE_US %lld\n", res->defDeadlineUs);
        bufPrintf(out, "#define EXTC_RC_SCAN_CHUNK %lld\n", res->defScanChunk);
        bufPrintf(out, "#define EXTC_RC_SCAN_STEP_WORDS %lld\n", res->defStepWords);
        bufPrintf(out, "#define EXTC_RC_SEG_CHECK_WORDS %lld\n", res->defCheckWords);
    }
}

/**
 * @brief Write the constructor that arms the synthesized memory wall.
 *
 * The wall is a `static` datum inside the runtime text, so the only place that can set it is
 * a function this translation unit defines after it. A constructor runs before `main`, hence
 * before the first allocation asks for the wall; the environment variable keeps its say only
 * in a build without a memory budget (`#ifndef EXTC_RC_MEM_WALL`).
 *
 * @param out   Buffer the generated C is being written to.
 * @param spec  Budgets from the command line.
 * @param cal   Calibration for converting resident bytes to managed bytes.
 * @param res   The solver verdict.
 */
void contractEmitWall(Buf *out, const ContractSpec *spec, const ContractCalib *cal,
                      const ContractResult *res) {
    if (!spec->active || res->status != CONTRACT_FEASIBLE || res->memMax == 0) return;
    /* M = startup RSS + L + B + kappa * (heap - L). The 2^36 byte and
     * 2^20 calibration limits keep the product below 2^56. Never enlarge
     * the managed wall for a calibration that assumes partial residency. */
    bufPrintf(out,
        "/* Sample once, outside the allocation path. Later native allocations and\n"
        " * changes in page residency are outside the calibrated model. */\n"
        "__attribute__((constructor)) static void extc_rc_contractWall(void) {\n"
        "    long long startup = 0;\n"
        "#ifdef __linux__\n"
        "    FILE *fp = fopen(\"/proc/self/status\", \"r\");\n"
        "    if (fp) {\n"
        "        char line[256];\n"
        "        while (fgets(line, sizeof line, fp)) {\n"
        "            long long kb;\n"
        "            if (sscanf(line, \"VmRSS: %%lld kB\", &kb) == 1) { startup = kb * 1024; break; }\n"
        "        }\n"
        "        fclose(fp);\n"
        "    }\n"
        "#endif\n"
        "    if (!startup) fputs(\"[contract] startup RSS unavailable, using model only\\n\", stderr);\n"
        "    const long long live = %lldLL;\n"
        "    const long long available = (long long)EXTC_RC_MEM_WALL - startup;\n"
        "    if (available < %lldLL)\n"
        "        fprintf(stderr, \"[contract] startup RSS leaves less than M_min: startup=%%lld B, \"\n"
        "                \"available=%%lld B, M_min=%lld B. Continuing without a joint guarantee.\\n\", startup, available);\n"
        "    const long long excess = available - live - %lldLL;\n"
        "    extc_rc_mmax = live + (excess > 0 ? excess * %lldLL / %lldLL : 0);\n"
        "}\n", res->live, res->mMin, res->mMin, cal->B, cal->kd, cal->kn > cal->kd ? cal->kn : cal->kd);
}

void contractDiagnostic(const ContractSpec *spec, const ContractCalib *cal,
                        const ContractResult *res, char *msg, size_t msgCap,
                        char *note, size_t noteCap) {
    char rmin[24], mmin[32], pmin[32], p1[32];
    long long reserve = res->live + cal->B;
    formatFixed4(rmin, sizeof rmin, res->rMinNum, res->rMinDen);
    formatMb(mmin, sizeof mmin, res->mMin);
    formatPsNs(pmin, sizeof pmin, res->pMinPs);
    formatPsNs(p1, sizeof p1, res->pOnePs);
    switch (res->fail) {
    case CONTRACT_FAIL_PAUSE:
        snprintf(msg, msgCap,
                 "The pause budget P_max=%llu ps is below the contract's pause floor P(1)=%s:"
                 " one bounded step already costs a popped slot plus W_s*W_64 swept words, so no"
                 " batch b >= 1 fits and the feasible policy set is empty.",
                 res->pausePs, p1);
        snprintf(note, noteCap,
                 "P(b) = b*tau_t + W_s*W_64*tau_s + c_0 = b*%lld + %lld ps; raise"
                 " --contract-pause to at least %lldps",
                 cal->tauT,
                 cal->Ws * cal->W64 * cal->tauS + cal->c0,
                 res->pOnePs);
        break;
    case CONTRACT_FAIL_RESERVE:
        snprintf(msg, msgCap,
                 "The memory budget M_max=%llu B is not above the live set plus the runtime's slab"
                 " reserve (M_max <= L + B = %lld B), so no reclamation policy can hold the live set"
                 " inside the budget at all.",
                 res->memMax, reserve);
        snprintf(note, noteCap,
                 "L=%lld B and B=%lld B are the two terms; raise --contract-mem above %lld B or"
                 " lower --contract-live",
                 res->live, cal->B, reserve);
        break;
    case CONTRACT_FAIL_HEAP:
        snprintf(msg, msgCap,
                 "The memory budget M_max=%llu B is below the contract floor: at b_max=%lld and"
                 " r_min(b_max)=%s the smallest feasible memory is M_min=%lld B (%s), and"
                 " P_min(M_max)=%s, so no policy meets (M_max, P_max).",
                 res->memMax, res->bStar, rmin, res->mMin, mmin, pmin);
        snprintf(note, noteCap,
                 "M_min is L + B + ceil(L*kappa_M*g*K/b); it is %lld B at b_max=%lld and grows as b"
                 " falls, so raising --contract-mem to %lld B or raising --contract-pause (a larger"
                 " b) are the two ways out%s",
                 res->mMin, res->bStar, res->mMin,
                 res->pMinPs > 0 ? "; the pause budget this wall would need is the one quoted"
                                 : "; this wall is unreachable at any batch up to bCap, so only the memory budget can move");
        break;
    default:
        snprintf(msg, msgCap, "The SLA contract is infeasible.");
        snprintf(note, noteCap, "see --explain-contract for the derivation");
        break;
    }
    (void)spec;
}

void contractExplain(const ContractSpec *spec, const ContractCalib *cal,
                     const ContractResult *res) {
    char line[768], p1[32], mmin[32], rmin[24], rmax[24], pmin[24] = "n/a";
    if (!spec->active) return;
    renderSummary(line, sizeof line, res);
    fprintf(stderr, "extc: %s\n", line);
    if (!spec->explain) return;
    formatPsNs(p1, sizeof p1, res->pOnePs);
    formatMb(mmin, sizeof mmin, res->mMin);
    formatFixed4(rmin, sizeof rmin, res->rMinNum, res->rMinDen);
    formatFixed4(rmax, sizeof rmax, res->rMaxNum, res->rMaxDen);
    fprintf(stderr,
            "extc: [contract] calibration B=%lld kappa_M=%lld/%lld g=%lld/%lld K=%lld"
            " tau_t=%lldps tau_s=%lldps W_s=%lld W_64=%lld c_0=%lld bCap=%lld"
            " c_t=%lld/%lld c_sF=%lld/%lld\n",
            cal->B, cal->kn, cal->kd, cal->gn, cal->gd, cal->K,
            cal->tauT, cal->tauS, cal->Ws, cal->W64, cal->c0, cal->bCap,
            cal->ctNum, cal->ctDen, cal->csfNum, cal->csfDen);
    if (res->status == CONTRACT_ELIDED) {
        fprintf(stderr,
                "extc: [contract] the unit emits no reclamation runtime (T0): no collector"
                " pauses or collector memory wall. Process RSS is unchecked (%s,"
                " %s)\n",
                res->memMax > 0 ? "M_max given" : "no memory budget",
                res->pausePs > 0 ? "P_max given" : "no pause budget");
        return;
    }
    if (res->pMinPs > 0) snprintf(pmin, sizeof pmin, "%lldps", res->pMinPs);
    fprintf(stderr,
            "extc: [contract] P(1)=%s, r_min(b*)=%s, r_max(M_max)=%s,"
            " M_min(b*)=%s (%lld B), P_min(M_max)=%s\n",
            p1, rmin, rmax, mmin, res->mMin, pmin);
    if (res->tier == 1)
        fprintf(stderr,
                "extc: [contract] the event tier frees an object when its holder count reaches"
                " zero, so there is no bounded collector step to price: the pause budget holds"
                " with a batch of bCap=%lld, and the mark knobs stay at the runtime defaults\n",
                (long long)cal->bCap);
    if (res->status == CONTRACT_INFEASIBLE) {
        char msg[EXTC_CONTRACT_WHY], note[EXTC_CONTRACT_WHY];
        contractDiagnostic(spec, cal, res, msg, sizeof msg, note, sizeof note);
        fprintf(stderr, "extc: %s\n", msg);
        fprintf(stderr, "extc: %s\n", note);
    }
}
