#!/usr/bin/env bash
# Run outside the source checkout. The installed driver must find its own stdlib.
set -euo pipefail
prefix=$(cd "$1" && pwd)
version=$(cat VERSION)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
unset EXTC_STD EXTC_BACKEND
cat > main.extc <<'PROGRAM'
use std::io

fn main() {
    io::println("installed ok")
}
PROGRAM
"$prefix/bin/extc" --version > version.txt
cat version.txt
grep -Fxq "extc $version" version.txt
"$prefix/bin/extc" run main.extc > actual.txt
printf 'installed ok\n' > expected.txt
diff -u expected.txt actual.txt
