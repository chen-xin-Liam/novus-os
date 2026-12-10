#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="${1:-$ROOT/out/novusd}"
SRC="${NOVUS_DROPPED_EICAR:-${TMPDIR:-/tmp}/codebuddy-dropped-files/eicar.com}"
HASH="275a021bbfb6489e54d471899f7db9d1663fc695ec2fe2a2c4538aabf651fd0f"
WORK="/tmp/nd_dropped_flow_$$"

if [ ! -f "$SRC" ]; then
  echo "SKIP: dropped EICAR sample not found (set NOVUS_DROPPED_EICAR)"
  exit 0
fi

mkdir -p "$WORK"
cp "$SRC" "$WORK/eicar.com"
rm -f /var/lib/novus/sigdb.bin 2>/dev/null || true

"$BIN" scan "$WORK" --quarantine | tee "$WORK/report.txt"
grep -q 'MALICIOUS' "$WORK/report.txt"
test ! -e "$WORK/eicar.com" || { echo "FAIL: detected file was not removed"; exit 1; }

"$BIN" quarantine list | grep -q "$HASH"
"$BIN" quarantine restore "$HASH"
test -f "$WORK/eicar.com" || { echo "FAIL: restore did not recreate the file"; exit 1; }

"$BIN" scan "$WORK" --quarantine >/dev/null
"$BIN" quarantine delete "$HASH"
test ! -e "$WORK/eicar.com" || { echo "FAIL: deleted file still present"; exit 1; }

rm -rf "$WORK"
echo "OK: dropped EICAR found, deleted, restored and deleted again"
