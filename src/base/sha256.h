/* sha256.h -- SHA-256 for the build-time evaluation cache.
 *
 * The cache is keyed by a digest of the runner program, and, once the evaluator can read
 * files, by the digest of each file it read. Both are hashes of bytes the compiler holds
 * anyway, so this is a streaming SHA-256 with no allocation and no I/O: the driver feeds
 * it a buffer or a file it just read.
 *
 * The implementation is plain FIPS 180-4; tests/sha256/ pins the published vectors.
 */
#ifndef EXTC_SHA256_H
#define EXTC_SHA256_H

#include <stddef.h>
#include <stdint.h>

/** @brief Streaming SHA-256 state: chaining value, bit count, and the partial block. */
typedef struct {
    uint32_t h[8];          /**< The chaining value. */
    uint64_t bits;          /**< Total length in bits, for the padding. */
    unsigned char buf[64];  /**< Bytes of the block being filled. */
    size_t n;               /**< How many bytes of `buf` are used. */
} Sha256;

/**
 * @brief Start a digest.
 *
 * @param s  State to initialise.
 */
void sha256Init(Sha256 *s);

/**
 * @brief Add bytes to the digest.
 *
 * @param s     State.
 * @param data  Bytes to add; NULL with `n` zero is accepted.
 * @param n     Byte count.
 */
void sha256Update(Sha256 *s, const void *data, size_t n);

/**
 * @brief Finish the digest.
 *
 * @param s    State; it must not be used again afterwards.
 * @param out  Receives the 32 digest bytes.
 */
void sha256Final(Sha256 *s, unsigned char out[32]);

/**
 * @brief Write a digest as 64 lowercase hexadecimal characters plus a NUL.
 *
 * @param digest  The 32 digest bytes.
 * @param out     Receives 65 bytes.
 */
void sha256Hex(const unsigned char digest[32], char out[65]);

#endif /* EXTC_SHA256_H */
