#!/usr/bin/env bash
# Install only for the current user, or into an explicit extension directory.
set -eu
src="$(cd "$(dirname "$0")/vscode-extc" && pwd)"
base="${1:-$HOME/.vscode/extensions}"
dest="$base/extc.extc-lsp-0.1.0"
mkdir -p "$dest"
cp -R "$src/." "$dest/"
printf 'Installed in %s. Reload the VS Code window.\n' "$dest"
