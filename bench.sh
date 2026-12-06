#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
python3 "$ROOT/bench_runner.py" --depth "${1:-6}" --threads "${2:-1}" --mode "${3:-HCE}"
