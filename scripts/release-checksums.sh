#!/usr/bin/env bash
# Keep the documented MSYS2 / Linux entry point. Both the standalone command
# and the candidate packager use the same file selection and manifest format.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
if ! command -v python3 >/dev/null 2>&1; then
  echo "release-checksums: python3 not found in PATH" >&2
  exit 2
fi
exec python3 "$ROOT/scripts/release_checksums.py" "$@"
