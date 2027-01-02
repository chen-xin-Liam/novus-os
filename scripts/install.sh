#!/usr/bin/env bash
#
# Novus OS - host-side disk installer
#
# Writes a prepared Novus image onto a block device or into an image file.
# Two common host install methods share this script:
#
#   * raw disk image:  out/novus-disk.img  (GPT + ESP + NovusFS)
#   * live/server ISO: out/novus-live.iso  or out/novus-server.iso
#     (written unchanged to a USB stick or VM disk so the target boots the
#      live menu / server console, where the text installer runs)
#
# Usage:
#   scripts/install.sh --device /dev/sdX
#   scripts/install.sh --device out/disk.img --size-mb 64
#   scripts/install.sh --image out/novus-live.iso --device /dev/sdX --verify
#   scripts/install.sh DEVICE=/dev/sdX SIZE_MB=64
#   scripts/install.sh --list
#   scripts/install.sh --help
#
# Refuses to guess a target, refuses mounted block devices, refuses a
# target smaller than the image, and never silently enlarges an existing
# file target. --dry-run prints the plan without touching anything.

set -euo pipefail

cd "$(dirname "$0")/.."

DEVICE="${DEVICE:-}"
SIZE_MB="${SIZE_MB:-0}"
IMG="${IMAGE:-${IMG:-out/novus-disk.img}}"
DO_LIST=0
DRY_RUN=0
VERIFY=0
ASSUME_YES=0

usage() {
    cat <<'EOF'
Novus OS host installer

Options:
  --device PATH       target block device or image file
  --image FILE        source image (default: out/novus-disk.img)
  --size-mb N         size for a new file target (default: image size)
  --list              list block devices and available built images
  --dry-run           validate and print the plan, write nothing
  --verify            read back the written range and compare SHA-256
  --yes               do not prompt before overwriting a block device
  --help              show this help

Legacy environment / positional form:
  DEVICE=/dev/sdX SIZE_MB=64 scripts/install.sh
  scripts/install.sh DEVICE=/dev/sdX SIZE_MB=64
EOF
}

need_value() {
    if [ "$#" -lt 2 ] || [ -z "${2:-}" ]; then
        echo "error: $1 needs a value" >&2
        exit 2
    fi
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --help|-h)
            usage
            exit 0
            ;;
        --list)
            DO_LIST=1
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --verify)
            VERIFY=1
            shift
            ;;
        --yes|-y)
            ASSUME_YES=1
            shift
            ;;
        --device)
            need_value "$@"
            DEVICE="$2"
            shift 2
            ;;
        --device=*)
            DEVICE="${1#*=}"
            shift
            ;;
        --image)
            need_value "$@"
            IMG="$2"
            shift 2
            ;;
        --image=*)
            IMG="${1#*=}"
            shift
            ;;
        --size-mb)
            need_value "$@"
            SIZE_MB="$2"
            shift 2
            ;;
        --size-mb=*)
            SIZE_MB="${1#*=}"
            shift
            ;;
        DEVICE=*)
            DEVICE="${1#*=}"
            shift
            ;;
        SIZE_MB=*)
            SIZE_MB="${1#*=}"
            shift
            ;;
        IMAGE=*)
            IMG="${1#*=}"
            shift
            ;;
        -*)
            echo "error: unknown option $1" >&2
            echo "try: scripts/install.sh --help" >&2
            exit 2
            ;;
        *)
            if [ -z "$DEVICE" ]; then
                DEVICE="$1"
            else
                echo "error: unexpected argument $1" >&2
                exit 2
            fi
            shift
            ;;
    esac
done

list_devices_and_images() {
    echo "block devices:"
    if command -v lsblk >/dev/null 2>&1; then
        lsblk -o NAME,SIZE,TYPE,MODEL,MOUNTPOINTS 2>/dev/null || true
    elif [ -r /proc/partitions ]; then
        cat /proc/partitions
    else
        echo "  (no lsblk or /proc/partitions)"
    fi
    echo
    echo "built installation images:"
    for f in out/novus-disk.img out/novus-live.iso out/novus-server.iso; do
        if [ -f "$f" ]; then
            printf '  %-24s %s bytes\n' "$f" "$(stat -c %s "$f")"
        fi
    done
}

if [ "$DO_LIST" = "1" ]; then
    list_devices_and_images
    exit 0
fi

if [ -z "$DEVICE" ]; then
    usage >&2
    echo >&2
    echo "error: refusing to guess a target; pass --device" >&2
    exit 2
fi

case "$SIZE_MB" in
    ''|*[!0-9]*)
        echo "error: --size-mb must be a non-negative integer" >&2
        exit 2
        ;;
esac

if [ ! -f "$IMG" ]; then
    echo "$IMG not found. Run 'make novus-img' (or 'make live-iso'/'make server-iso') first." >&2
    exit 1
fi

SRC_BYTES="$(stat -c %s "$IMG")"
if [ "$SRC_BYTES" -le 0 ]; then
    echo "error: $IMG is empty" >&2
    exit 1
fi

# Refuse copying an image onto itself, including through a symlink.
if [ -e "$DEVICE" ]; then
    src_real="$(readlink -f "$IMG" 2>/dev/null || echo "$IMG")"
    dev_real="$(readlink -f "$DEVICE" 2>/dev/null || echo "$DEVICE")"
    if [ "$src_real" = "$dev_real" ]; then
        echo "error: source and target are the same file: $DEVICE" >&2
        exit 1
    fi
fi

# A block device that is mounted anywhere, or has a mounted partition, is
# not a safe target.
if [ -b "$DEVICE" ]; then
    if awk -v d="$DEVICE" '
        {
            s = $1
            if (s == d) { bad = 1 }
            else if (length(s) > length(d) && substr(s, 1, length(d)) == d) {
                rest = substr(s, length(d) + 1)
                if (rest ~ /^[0-9]+$/ || rest ~ /^p[0-9]+$/) { bad = 1 }
            }
        }
        END { exit bad ? 0 : 1 }
    ' /proc/mounts 2>/dev/null; then
        echo "refusing: $DEVICE or one of its partitions has a mounted filesystem" >&2
        exit 1
    fi
fi

if [ -b "$DEVICE" ]; then
    TARGET_KIND="block device"
    TARGET_BYTES=0
    if command -v blockdev >/dev/null 2>&1; then
        TARGET_BYTES="$(blockdev --getsize64 "$DEVICE" 2>/dev/null || echo 0)"
    elif command -v lsblk >/dev/null 2>&1; then
        TARGET_BYTES="$(lsblk -bndo SIZE "$DEVICE" 2>/dev/null | head -n 1 || echo 0)"
    fi
    if [ "${TARGET_BYTES:-0}" -gt 0 ] && [ "$TARGET_BYTES" -lt "$SRC_BYTES" ]; then
        echo "refusing: $DEVICE is ${TARGET_BYTES} bytes, smaller than $IMG (${SRC_BYTES} bytes)" >&2
        exit 1
    fi
elif [ -e "$DEVICE" ]; then
    if [ ! -f "$DEVICE" ]; then
        echo "refusing: $DEVICE exists and is not a regular file or block device" >&2
        exit 1
    fi
    TARGET_KIND="existing file"
    TARGET_BYTES="$(stat -c %s "$DEVICE")"
    if [ "$TARGET_BYTES" -lt "$SRC_BYTES" ]; then
        echo "refusing: existing file $DEVICE is ${TARGET_BYTES} bytes, smaller than $IMG (${SRC_BYTES} bytes); choose another target or remove it first" >&2
        exit 1
    fi
else
    TARGET_KIND="new file"
    if [ "$SIZE_MB" = "0" ]; then
        SIZE_MB=$(( (SRC_BYTES + 1048575) / 1048576 ))
    fi
    if [ "$SIZE_MB" -lt 1 ] || [ $(( SIZE_MB * 1048576 )) -lt "$SRC_BYTES" ]; then
        echo "refusing: requested ${SIZE_MB} MiB target is smaller than $IMG (${SRC_BYTES} bytes)" >&2
        exit 1
    fi
    TARGET_BYTES=$(( SIZE_MB * 1048576 ))
fi

echo "image:  $IMG (${SRC_BYTES} bytes)"
echo "target: $DEVICE (${TARGET_KIND}, ${TARGET_BYTES} bytes)"
echo "action: write raw image with dd, fsync, then sync"

if [ "$DRY_RUN" = "1" ]; then
    if [ "$VERIFY" = "1" ]; then
        echo "verify: SHA-256 read-back would run"
    fi
    echo "dry run: nothing was written"
    exit 0
fi

if [ -b "$DEVICE" ]; then
    if [ "$ASSUME_YES" != "1" ]; then
        echo "about to overwrite ALL data on $DEVICE"
        read -r -p "type 'yes' to continue: " CONFIRM
        if [ "$CONFIRM" != "yes" ]; then
            echo "aborted."
            exit 1
        fi
    fi
fi

if [ ! -e "$DEVICE" ]; then
    echo "creating $DEVICE (${SIZE_MB} MiB)"
    truncate -s "${SIZE_MB}M" "$DEVICE"
fi

echo "installing $IMG -> $DEVICE"
dd if="$IMG" of="$DEVICE" bs=1M conv=notrunc,fsync status=progress
sync

if [ "$VERIFY" = "1" ]; then
    echo "verifying SHA-256 read-back of ${SRC_BYTES} bytes..."
    if command -v sha256sum >/dev/null 2>&1; then
        src_hash="$(sha256sum "$IMG" | awk '{print $1}')"
        dst_hash="$(head -c "$SRC_BYTES" "$DEVICE" | sha256sum | awk '{print $1}')"
        if [ "$src_hash" != "$dst_hash" ]; then
            echo "verify FAILED: source $src_hash, target $dst_hash" >&2
            exit 1
        fi
        echo "verify OK: sha256 $src_hash"
    elif command -v cmp >/dev/null 2>&1; then
        if ! head -c "$SRC_BYTES" "$DEVICE" | cmp -s - "$IMG"; then
            echo "verify FAILED: target bytes differ from $IMG" >&2
            exit 1
        fi
        echo "verify OK: target bytes match $IMG"
    else
        echo "verify skipped: neither sha256sum nor cmp is available" >&2
    fi
fi

echo "done. $DEVICE now carries $IMG."
echo "boot check example: qemu-system-x86_64 -drive format=raw,file=$DEVICE ..."
