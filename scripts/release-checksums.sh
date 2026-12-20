#!/usr/bin/env bash
#
# release-checksums.sh — write (or verify) the SHA-256 manifest for the
# release artifacts in the output directory.
#
#   scripts/release-checksums.sh              write out/SHA256SUMS
#   scripts/release-checksums.sh --check      verify out/SHA256SUMS
#   scripts/release-checksums.sh --check DIR  verify DIR/SHA256SUMS
#
# Why a script instead of `sha256sum out/* > out/SHA256SUMS`:
#
#   * Only the artifacts that a release actually ships belong in the manifest.
#     `out/` also holds scratch images from earlier test runs (w11-aa.img,
#     t1-1901.img, ...); a glob would ship checksums for files nobody can
#     download, and `sha256sum -c` would then fail on every clean checkout.
#   * The manifest has to be reproducible byte for byte: sorted by file name,
#     lower-case hex, two spaces, base name only (so it verifies from inside
#     the download directory, which is where a user unpacks it).
#   * The hash is computed by python3 instead of the `sha256sum` binary: a base
#     MSYS2 install on Windows has no coreutils, and the build already requires
#     python3 for scripts/ci_host.py. One tool, already a dependency, instead
#     of one more thing to install.
#
# Exit status: 0 = manifest written / all files match, 1 = mismatch or a
# missing file, 2 = a required tool or the output directory is missing.

set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)

CHECK=0
OUT_DIR=""
for arg in "$@"; do
  case "$arg" in
    --check) CHECK=1 ;;
    -h|--help)
      sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    -*)
      echo "release-checksums: unknown option '$arg'" >&2
      exit 2
      ;;
    *) OUT_DIR="$arg" ;;
  esac
done

[ -n "$OUT_DIR" ] || OUT_DIR="$ROOT/out"

if [ ! -d "$OUT_DIR" ]; then
  echo "release-checksums: no such directory: $OUT_DIR" >&2
  exit 2
fi

command -v python3 >/dev/null 2>&1 || {
  echo "release-checksums: python3 not found in PATH" >&2
  exit 2
}

# The shipped artifacts, in the names the Makefile produces. Files that this
# build did not produce are skipped and named on stderr, so a partial build
# cannot silently ship a manifest that claims to cover it.
ARTIFACTS="
novus-live.iso
novus-live-1.6.0.iso
novus-desktop.img
novus-desktop-1.6.0.img
novus.img
esp-tpl.img
NOVUS.EFI
RELEASE
"

if [ "$CHECK" -eq 1 ]; then
  MANIFEST="$OUT_DIR/SHA256SUMS"
  if [ ! -f "$MANIFEST" ]; then
    echo "release-checksums: no manifest at $MANIFEST (run without --check first)" >&2
    exit 2
  fi
  python3 - "$OUT_DIR" "$MANIFEST" <<'PY'
import hashlib
import os
import sys

out_dir, manifest = sys.argv[1], sys.argv[2]
bad = 0
checked = 0
for line in open(manifest, "r", encoding="utf-8"):
    line = line.strip()
    if not line:
        continue
    hexdigest, _, name = line.partition("  ")
    path = os.path.join(out_dir, name)
    if not os.path.isfile(path):
        print("MISSING  %s" % name)
        bad += 1
        continue
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    got = h.hexdigest()
    if got != hexdigest:
        print("FAILED   %s" % name)
        bad += 1
    else:
        print("OK       %s" % name)
    checked += 1
print("%d checked, %d failed" % (checked, bad))
sys.exit(1 if bad else 0)
PY
  rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "release-checksums: $OUT_DIR/SHA256SUMS verified"
  else
    echo "release-checksums: verification FAILED for $OUT_DIR/SHA256SUMS" >&2
  fi
  exit "$rc"
fi

python3 - "$OUT_DIR" "$ARTIFACTS" <<'PY'
import hashlib
import os
import sys

out_dir = sys.argv[1]
names = [n for n in sys.argv[2].split() if n]
rows = []
for name in names:
    path = os.path.join(out_dir, name)
    if not os.path.isfile(path):
        sys.stderr.write("release-checksums: skip %s (not built)\n" % name)
        continue
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    rows.append((name, h.hexdigest(), os.path.getsize(path)))

if not rows:
    sys.stderr.write("release-checksums: nothing to checksum in %s\n" % out_dir)
    sys.exit(2)

rows.sort()
manifest = os.path.join(out_dir, "SHA256SUMS")
with open(manifest, "w", encoding="utf-8", newline="\n") as f:
    for name, digest, _size in rows:
        f.write("%s  %s\n" % (digest, name))

for name, digest, size in rows:
    print("%s  %s  (%d bytes)" % (digest, name, size))
print("%d file(s) -> %s" % (len(rows), manifest))
PY
