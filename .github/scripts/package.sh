#!/usr/bin/env bash
# Run from a clean checkout. This script never tags or publishes a release.
set -euo pipefail
version=$(cat VERSION)
name="extC-$version"
target="$name-linux-x86_64"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

make dist
tar -xzf "dist/$name.tar.gz" -C "$work"
src="$work/$name"
prefix="$work/$target"
make -C "$src" -j4
make -C "$src" check
make -C "$src" install PREFIX="$prefix"
cp "$src"/{LICENSE,NOTICE,VERSION} "$prefix/"
tar -C "$work" -czf "dist/$target.tar.gz" "$target"

mkdir "$work/unpacked"
tar -xzf "dist/$target.tar.gz" -C "$work/unpacked"
bash .github/scripts/verify-install.sh "$work/unpacked/$target"
git rev-parse HEAD > dist/REVISION
(
    cd dist
    sha256sum "$name.tar.gz" "$target.tar.gz" REVISION > SHA256SUMS
    sha256sum --check SHA256SUMS
)
