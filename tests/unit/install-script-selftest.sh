#!/usr/bin/env bash
# Host-side installer script checks: help/list, dry-run, refusal paths,
# legacy env form, raw write + SHA-256 read-back verification.
set -eu

cd "$(dirname "$0")/../.."

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
SRC="$TMP/source.img"
dd if=/dev/zero of="$SRC" bs=1048576 count=2 status=none >/dev/null 2>&1
printf 'novus-install-test-header' | dd of="$SRC" conv=notrunc status=none >/dev/null 2>&1

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

# 1. --help and --list must not need a device.
scripts/install.sh --help >"$TMP/help.out" || fail "--help exited non-zero"
grep -q -- '--device' "$TMP/help.out" || fail "--help missing --device"
scripts/install.sh --list >"$TMP/list.out" || fail "--list exited non-zero"
grep -q 'built installation images' "$TMP/list.out" || fail "--list missing images section"

# 2. dry-run validates and creates nothing.
scripts/install.sh --image "$SRC" --device "$TMP/dry.img" --size-mb 3 --dry-run \
    >"$TMP/dry.out" || fail "dry-run failed"
grep -q 'dry run: nothing was written' "$TMP/dry.out" || fail "dry-run message missing"
[ ! -e "$TMP/dry.img" ] || fail "dry-run created the target file"

# 3. same-file and too-small targets are refused.
scripts/install.sh --image "$SRC" --device "$SRC" --dry-run >"$TMP/same.out" 2>&1 && \
    fail "same-file target was accepted"
grep -q 'same file' "$TMP/same.out" || fail "same-file refusal message missing"

scripts/install.sh --image "$SRC" --device "$TMP/small.img" --size-mb 1 --dry-run \
    >"$TMP/small.out" 2>&1 && fail "too-small new target was accepted"
grep -q 'smaller than' "$TMP/small.out" || fail "too-small refusal message missing"

dd if=/dev/zero of="$TMP/existing-small.img" bs=1048576 count=1 status=none >/dev/null 2>&1
scripts/install.sh --image "$SRC" --device "$TMP/existing-small.img" --dry-run \
    >"$TMP/existing.out" 2>&1 && fail "too-small existing file was accepted"
grep -q 'smaller than' "$TMP/existing.out" || fail "existing-small refusal message missing"

# 4. legacy env/positional form and actual write with --verify.
DEVICE="$TMP/legacy.img" SIZE_MB=3 IMAGE="$SRC" scripts/install.sh --dry-run \
    >"$TMP/legacy.out" || fail "legacy env form dry-run failed"
grep -q 'new file' "$TMP/legacy.out" || fail "legacy env form did not plan new file"

scripts/install.sh --image "$SRC" --device "$TMP/written.img" --size-mb 3 --verify \
    >"$TMP/write.out" || fail "write + verify failed"
grep -q 'verify OK: sha256' "$TMP/write.out" || fail "verify OK line missing"
[ "$(stat -c %s "$TMP/written.img")" -eq 3145728 ] || fail "new target size wrong"
head -c 2097152 "$SRC" >"$TMP/src.prefix"
head -c 2097152 "$TMP/written.img" >"$TMP/dst.prefix"
cmp -s "$TMP/src.prefix" "$TMP/dst.prefix" || fail "written bytes differ from source"

# Legacy positional assignment form still reaches the same dry-run path.
scripts/install.sh "DEVICE=$TMP/pos.img" "SIZE_MB=3" "IMAGE=$SRC" --dry-run \
    >"$TMP/pos.out" || fail "positional VAR=VALUE form failed"
grep -q 'new file' "$TMP/pos.out" || fail "positional form did not plan new file"

echo "PASS: install-script-selftest"
