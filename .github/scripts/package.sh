#!/usr/bin/env bash
# Run from a clean checkout. This script never tags or publishes a release.
set -euo pipefail
version=$(cat VERSION)
name="extC-$version"
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64) target="$name-linux-x86_64" ;;
    Darwin-arm64) target="$name-macos-arm64" ;;
    Darwin-x86_64) target="$name-macos-x86_64" ;;
    *) echo "Unsupported release host" >&2; exit 1 ;;
esac
if command -v sha256sum >/dev/null; then
    digest=(sha256sum)
else
    digest=(shasum -a 256)
fi
export COPYFILE_DISABLE=1
unset EXTC_STD EXTC_BACKEND EXTC_FORGE EXTC_RUN_DIR
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

make dist
tar -xzf "dist/$name.tar.gz" -C "$work"
src="$work/$name"
prefix="$work/$target"
make -C "$src" -j4
make -C "$src" check
python3 "$src/tools/check_bootstrap.py"
make -C "$src" install PREFIX="$prefix"
cp "$src"/{LICENSE,NOTICE,VERSION} "$prefix/"
tar -C "$work" -czf "dist/$target.tar.gz" "$target"

mkdir "$work/unpacked"
tar -xzf "dist/$target.tar.gz" -C "$work/unpacked"
bash .github/scripts/verify-install.sh "$work/unpacked/$target"
git rev-parse HEAD > dist/REVISION
(
    cd dist
    "${digest[@]}" "$name.tar.gz" "$target.tar.gz" REVISION > SHA256SUMS
    "${digest[@]}" --check SHA256SUMS
)
