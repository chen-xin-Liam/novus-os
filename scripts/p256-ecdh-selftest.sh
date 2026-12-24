#!/usr/bin/env bash
# Host regression for the P-256 ECDHE primitives (see p256-ecdh-selftest.c).
#
# The kernel side is compared against a pure-Python P-256 written from the
# standard curve parameters, so the check does not share arithmetic with the C
# implementation it is testing: a bug in the field or the ladder shows up as a
# mismatch, not as two equal wrong answers.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
PYTHON="${PYTHON:-python3}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/p256-ecdh-selftest.c -o build/tests/p256-ecdh-selftest

DA=$("$PYTHON" - <<'EOF'
import secrets
p = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
print('%064x' % (secrets.randbelow(p - 1) + 1))
EOF
)
DB=$("$PYTHON" - <<'EOF'
import secrets
p = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
print('%064x' % (secrets.randbelow(p - 1) + 1))
EOF
)

ACTUAL=$(build/tests/p256-ecdh-selftest "$DA" "$DB")
EXPECTED=$("$PYTHON" - "$DA" "$DB" <<'EOF'
import sys

P = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
A = P - 3
B = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b
GX = 0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296
GY = 0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5


def inv(x, m):
    return pow(x, m - 2, m)


def add(p1, p2):
    if p1 is None:
        return p2
    if p2 is None:
        return p1
    x1, y1 = p1
    x2, y2 = p2
    if x1 == x2 and (y1 + y2) % P == 0:
        return None
    if p1 == p2:
        lam = (3 * x1 * x1 + A) * inv(2 * y1, P) % P
    else:
        lam = (y2 - y1) * inv(x2 - x1, P) % P
    x3 = (lam * lam - x1 - x2) % P
    return (x3, (lam * (x1 - x3) - y1) % P)


def mul(k, pt):
    r = None
    while k:
        if k & 1:
            r = add(r, pt)
        pt = add(pt, pt)
        k >>= 1
    return r


def hx(v):
    return '%064x' % v


da = int(sys.argv[1], 16)
db = int(sys.argv[2], 16)
qa = mul(da, (GX, GY))
qb = mul(db, (GX, GY))
# dA*QB and dB*QA are the same point: dA*dB*G. Its x coordinate is the
# pre-master secret RFC 8422 uses.
z = mul(da, qb)[0]
for v in (qa[0], qa[1], qb[0], qb[1], z, z):
    print(hx(v))
EOF
)

CHECKS=0
FAILS=0
check() { # name actual expected
    CHECKS=$((CHECKS + 1))
    if [ "$2" = "$3" ]; then
        return 0
    fi
    FAILS=$((FAILS + 1))
    echo "FAIL $1"
    echo "  got      $2"
    echo "  expected $3"
}

check "pubkey A x" "$(sed -n 1p <<<"$ACTUAL")" "$(sed -n 1p <<<"$EXPECTED")"
check "pubkey A y" "$(sed -n 2p <<<"$ACTUAL")" "$(sed -n 2p <<<"$EXPECTED")"
check "pubkey B x" "$(sed -n 3p <<<"$ACTUAL")" "$(sed -n 3p <<<"$EXPECTED")"
check "pubkey B y" "$(sed -n 4p <<<"$ACTUAL")" "$(sed -n 4p <<<"$EXPECTED")"
check "shared secret A side" "$(sed -n 5p <<<"$ACTUAL")" "$(sed -n 5p <<<"$EXPECTED")"
check "shared secret B side" "$(sed -n 6p <<<"$ACTUAL")" "$(sed -n 6p <<<"$EXPECTED")"
check "both sides agree" "$(sed -n 5p <<<"$ACTUAL")" "$(sed -n 6p <<<"$ACTUAL")"

# The identity scalar must map to the generator, and 0/>=n must be refused.
check "d=1 is the generator" \
    "$(build/tests/p256-ecdh-selftest \
        0000000000000000000000000000000000000000000000000000000000000001 \
        0000000000000000000000000000000000000000000000000000000000000002 | sed -n 1p)" \
    "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296"

if build/tests/p256-ecdh-selftest \
      0000000000000000000000000000000000000000000000000000000000000000 \
      0000000000000000000000000000000000000000000000000000000000000002 >/dev/null 2>&1; then
    CHECKS=$((CHECKS + 1))
    FAILS=$((FAILS + 1))
    echo "FAIL zero scalar accepted"
else
    CHECKS=$((CHECKS + 1))
fi

echo "[P256-ECDH-TEST] $CHECKS checks, $FAILS failures"
[ "$FAILS" -eq 0 ]
