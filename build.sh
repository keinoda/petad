#!/bin/bash
# Developer build only. Never select a production path by default.
set -euo pipefail
cd "$(dirname "$0")"
if [ "$#" -ne 0 ]; then
  echo 'Usage: bash build.sh (for custom output use build_dev.sh OUT.exe)' >&2
  exit 2
fi
export DEFAULT_SOLVER=Checked
exec bash ./build_dev.sh build/petad_checked.exe
