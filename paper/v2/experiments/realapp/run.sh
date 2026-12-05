#!/bin/sh
# Reproduce data/realapp.tsv; see run.py for what it asserts.
set -eu
exec python3 "$(dirname "$0")/run.py" "$@"
