#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build/tests
work=$(mktemp -d "$(pwd)/build/tests/stable.XXXXXXXX")
trap 'rm -r -- "$work"' EXIT
umask 077
make -s build/tools/novupkg
pkg=build/tools/novupkg
mkdir -p "$work/os/stable/pkg"
openssl rand -hex 32 > "$work/seed"
pubkey=$("$pkg" pubkey --key-file "$work/seed")
printf 'signed update\n' > "$work/note"
"$pkg" pack --type full --key-file "$work/seed" --out "$work/os/stable/pkg" \
  --file "$work/note:/release-note.txt"
"$pkg" index --pubkey "$pubkey" "$work/os/stable"
"${HOSTCC:-cc}" -DNOVUS_HOSTED_BUILD=1 -DNOVU_RELEASE_PUBKEY="\"$pubkey\"" \
  -Iarch/x86_64/include -Iinclude -Idrivers/usb/xhci -Idrivers/usb/hid -Idrivers/storage/ahci -Idrivers/storage/nvme -Idrivers/net -Idrivers/gpu/drm -Idrivers/audio -Ikernel -Ifs -Ifs/novusfs -Isecurity/novu \
  -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  scripts/novu-remote-selftest.c security/novu/novu_apply.c \
  security/novu/novu_index.c security/novu/novu_verify.c security/novu/novu_manifest.c \
  -Wl,--gc-sections -lcrypto -o "$work/test"
"$work/test" "$work/os/stable/latest.json" "$work/os/stable/pkg/"*.novu
