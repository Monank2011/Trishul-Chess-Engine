#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
JOBS="${JOBS:-2}"
ARCHFLAGS="${ARCHFLAGS:--march=native}"
make -C "$ROOT/Trishul/src" clean
make -C "$ROOT/Trishul/src" -j"$JOBS" GUI=1 ARCHFLAGS="$ARCHFLAGS"
printf '\nBuild complete: %s\n' "$ROOT/Trishul/src/trishul"
