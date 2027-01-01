#!/usr/bin/env bash
# Host regression for drivers/net/net_http3.c (HTTP/3 over QUIC v1).
#
# Always runs the offline QPACK/Huffman/synthesis unit tests. When python3
# with aioquic and openssl are available it also generates a throwaway CA and
# runs real QUIC connections against scripts/http3-selftest-server.py:
# AES-128-GCM (RFC 9001 initial + TLS AES-128 suites), ChaCha20-Poly1305,
# large DATA, redirects and request cookies.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
OUT="build/tests"
mkdir -p "$OUT"

"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 \
    -Iarch/x86_64/include -Iinclude -Ikernel -Idrivers/net \
    -Isecurity/tls -Isecurity/novu -Ilib -Ifs \
    -O2 -fno-pie -no-pie -Wall -Wextra -Werror \
    scripts/http3-selftest.c \
    security/tls/aes.c security/tls/asn1.c security/tls/chacha20poly1305.c \
    security/tls/chain.c security/tls/csprng.c security/tls/gcm.c \
    security/tls/hkdf.c security/tls/hmac.c security/tls/p256.c \
    security/tls/p384.c security/tls/rsa.c security/tls/sha512.c \
    security/tls/tls13_keys.c security/tls/x25519.c security/tls/x509.c \
    tools/tlstest/sha256.c \
    -o "$OUT/http3-selftest"

"$OUT/http3-selftest"

if ! command -v openssl >/dev/null 2>&1 || \
   ! python3 -c "import aioquic" >/dev/null 2>&1; then
    echo "http3-selftest: aioquic or openssl unavailable, E2E skipped"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"; [ -n "${SRV_PID:-}" ] && kill "$SRV_PID" 2>/dev/null || true' EXIT

cat > "$TMP/ca.cnf" <<'CNF'
[req]
distinguished_name=dn
x509_extensions=v3_ca
prompt=no
[dn]
CN=Novus H3 Test Root
[v3_ca]
basicConstraints=critical,CA:TRUE
keyUsage=critical,keyCertSign,cRLSign
subjectKeyIdentifier=hash
CNF
cat > "$TMP/srv.cnf" <<'CNF'
[req]
distinguished_name=dn
req_extensions=v3_req
prompt=no
[dn]
CN=localhost
[v3_req]
basicConstraints=CA:FALSE
keyUsage=digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
subjectAltName=DNS:localhost,IP:127.0.0.1
CNF
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/root.key" \
    -out "$TMP/root.crt" -days 30 -config "$TMP/ca.cnf" >/dev/null 2>&1
openssl x509 -in "$TMP/root.crt" -outform DER -out "$TMP/root.der"
openssl req -newkey rsa:2048 -nodes -keyout "$TMP/srv.key" \
    -out "$TMP/srv.csr" -config "$TMP/srv.cnf" >/dev/null 2>&1
openssl x509 -req -in "$TMP/srv.csr" -CA "$TMP/root.crt" \
    -CAkey "$TMP/root.key" -CAcreateserial -out "$TMP/srv.crt" \
    -days 30 -extensions v3_req -extfile "$TMP/srv.cnf" >/dev/null 2>&1

PORT="$(python3 - <<'PY'
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
)"

python3 scripts/http3-selftest-server.py "$PORT" "$TMP/srv.crt" "$TMP/srv.key" \
    >"$TMP/srv.out" 2>"$TMP/srv.err" &
SRV_PID=$!
sleep 0.7

"$OUT/http3-selftest" "$PORT" "$TMP/root.der" localhost / "sid=42"
"$OUT/http3-selftest" "$PORT" "$TMP/root.der" localhost /big ""
"$OUT/http3-selftest" "$PORT" "$TMP/root.der" localhost /redirect ""

kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
SRV_PID=

H3_CIPHER=chacha python3 scripts/http3-selftest-server.py "$PORT" \
    "$TMP/srv.crt" "$TMP/srv.key" >"$TMP/srv2.out" 2>"$TMP/srv2.err" &
SRV_PID=$!
sleep 0.7
"$OUT/http3-selftest" "$PORT" "$TMP/root.der" localhost / "sid=42"
kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
SRV_PID=
echo "http3-selftest: E2E OK"
