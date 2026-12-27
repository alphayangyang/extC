/* Native stdout provider for std::sys::io and builtin printing. Embedded
 * only for programs using stdout. A task drains its own bytes on exit. */
#include <string.h>

static _Thread_local uint8_t extc_cout_buf[32768];
static _Thread_local int64_t extc_cout_len;

static inline void extc_cout_flush(void) {
    if (!extc_cout_len) return;
    fwrite(extc_cout_buf, 1, (size_t)extc_cout_len, stdout);
    extc_cout_len = 0;
    fflush(stdout);
}

static inline void extc_cout_put(const uint8_t *p, int64_t n) {
    const int64_t capacity = (int64_t)sizeof extc_cout_buf;
    if (n <= 0) return;
    if (n >= capacity) {
        extc_cout_flush();
        fwrite(p, 1, (size_t)n, stdout);
        fflush(stdout);
        return;
    }
    if (extc_cout_len > capacity - n) extc_cout_flush();
    memcpy(extc_cout_buf + extc_cout_len, p, (size_t)n);
    extc_cout_len += n;
}

#ifdef EXTC_COUT_F64
static inline void extc_cout_f64(double v) {
    char b[32];
    int n = snprintf(b, sizeof b, "%g", v);
    if (n > 0 && (size_t)n < sizeof b) extc_cout_put((const uint8_t *)b, n);
}
#endif
