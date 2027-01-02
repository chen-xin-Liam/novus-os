#!/usr/bin/env bash
# Host end-to-end test for the built-in Novus OS SSH server transport.
#
# Compiles security/ssh/ssh_server.c with scripts/ssh-selftest.c, starts
# the harness on 127.0.0.1, and drives it with the system OpenSSH client
# (ssh.exe on Windows/MSYS2, ssh on Linux) using a real Ed25519 key.
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
HOSTCC="${HOSTCC:-gcc}"
TMP="$ROOT/build/tests/ssh-selftest"
rm -rf "$TMP"
mkdir -p "$TMP"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) WIN=1 ;;
    *) WIN=0 ;;
esac

if [ "$WIN" = 1 ]; then
    EXE=".exe"
    RUST_LIB="$ROOT/build/rust-host/x86_64-pc-windows-gnu/release/libnovuslib_rs.a"
    LIBS=(-lws2_32)
    SSH_BIN="${SSH_BIN:-/c/Windows/System32/OpenSSH/ssh.exe}"
    KEYGEN_BIN="${KEYGEN_BIN:-/c/Windows/System32/OpenSSH/ssh-keygen.exe}"
    if [ ! -x "$SSH_BIN" ]; then SSH_BIN="$(command -v ssh)"; fi
    if [ ! -x "$KEYGEN_BIN" ]; then KEYGEN_BIN="$(command -v ssh-keygen)"; fi
else
    EXE=""
    RUST_LIB="$ROOT/build/rust-host/release/libnovuslib_rs.a"
    LIBS=()
    SSH_BIN="${SSH_BIN:-ssh}"
    KEYGEN_BIN="${KEYGEN_BIN:-ssh-keygen}"
fi

if [ ! -f "$RUST_LIB" ]; then
    echo "missing $RUST_LIB" >&2
    echo "build it with: (cd lib/novuslib-rs && CARGO_TARGET_DIR=\$PWD/../../build/rust-host cargo build --release --target x86_64-pc-windows-gnu)" >&2
    exit 1
fi

winpath() {
    if [ "$WIN" = 1 ] && command -v cygpath >/dev/null 2>&1; then
        cygpath -w "$1"
    else
        printf '%s' "$1"
    fi
}

BIN="$ROOT/build/tests/ssh-selftest$EXE"
"$HOSTCC" -std=c11 -O2 -Wall -Wextra -Werror -DNOVUS_HOSTED_BUILD=1 \
    -Iarch/x86_64/include -Iinclude -Isecurity/ssh -Isecurity/tls -Ilib \
    scripts/ssh-selftest.c security/ssh/ssh_server.c \
    security/tls/x25519.c security/tls/aes.c \
    "$RUST_LIB" "${LIBS[@]}" -o "$BIN"

KEY="$TMP/id_ed25519"
"$KEYGEN_BIN" -t ed25519 -f "$(winpath "$KEY")" -N "" -q -C novus-ssh-selftest
if [ "$WIN" = 1 ]; then
    icacls.exe "$(winpath "$KEY")" /inheritance:r /grant:r "$(whoami):(F)" >/dev/null
fi
KNOWN="$TMP/known_hosts"
KEY_ARG="$(winpath "$KEY")"
KNOWN_ARG="$(winpath "$KNOWN")"

run_server() {
    local tag="$1"
    rm -f "$TMP/$tag.port" "$TMP/$tag.log" "$TMP/$tag.err"
    "$BIN" --port 0 --port-file "$(winpath "$TMP/$tag.port")" \
        --auth-pub "$(winpath "$KEY.pub")" --max-conns 1 \
        >"$TMP/$tag.log" 2>"$TMP/$tag.err" &
    SERVER_PID=$!
    local i
    for i in $(seq 1 100); do
        if [ -s "$TMP/$tag.port" ]; then break; fi
        sleep 0.05
    done
    if [ ! -s "$TMP/$tag.port" ]; then
        echo "SSH harness did not start ($tag)" >&2
        cat "$TMP/$tag.err" >&2 || true
        exit 1
    fi
    SERVER_PORT="$(tr -d '\r\n' < "$TMP/$tag.port")"
}

wait_server() {
    local tag="$1"
    wait "$SERVER_PID" || true
    if [ -s "$TMP/$tag.err" ]; then
        echo "server stderr ($tag):" >&2
        cat "$TMP/$tag.err" >&2
        exit 1
    fi
}

# 1. Standard OpenSSH exec request over the encrypted channel.
run_server exec
"$SSH_BIN" -i "$KEY_ARG" -o StrictHostKeyChecking=no -o UserKnownHostsFile="$KNOWN_ARG" \
    -o BatchMode=yes -o IdentitiesOnly=yes -o LogLevel=ERROR \
    -p "$SERVER_PORT" novus@127.0.0.1 "echo novus-ssh-ok" >"$TMP/exec.out" 2>"$TMP/exec.err"
grep -qx "novus-ssh-ok" "$TMP/exec.out"
echo "PASS exec: $(cat "$TMP/exec.out")"
wait_server exec

# 2. Standard OpenSSH interactive shell request (keyboard-less pipe).
run_server shell
printf 'uname\necho shell-ok\nexit\n' | "$SSH_BIN" -T -i "$KEY_ARG" \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile="$KNOWN_ARG" \
    -o BatchMode=yes -o IdentitiesOnly=yes -o LogLevel=ERROR \
    -p "$SERVER_PORT" novus@127.0.0.1 >"$TMP/shell.out" 2>"$TMP/shell.err"
grep -q "Novus OS 1.0 x86_64" "$TMP/shell.out"
grep -q "shell-ok" "$TMP/shell.out"
echo "PASS shell: $(tr '\n' ' ' < "$TMP/shell.out")"
wait_server shell

echo "SSH selftest: all checks passed"
