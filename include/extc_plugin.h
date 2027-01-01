#ifndef EXTC_PLUGIN_H
#define EXTC_PLUGIN_H

/* extC plugin ABI v1. Use the host's default C ABI, calling convention and
 * integer widths. Supply all five symbols. No exceptions, long jumps, retained
 * callbacks or deferred work across this synchronous boundary. */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Metadata crosses the ABI in uint64_t values, independent of C record tags,
 * alignment, object layout and byte order. Providers must keep it immutable.
 *
 * Header bits [0,8) ABI=1, [8,16) slots>=5, [16,24) flags=0,
 * [24,32) descriptor bytes=72, [32,64) type count in 1..65536.
 *
 * Each descriptor has nine words. Word 0 stores the nonzero revision in
 * the low 32 bits and name length (1..64) in the high 32 bits. Words 1..8
 * store eight bytes each, first byte in the least significant position.
 * Names use ASCII 33..126, strictly increasing by bytes. Zero-fill unused
 * bytes. Indices start at zero and are local to a loaded library. */
uint64_t extc_plugin_v1_header(void);
uint64_t extc_plugin_v1_type_word(uint32_t index, uint32_t part);

/* Optional helpers for C providers. */
static inline uint64_t extc_plugin_header(uint32_t count) {
    return UINT64_C(1) | (UINT64_C(5) << 8) | (UINT64_C(72) << 24) | ((uint64_t)count << 32);
}

static inline uint64_t extc_plugin_word(uint32_t revision, const char *name,
                                         uint32_t length, uint32_t part) {
    if (!part) return (uint64_t)revision | ((uint64_t)length << 32);
    if (!name || part > 8 || length > 64) return 0;
    uint32_t start = (part - 1) * 8;
    uint64_t word = 0;
    for (uint32_t i = 0; i < 8 && start + i < length; ++i)
        word |= (uint64_t)(uint8_t)name[start + i] << (8 * i);
    return word;
}

/* The producer owns its private state. A zero token indicates failure. */
uint64_t extc_plugin_v1_create(uint32_t index);

/* Buffers are borrowed for this call, may overlap and can be null for an
 * empty range. Write at most capacity bytes. Return the length or a negative
 * provider error. The type name and revision determine the message protocol. */
int64_t extc_plugin_v1_invoke(uint64_t token, uint32_t method,
                              const uint8_t *request, int64_t length,
                              uint8_t *response, int64_t capacity);

/* Zero consumes the token. Failure must leave it valid and retryable. */
int32_t extc_plugin_v1_destroy(uint64_t token);

#ifdef __cplusplus
}
#endif
#endif
