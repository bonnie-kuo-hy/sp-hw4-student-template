#!/bin/sh
# Compatibility entry point for the temporary basic output suite.
set -eu
exec python3 "$(dirname -- "$0")/run_basic.py" "$@"
