#!/bin/sh
# SHA-256 known-answer tests: the cache keys and the file-read digests both rest on it,
# so the digests are pinned to the published FIPS 180-4 vectors.
set -u
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
CC=${CC:-cc}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if ! $CC -std=c11 -O2 -Wall -Wextra -Werror -I"$root/src/base" -o "$tmp/kat" \
        "$root/src/base/sha256.c" "$here/kat.c"; then
    echo "  FAIL sha256: the test program does not compile"
    exit 1
fi
if ! out=$("$tmp/kat"); then
    echo "  FAIL sha256: $out"
    exit 1
fi
echo "  ok sha256: $out"
