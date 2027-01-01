/* Immediate scalar output. The caller owns the scratch array. This type
 * never enters the user ABI, the managed heap or the set of MIR values. */
typedef struct { const uint8_t *data; int len; } ExtcDisplay;

/* The compiler embeds this header in the translation unit. A program
 * can use just one formatter, even with unused-function errors enabled. */
#if defined(__clang__) || defined(__GNUC__)
#define EXTC_DISPLAY_INLINE static inline __attribute__((unused))
#else
#define EXTC_DISPLAY_INLINE static inline
#endif

EXTC_DISPLAY_INLINE ExtcDisplay extc_display_bool(bool v) {
    return (ExtcDisplay){(const uint8_t *)(v ? "true" : "false"), v ? 4 : 5};
}

/* At most 20 decimal digits and one sign. Use unsigned magnitude so the
 * minimum signed word works without an overflowing signed negation. */
EXTC_DISPLAY_INLINE ExtcDisplay extc_display_decimal(char *scratch, uint64_t v, bool negative) {
    char *end = scratch + 21, *p = end;
    do {
        *--p = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    if (negative) *--p = '-';
    return (ExtcDisplay){(const uint8_t *)p, (int)(end - p)};
}

EXTC_DISPLAY_INLINE ExtcDisplay extc_display_i64(char *scratch, int64_t v) {
    return extc_display_decimal(scratch, v < 0 ? 0 - (uint64_t)v : (uint64_t)v, v < 0);
}

EXTC_DISPLAY_INLINE ExtcDisplay extc_display_u64(char *scratch, uint64_t v) {
    return extc_display_decimal(scratch, v, false);
}

#ifdef EXTC_DISPLAY_FLOAT
EXTC_DISPLAY_INLINE int64_t extc_format_f64(uint8_t *dst, int64_t capacity, double v) {
    if (capacity <= 0) return -1;
    int n = snprintf((char *)dst, (size_t)capacity, "%g", v);
    return n >= 0 && n < capacity ? n : -1;
}

EXTC_DISPLAY_INLINE ExtcDisplay extc_display_f64(char *scratch, double v) {
    int n = (int)extc_format_f64((uint8_t *)scratch, 64, v);
    return (ExtcDisplay){(const uint8_t *)scratch, n};
}
#endif

#undef EXTC_DISPLAY_INLINE
