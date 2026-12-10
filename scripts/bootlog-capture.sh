#!/usr/bin/env bash
# Capture the first Android boot available over ADB.
set -euo pipefail
collector="$(dirname -- "$BASH_SOURCE")/capture-boot.py"
if [[ "$OSTYPE" == msys* || "$OSTYPE" == cygwin* ]]; then
    if command -v py >/dev/null 2>&1; then
        exec py -3 "$collector" "$@"
    fi
    exec python "$collector" "$@"
fi
exec python3 "$collector" "$@"
