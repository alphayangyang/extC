#ifndef EXTC_LITERAL_H
#define EXTC_LITERAL_H

#include <stdint.h>
#include <stdbool.h>

/** @brief An integer is exact in a binary floating-point format if every
 * bit below its precision is zero. The exponent range of f32 and f64
 * covers all u64 magnitudes. Do not round through the host float type. */
static inline bool literalExactFloat(uint64_t magnitude, int precision) {
    while (magnitude >> precision) {
        if (magnitude & 1) return false;
        magnitude >>= 1;
    }
    return true;
}

#endif
