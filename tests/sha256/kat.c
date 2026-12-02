/* Known-answer tests for src/base/sha256.c: the published FIPS 180-4 vectors. */
#include "sha256.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

static void expect(const char *what, const char *input, size_t n, const char *want) {
    Sha256 s;
    unsigned char d[32];
    char hex[65];
    sha256Init(&s);
    sha256Update(&s, input, n);
    sha256Final(&s, d);
    sha256Hex(d, hex);
    checks++;
    if (strcmp(hex, want) != 0) {
        failures++;
        printf("FAIL %s: got %s\n", what, hex);
    }
}

int main(void) {
    expect("empty", "", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    expect("abc", "abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    expect("two blocks",
           "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
           56, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    /* The padding edge: 55 bytes leaves one byte for 0x80, 56 needs a whole extra block. */
    expect("55 bytes",
           "0123456789012345678901234567890123456789012345678901234", 55,
           "f34d5a0f80c0cbf84c8c0b90218c22637abd199965249da736a20143c8c9c9d9");
    expect("56 bytes",
           "01234567890123456789012345678901234567890123456789012345", 56,
           "83aa034bda83e458a0dc9cbce0d4e354716aa0ff770ed37ac0ed2b292052e4af");
    {
        /* One million bytes: exercises the block loop, not the padding. */

        Sha256 s;
        unsigned char d[32];
        char hex[65];
        char chunk[1000];
        memset(chunk, 'a', sizeof chunk);
        sha256Init(&s);
        for (int i = 0; i < 1000; i++) sha256Update(&s, chunk, sizeof chunk);
        sha256Final(&s, d);
        sha256Hex(d, hex);
        checks++;
        if (strcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0") != 0) {
            failures++;
            printf("FAIL million a: got %s\n", hex);
        }
    }
    printf("%d vectors, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
