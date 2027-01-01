#!/usr/bin/env bash
# Run outside the source checkout. The installed driver must find its own stdlib.
set -euo pipefail
prefix=$(cd "$1" && pwd)
version=$(cat VERSION)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
unset EXTC_STD EXTC_BACKEND EXTC_FORGE EXTC_RUN_DIR
cat > main.extc <<'PROGRAM'
use std::console::{println}

fn main() {
    println("installed ok")
}
PROGRAM
"$prefix/bin/extc" --version > version.txt
cat version.txt
grep -Fxq "extc $version" version.txt
"$prefix/bin/extc" run main.extc > actual.txt
printf 'installed ok\n' > expected.txt
diff -u expected.txt actual.txt

"$prefix/bin/extc.forge/native" -V | grep -Fx "forge $version"
"$prefix/bin/extc" new --bare app
cp main.extc app/src/main.extc
cd app
"$prefix/bin/extc" build
"$prefix/bin/extc" run --locked --offline > output.txt
diff -u ../expected.txt output.txt
