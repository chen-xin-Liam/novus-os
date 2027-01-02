#!/usr/bin/env python3
"""Novus OS phone installation package builder (phonekit).

Builds two package shapes for a phone profile:

  * fastboot package ("线刷包"): images/, flash_all.sh, flash_all.bat,
    verify_sha256.ps1, SHA256SUMS and manifest.json
  * recovery zip ("卡刷包"): META-INF/com/google/android/update-binary
    (shell script), updater-script, payload/, manifest.json and README

It also builds Android boot images (header v0 and v2) from a raw ARM64
kernel, optional ramdisk and optional DTB so the boot image can be fed
straight into the package builder.

This is packaging tooling only: it does not unlock bootloaders, bypass
vendor signatures, or provide device-specific kernels/DTBs.  A real phone
flash requires an unlocked bootloader and payload images built for that
device.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import time
import zipfile
from pathlib import Path

SCHEMA = "novus-phonekit/v1"
BOOT_MAGIC = b"ANDROID!"
BOOT_NAME_SIZE = 16
BOOT_ARGS_SIZE = 512
BOOT_EXTRA_ARGS_SIZE = 1024
BOOT_V0_HEADER_SIZE = 1632
BOOT_V2_HEADER_SIZE = 1660
DEFAULT_TIMESTAMP = 1704067200  # 2024-01-01T00:00:00Z for reproducible zips

PROFILES = {
    "huawei": {
        "display_name": "Huawei",
        "manufacturers": ["huawei", "honor"],
        "brands": ["huawei", "honor"],
        "partition_order": [
            "boot", "recovery", "vendor_boot", "dtbo", "system",
            "vendor", "super", "vbmeta", "userdata",
        ],
        "note": "Huawei/Honor unlocked-fastboot and recovery layout. "
                "Official UPDATE.APP/OTA still requires Huawei signatures.",
    },
    "honor": {
        "display_name": "Honor",
        "manufacturers": ["honor", "huawei"],
        "brands": ["honor", "huawei"],
        "partition_order": [
            "boot", "recovery", "vendor_boot", "dtbo", "system",
            "vendor", "super", "vbmeta", "userdata",
        ],
        "note": "Honor/Huawei unlocked-fastboot and recovery layout.",
    },
    "oppo": {
        "display_name": "OPPO",
        "manufacturers": ["oppo", "oneplus", "realme"],
        "brands": ["oppo", "oneplus", "realme"],
        "partition_order": [
            "boot", "vendor_boot", "dtbo", "recovery", "system",
            "vendor", "super", "vbmeta", "userdata",
        ],
        "note": "OPPO/OnePlus/realme unlocked-fastboot and recovery layout. "
                "Official .ozip still requires OPPO signatures.",
    },
    "oneplus": {
        "display_name": "OnePlus",
        "manufacturers": ["oneplus", "oppo"],
        "brands": ["oneplus"],
        "partition_order": [
            "boot", "vendor_boot", "dtbo", "recovery", "system",
            "vendor", "super", "vbmeta", "userdata",
        ],
        "note": "OnePlus unlocked-fastboot and recovery layout.",
    },
    "realme": {
        "display_name": "realme",
        "manufacturers": ["realme", "oppo"],
        "brands": ["realme"],
        "partition_order": [
            "boot", "vendor_boot", "dtbo", "recovery", "system",
            "vendor", "super", "vbmeta", "userdata",
        ],
        "note": "realme unlocked-fastboot and recovery layout.",
    },
    "xiaomi": {
        "display_name": "Xiaomi/Redmi/POCO",
        "manufacturers": ["xiaomi", "redmi", "poco"],
        "brands": ["xiaomi", "redmi", "poco"],
        "partition_order": [
            "boot", "vendor_boot", "dtbo", "recovery", "system",
            "vendor", "super", "vbmeta", "userdata",
        ],
        "note": "Xiaomi/Redmi/POCO unlocked-fastboot and recovery layout.",
    },
    "generic": {
        "display_name": "Generic Android device",
        "manufacturers": [],
        "brands": [],
        "partition_order": [
            "boot", "vendor_boot", "dtbo", "recovery", "system",
            "vendor", "super", "vbmeta", "userdata",
        ],
        "note": "No manufacturer guard. Use only with payloads known to "
                "match the target device.",
    },
}

_PART_RE = re.compile(r"^[a-z][a-z0-9_]{0,31}$")
_SLUG_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
_VERSION_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]{0,31}$")
_CODENAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")


class PhoneKitError(Exception):
    pass


def get_profile(name):
    key = str(name).strip().lower()
    if key not in PROFILES:
        raise PhoneKitError(
            "unknown profile %r (known: %s)" % (name, ", ".join(sorted(PROFILES)))
        )
    p = dict(PROFILES[key])
    p["name"] = key
    return p


def _check_int_range(value, lo, hi, what):
    if not isinstance(value, int) or isinstance(value, bool) or not (lo <= value <= hi):
        raise PhoneKitError("%s must be an integer in %d..%d" % (what, lo, hi))


def _pad_page(data, page_size):
    rem = len(data) % page_size
    if rem == 0:
        return bytes(data)
    return bytes(data) + b"\0" * (page_size - rem)


def build_boot_image(kernel, ramdisk=b"", dtb=b"", *, page_size=2048,
                     header_version=2, kernel_addr=0x10008000,
                     ramdisk_addr=0x11000000, second_addr=0x10F00000,
                     tags_addr=0x10000100, dtb_addr=0x11F00000,
                     cmdline="", board="", os_version=0):
    """Return an Android boot image (header v0 or v2) as bytes."""
    if not isinstance(kernel, (bytes, bytearray)):
        raise PhoneKitError("kernel must be bytes")
    if not isinstance(ramdisk, (bytes, bytearray)):
        raise PhoneKitError("ramdisk must be bytes")
    if not isinstance(dtb, (bytes, bytearray)):
        raise PhoneKitError("dtb must be bytes")
    if len(kernel) == 0:
        raise PhoneKitError("kernel is empty")
    if page_size < 2048 or page_size > 65536 or (page_size & (page_size - 1)) != 0:
        raise PhoneKitError("page_size must be a power of two in 2048..65536")
    if header_version not in (0, 2):
        raise PhoneKitError("supported boot header versions are 0 and 2")
    if header_version == 0 and len(dtb) != 0:
        raise PhoneKitError("dtb requires boot header v2 (use --format v2)")
    if not isinstance(cmdline, str) or not isinstance(board, str):
        raise PhoneKitError("cmdline and board must be strings")
    cmd_b = cmdline.encode("utf-8")
    board_b = board.encode("utf-8")
    if len(cmd_b) >= BOOT_ARGS_SIZE:
        raise PhoneKitError("cmdline is longer than %d bytes" % (BOOT_ARGS_SIZE - 1))
    if len(board_b) >= BOOT_NAME_SIZE:
        raise PhoneKitError("board name is longer than %d bytes" % (BOOT_NAME_SIZE - 1))
    for what, value in (
        ("kernel_addr", kernel_addr), ("ramdisk_addr", ramdisk_addr),
        ("second_addr", second_addr), ("tags_addr", tags_addr),
        ("dtb_addr", dtb_addr), ("os_version", os_version),
    ):
        _check_int_range(value, 0, 0xFFFFFFFF, what)

    header = bytearray(BOOT_V2_HEADER_SIZE if header_version == 2 else BOOT_V0_HEADER_SIZE)
    struct.pack_into("<8s", header, 0, BOOT_MAGIC)
    struct.pack_into(
        "<IIIIIIII", header, 8,
        len(kernel), kernel_addr, len(ramdisk), ramdisk_addr,
        0, second_addr, tags_addr, page_size,
    )
    struct.pack_into("<I", header, 40, 0 if header_version == 0 else header_version)
    struct.pack_into("<I", header, 44, os_version)
    header[48:64] = board_b.ljust(BOOT_NAME_SIZE, b"\0")
    header[64:576] = cmd_b.ljust(BOOT_ARGS_SIZE, b"\0")
    # header[576:608] is the ID (filled below); header[608:1632] is extra_cmdline.
    if header_version == 2:
        # v1 fields: recovery_dtbo_size, recovery_dtbo_offset, header_size.
        struct.pack_into("<IQI", header, 1632, 0, 0, BOOT_V2_HEADER_SIZE)
        # v2 fields: dtb_size, dtb_addr.
        struct.pack_into("<IQ", header, 1648, len(dtb), dtb_addr)

    digest = hashlib.sha1()
    digest.update(kernel)
    digest.update(ramdisk)
    if header_version == 2:
        digest.update(dtb)
    header[576:608] = digest.digest() + b"\0" * (32 - 20)

    out = bytearray()
    out += _pad_page(header, page_size)
    out += _pad_page(kernel, page_size)
    out += _pad_page(ramdisk, page_size)
    if header_version == 2 and len(dtb):
        out += _pad_page(dtb, page_size)
    return bytes(out)


def parse_boot_image(data):
    """Parse the header fields and section offsets of a boot image."""
    if len(data) < BOOT_V0_HEADER_SIZE or data[:8] != BOOT_MAGIC:
        raise PhoneKitError("not an Android boot image (missing ANDROID! magic)")
    (kernel_size, kernel_addr, ramdisk_size, ramdisk_addr, second_size,
     second_addr, tags_addr, page_size, header_version, os_version) = \
        struct.unpack_from("<IIIIIIIIII", data, 8)
    if header_version not in (0, 1, 2, 3, 4):
        raise PhoneKitError("invalid boot header version %d" % header_version)
    if page_size < 2048 or page_size > 65536 or (page_size & (page_size - 1)) != 0:
        raise PhoneKitError("invalid page size %d" % page_size)
    name = data[48:64].split(b"\0", 1)[0].decode("utf-8", "replace")
    cmdline = data[64:576].split(b"\0", 1)[0].decode("utf-8", "replace")
    image_id = data[576:608].hex()
    off = page_size  # header occupies one page
    kernel = data[off:off + kernel_size]
    if len(kernel) != kernel_size:
        raise PhoneKitError("truncated kernel section")
    off += ((kernel_size + page_size - 1) // page_size) * page_size if kernel_size else 0
    ramdisk = data[off:off + ramdisk_size]
    if len(ramdisk) != ramdisk_size:
        raise PhoneKitError("truncated ramdisk section")
    off += ((ramdisk_size + page_size - 1) // page_size) * page_size if ramdisk_size else 0
    second = data[off:off + second_size]
    if len(second) != second_size:
        raise PhoneKitError("truncated second section")
    off += ((second_size + page_size - 1) // page_size) * page_size if second_size else 0
    dtb = b""
    if header_version == 2:
        if len(data) < BOOT_V2_HEADER_SIZE:
            raise PhoneKitError("truncated v2 header")
        dtb_size = struct.unpack_from("<I", data, 1648)[0]
        # recovery_dtbo is absent in images produced here, but account for it
        # if a caller parses a foreign image with a recovery_dtbo_size field.
        rec_size = struct.unpack_from("<I", data, 1632)[0]
        off += ((rec_size + page_size - 1) // page_size) * page_size if rec_size else 0
        dtb = data[off:off + dtb_size]
        if len(dtb) != dtb_size:
            raise PhoneKitError("truncated dtb section")
    return {
        "magic": "ANDROID!",
        "header_version": header_version,
        "page_size": page_size,
        "kernel_size": kernel_size,
        "kernel_addr": kernel_addr,
        "ramdisk_size": ramdisk_size,
        "ramdisk_addr": ramdisk_addr,
        "second_size": second_size,
        "second_addr": second_addr,
        "tags_addr": tags_addr,
        "os_version": os_version,
        "name": name,
        "cmdline": cmdline,
        "id": image_id,
        "dtb_size": len(dtb),
        "dtb_addr": struct.unpack_from("<Q", data, 1652)[0] if header_version == 2 else 0,
        "kernel": kernel,
        "ramdisk": ramdisk,
        "second": second,
        "dtb": dtb,
    }


def _blob_info(blob):
    if isinstance(blob, (bytes, bytearray)):
        data = bytes(blob)
        return len(data), hashlib.sha256(data).hexdigest()
    path = Path(blob)
    if not path.is_file():
        raise PhoneKitError("image file not found: %s" % path)
    digest = hashlib.sha256()
    size = 0
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            size += len(chunk)
            digest.update(chunk)
    if size == 0:
        raise PhoneKitError("image file is empty: %s" % path)
    return size, digest.hexdigest()


def _zip_add(zf, arcname, data, timestamp, mode=0o644, compress=zipfile.ZIP_DEFLATED):
    zt = time.gmtime(timestamp)[:6]
    if zt[0] < 1980:
        raise PhoneKitError("timestamp is before the ZIP epoch (1980)")
    zi = zipfile.ZipInfo(arcname, date_time=zt)
    zi.create_system = 3
    zi.external_attr = (0o100000 | mode) << 16
    zi.compress_type = compress
    if isinstance(data, (bytes, bytearray)):
        zf.writestr(zi, bytes(data))
        return
    path = Path(data)
    with path.open("rb") as src, zf.open(zi, "w") as dst:
        shutil.copyfileobj(src, dst, length=1024 * 1024)


def _json_bytes(obj):
    return (json.dumps(obj, ensure_ascii=False, indent=2, sort_keys=True) + "\n").encode("utf-8")


def _slug_ok(value, regex, what):
    if not isinstance(value, str) or not regex.match(value):
        raise PhoneKitError("invalid %s %r" % (what, value))
    if value in (".", ".."):
        raise PhoneKitError("invalid %s %r" % (what, value))
    return value


def _ordered_parts(profile, images):
    order = profile["partition_order"]
    idx = {p: i for i, p in enumerate(order)}
    parts = list(images.keys())
    parts.sort(key=lambda p: (idx.get(p, len(order)), p))
    return parts


def _prepare_images(images):
    if not isinstance(images, dict) or not images:
        raise PhoneKitError("at least one --image PART=PATH is required")
    seen = {}
    out = {}
    for part, blob in images.items():
        if not isinstance(part, str) or not _PART_RE.match(part):
            raise PhoneKitError("invalid partition name %r (use lowercase letters, digits, _)" % (part,))
        key = part.lower()
        if key in seen:
            raise PhoneKitError("duplicate partition %r" % part)
        seen[key] = True
        size, digest = _blob_info(blob)
        out[part] = {"blob": blob, "size": size, "sha256": digest}
    return out


def _fastboot_script(profile_name, codename, parts):
    lines = [
        "#!/usr/bin/env bash",
        "# Generated by Novus OS phonekit. Flashes the profile images over fastboot.",
        "set -euo pipefail",
        'HERE="$(cd "$(dirname "$0")" && pwd)"',
        'cd "$HERE"',
        'FASTBOOT="${FASTBOOT:-fastboot}"',
        'PROFILE="%s"' % profile_name,
        'CODENAME="%s"' % codename,
        'if [ -n "$CODENAME" ]; then',
        '  PROD="$("$FASTBOOT" getvar product 2>&1 | sed -n \'s/^product: *//p\' | tr -d \'\\r\' | head -n1 | tr \'[:upper:]\' \'[:lower:]\')"',
        '  if [ "$PROD" != "$CODENAME" ]; then',
        '    echo "phonekit: device mismatch: want \'$CODENAME\', got \'${PROD:-unknown}\'" >&2',
        '    exit 1',
        '  fi',
        'fi',
        'if command -v sha256sum >/dev/null 2>&1; then',
        '  sha256sum -c SHA256SUMS',
        'fi',
    ]
    for part in parts:
        lines.append('"%s" flash %s "images/%s.img"' % ("$FASTBOOT", part, part))
    lines += [
        'if [ "${1:-}" = "--wipe" ]; then',
        '  "$FASTBOOT" -w',
        'fi',
        '"$FASTBOOT" reboot',
        "",
    ]
    return "\n".join(lines).encode("utf-8")


def _fastboot_bat(profile_name, codename, parts):
    lines = [
        "@echo off",
        "setlocal EnableExtensions",
        'cd /d "%~dp0"',
        "if not defined FASTBOOT set \"FASTBOOT=fastboot\"",
        'set "PROFILE=%s"' % profile_name,
        'set "CODENAME=%s"' % codename,
        'if not "%CODENAME%"=="" (',
        '  set "PRODUCT="',
        '  for /f "tokens=2" %%P in (\'call "%FASTBOOT%" getvar product 2^>^&1 ^| findstr /b /i "product:"\') do set "PRODUCT=%%P"',
        '  if /I not "%PRODUCT%"=="%CODENAME%" (',
        '    echo phonekit: device mismatch: want %CODENAME%, got %PRODUCT%',
        "    exit /b 1",
        "  )",
        ")",
        'powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0verify_sha256.ps1"',
        "if errorlevel 1 exit /b 1",
    ]
    for part in parts:
        lines.append('"%%FASTBOOT%%" flash %s "images\\%s.img"' % (part, part))
    lines += [
        'if /I "%~1"=="--wipe" "%FASTBOOT%" -w',
        '"%FASTBOOT%" reboot',
        "endlocal",
        "",
    ]
    return "\r\n".join(lines).encode("utf-8")


VERIFY_PS1 = r"""$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$sums = Join-Path $root "SHA256SUMS"
foreach ($line in Get-Content -LiteralPath $sums) {
    $trim = $line.Trim()
    if ($trim -eq "") { continue }
    if ($trim -notmatch '^([0-9a-fA-F]{64})\s+\*?(.+)$') {
        [Console]::Error.WriteLine("phonekit: malformed SHA256SUMS line: $trim")
        exit 1
    }
    $want = $Matches[1].ToLowerInvariant()
    $rel = $Matches[2]
    $path = Join-Path $root $rel
    if (-not (Test-Path -LiteralPath $path)) {
        [Console]::Error.WriteLine("phonekit: missing image: $rel")
        exit 1
    }
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $stream = [System.IO.File]::OpenRead($path)
    try {
        $got = ([BitConverter]::ToString($sha.ComputeHash($stream))).Replace("-", "").ToLowerInvariant()
    } finally {
        $stream.Close()
        $sha.Dispose()
    }
    if ($got -ne $want) {
        [Console]::Error.WriteLine("phonekit: checksum mismatch: $rel")
        exit 1
    }
}
Write-Output "phonekit: all images verified"
"""


def _recovery_update_binary(profile, codename, parts, image_info):
    manus = " ".join(profile["manufacturers"])
    brands = " ".join(profile["brands"])
    lines = [
        "#!/sbin/sh",
        "# Shell-based recovery update-binary generated by Novus OS phonekit.",
        "# Usage: update-binary API_VERSION PACKAGE_ZIP OUT_FD",
        'OUTFD="${3:-1}"',
        'ui_print() { echo "$1" >&"$OUTFD" 2>/dev/null || echo "$1"; }',
        'abort() { ui_print "ERROR: $*"; exit 1; }',
        'if (set -o pipefail) 2>/dev/null; then set -o pipefail; fi',
        'ZIP="$2"',
        '[ -n "$ZIP" ] || abort "missing package path"',
        '[ -f "$ZIP" ] || abort "package not found: $ZIP"',
        'PROFILE="%s"' % profile["name"],
        'CODENAME="%s"' % codename,
        'ALLOWED_MANUFACTURERS="%s"' % manus,
        'ALLOWED_BRANDS="%s"' % brands,
        'GETPROP="${PHONEKIT_GETPROP:-getprop}"',
        'prop() { "$GETPROP" "$1" 2>/dev/null | tr -d \'\\r\' | head -n1; }',
        'lower() { tr \'A-Z\' \'a-z\'; }',
        'check_list() {',
        '  value="$1"; allowed="$2"; label="$3"',
        '  [ -z "$allowed" ] && return 0',
        '  for a in $allowed; do [ "$value" = "$a" ] && return 0; done',
        '  abort "unsupported $label \'$value\' for profile \'$PROFILE\' (allowed: $allowed)"',
        '}',
        'MANUF="$(prop ro.product.manufacturer | lower)"',
        'BRAND="$(prop ro.product.brand | lower)"',
        'check_list "$MANUF" "$ALLOWED_MANUFACTURERS" manufacturer',
        'check_list "$BRAND" "$ALLOWED_BRANDS" brand',
        'if [ -n "$CODENAME" ]; then',
        '  DEV="$(prop ro.product.device | lower)"',
        '  ALT="$(prop ro.build.product | lower)"',
        '  if [ "$DEV" != "$CODENAME" ] && [ "$ALT" != "$CODENAME" ]; then',
        '    abort "device mismatch: want \'$CODENAME\', got \'${DEV:-?}/${ALT:-?}\'"',
        '  fi',
        'fi',
        'BYNAME="${PHONEKIT_BY_NAME:-/dev/block/by-name}"',
        '[ -d "$BYNAME" ] || abort "partition directory not found: $BYNAME"',
        'command -v unzip >/dev/null 2>&1 || abort "unzip is required"',
        'command -v dd >/dev/null 2>&1 || abort "dd is required"',
        'unzip -t "$ZIP" >/dev/null 2>&1 || abort "package CRC check failed"',
        'require_part() { [ -e "$BYNAME/$1" ] || abort "partition \'$1\' not found in $BYNAME"; }',
        'flash_part() {',
        '  part="$1"; entry="$2"; want="$3"; size="$4"',
        '  dev="$BYNAME/$part"',
        '  [ -e "$dev" ] || abort "partition \'$part\' not found in $BYNAME"',
        '  if command -v sha256sum >/dev/null 2>&1; then',
        '    got="$(unzip -p "$ZIP" "$entry" | sha256sum | awk \'{print $1}\')"',
        '    [ "$got" = "$want" ] || abort "checksum mismatch for $part"',
        '  fi',
        '  if command -v blockdev >/dev/null 2>&1; then',
        '    cap="$(blockdev --getsize64 "$dev" 2>/dev/null || echo 0)"',
        '    if [ "$cap" -gt 0 ] 2>/dev/null && [ "$size" -gt "$cap" ]; then',
        '      abort "image for $part ($size bytes) exceeds partition ($cap bytes)"',
        '    fi',
        '  fi',
        '  ui_print "Flashing $part -> $dev ($size bytes)"',
        '  unzip -p "$ZIP" "$entry" | dd of="$dev" bs=1048576 conv=fsync 2>/dev/null || abort "flash $part failed"',
        '}',
    ]
    for part in parts:
        lines.append("require_part %s" % part)
    for part in parts:
        info = image_info[part]
        lines.append('flash_part %s "payload/%s.img" %s %d' % (
            part, part, info["sha256"], info["size"]))
    lines += [
        'ui_print "Done. Reboot to system manually."',
        "exit 0",
        "",
    ]
    return "\n".join(lines).encode("utf-8")


def _readme(profile, package_kind, name, version, images):
    parts = ", ".join("%s (%d bytes)" % (p, info["size"]) for p, info in images.items())
    if package_kind == "fastboot":
        usage = (
            "Unzip this fastboot package, connect the phone with the bootloader\n"
            "unlocked, then run flash_all.sh (Linux/macOS/MSYS2) or flash_all.bat\n"
            "(Windows). Use `./flash_all.sh --wipe` only if you intentionally want\n"
            "to erase userdata.\n"
        )
    else:
        usage = (
            "Copy this zip to the phone, boot a custom recovery (TWRP or similar)\n"
            "and install it. The shell update-binary validates the profile, checks\n"
            "the package CRC/SHA-256 and writes each payload image to the matching\n"
            "/dev/block/by-name/<partition> node.\n"
        )
    return (
        "Novus OS phone package\n"
        "======================\n\n"
        "Package : %s\n"
        "Profile : %s (%s)\n"
        "Version : %s\n"
        "Images  : %s\n\n"
        "%s\n"
        "Limitations\n"
        "-----------\n"
        "- The target bootloader must be unlocked; this package does not unlock\n"
        "  bootloaders or bypass vendor signature checks.\n"
        "- Huawei UPDATE.APP / OPPO .ozip vendor-signed update formats are not\n"
        "  reproduced. Use fastboot or a custom recovery on an unlocked device.\n"
        "- Use a kernel, DTB, ramdisk and system image built for the exact device.\n\n"
        "Profile note: %s\n"
    ) % (
        _slug_ok(str(name), _SLUG_RE, "package name"),
        profile["name"], profile["display_name"], version, parts,
        usage, profile["note"],
    )


def _write_zip(out_path, entries):
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".phonekit-", suffix=".zip", dir=str(out_path.parent))
    os.close(fd)
    try:
        with zipfile.ZipFile(tmp, "w", allowZip64=True) as zf:
            for entry in entries:
                _zip_add(zf, entry["arcname"], entry["data"], entry["timestamp"],
                         mode=entry.get("mode", 0o644),
                         compress=entry.get("compress", zipfile.ZIP_DEFLATED))
        os.replace(tmp, str(out_path))
    except Exception:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def build_phone_packages(profile_name, images, out_dir, *, name="novus",
                         version=None, codename="", timestamp=None,
                         make_fastboot=True, make_recovery=True):
    """Build fastboot and/or recovery packages; return list of output paths."""
    profile = get_profile(profile_name)
    if not make_fastboot and not make_recovery:
        raise PhoneKitError("both fastboot and recovery packages are disabled")
    name = _slug_ok(str(name), _SLUG_RE, "package name")
    if version is None:
        version = _default_version()
    version = _slug_ok(str(version), _VERSION_RE, "version")
    codename = str(codename or "").strip()
    if codename:
        if not _CODENAME_RE.match(codename):
            raise PhoneKitError("invalid codename %r" % codename)
        codename = codename.lower()
    if timestamp is None:
        timestamp = int(os.environ.get("SOURCE_DATE_EPOCH", str(DEFAULT_TIMESTAMP)))
    if not isinstance(timestamp, int) or timestamp < 315532800 or timestamp > 4354819198:
        raise PhoneKitError("timestamp must be in 1980..2107")
    prepared = _prepare_images(images)
    parts = _ordered_parts(profile, prepared)
    out_dir = Path(out_dir)
    outputs = []

    if make_fastboot:
        fname = "%s-%s-%s-fastboot.zip" % (name, profile["name"], version)
        out_path = out_dir / fname
        man_images = []
        sums = []
        entries = []
        for part in parts:
            info = prepared[part]
            arc = "images/%s.img" % part
            man_images.append({
                "partition": part, "file": arc,
                "size": info["size"], "sha256": info["sha256"],
            })
            sums.append("%s  %s" % (info["sha256"], arc))
            entries.append({
                "arcname": arc, "data": info["blob"], "timestamp": timestamp,
                "mode": 0o644, "compress": zipfile.ZIP_STORED,
            })
        manifest = {
            "schema": SCHEMA, "package_type": "fastboot",
            "profile": profile["name"], "profile_display": profile["display_name"],
            "manufacturer_allowlist": profile["manufacturers"],
            "brand_allowlist": profile["brands"],
            "codename": codename, "name": name, "version": version,
            "build_time_unix": timestamp,
            "build_time": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(timestamp)),
            "images": man_images,
            "entrypoint": "flash_all.sh / flash_all.bat",
        }
        entries += [
            {"arcname": "manifest.json", "data": _json_bytes(manifest), "timestamp": timestamp},
            {"arcname": "SHA256SUMS", "data": ("\n".join(sums) + "\n").encode("utf-8"),
             "timestamp": timestamp},
            {"arcname": "flash_all.sh",
             "data": _fastboot_script(profile["name"], codename, parts),
             "timestamp": timestamp, "mode": 0o755},
            {"arcname": "flash_all.bat",
             "data": _fastboot_bat(profile["name"], codename, parts),
             "timestamp": timestamp, "mode": 0o755},
            {"arcname": "verify_sha256.ps1", "data": VERIFY_PS1.encode("utf-8"),
             "timestamp": timestamp, "mode": 0o644},
            {"arcname": "README.txt",
             "data": _readme(profile, "fastboot", name, version, prepared).encode("utf-8"),
             "timestamp": timestamp},
        ]
        _write_zip(out_path, entries)
        outputs.append(out_path)

    if make_recovery:
        fname = "%s-%s-%s-recovery.zip" % (name, profile["name"], version)
        out_path = out_dir / fname
        man_images = []
        entries = []
        for part in parts:
            info = prepared[part]
            arc = "payload/%s.img" % part
            man_images.append({
                "partition": part, "file": arc,
                "size": info["size"], "sha256": info["sha256"],
            })
            entries.append({
                "arcname": arc, "data": info["blob"], "timestamp": timestamp,
                "mode": 0o644, "compress": zipfile.ZIP_STORED,
            })
        manifest = {
            "schema": SCHEMA, "package_type": "recovery",
            "profile": profile["name"], "profile_display": profile["display_name"],
            "manufacturer_allowlist": profile["manufacturers"],
            "brand_allowlist": profile["brands"],
            "codename": codename, "name": name, "version": version,
            "build_time_unix": timestamp,
            "build_time": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(timestamp)),
            "images": man_images,
            "entrypoint": "META-INF/com/google/android/update-binary",
        }
        entries += [
            {"arcname": "META-INF/com/google/android/update-binary",
             "data": _recovery_update_binary(profile, codename, parts, prepared),
             "timestamp": timestamp, "mode": 0o755},
            {"arcname": "META-INF/com/google/android/updater-script",
             "data": b'# Shell update-binary performs the install.\nui_print("Novus OS phone package");\n',
             "timestamp": timestamp},
            {"arcname": "manifest.json", "data": _json_bytes(manifest), "timestamp": timestamp},
            {"arcname": "README.txt",
             "data": _readme(profile, "recovery", name, version, prepared).encode("utf-8"),
             "timestamp": timestamp},
        ]
        _write_zip(out_path, entries)
        outputs.append(out_path)

    return outputs


def _default_version():
    try:
        root = Path(__file__).resolve().parents[2]
        for line in (root / "VERSION").read_text(encoding="utf-8").splitlines():
            if line.startswith("NOVUS_VERSION="):
                return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return "0.0.2"


def _parse_image_arg(text):
    if "=" not in text:
        raise PhoneKitError("--image expects PART=PATH, got %r" % text)
    part, path = text.split("=", 1)
    if not part or not path:
        raise PhoneKitError("--image expects PART=PATH, got %r" % text)
    return part, Path(path)


def _cmd_list_profiles(_args):
    out = []
    for key in sorted(PROFILES):
        p = get_profile(key)
        out.append({
            "profile": key, "display_name": p["display_name"],
            "manufacturers": p["manufacturers"], "brands": p["brands"],
            "partition_order": p["partition_order"], "note": p["note"],
        })
    print(json.dumps(out, ensure_ascii=False, indent=2, sort_keys=True))
    return 0


def _cmd_mkboot(args):
    kernel = Path(args.kernel).read_bytes()
    ramdisk = Path(args.ramdisk).read_bytes() if args.ramdisk else b""
    dtb = Path(args.dtb).read_bytes() if args.dtb else b""
    fmt = 2 if args.format == "v2" else 0
    image = build_boot_image(
        kernel, ramdisk, dtb, page_size=args.page_size, header_version=fmt,
        cmdline=args.cmdline, board=args.board,
    )
    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(image)
    info = parse_boot_image(image)
    print(json.dumps({
        "output": str(out), "size": len(image),
        "header_version": info["header_version"], "page_size": info["page_size"],
        "kernel_size": info["kernel_size"], "ramdisk_size": info["ramdisk_size"],
        "dtb_size": info["dtb_size"], "id": info["id"],
    }, ensure_ascii=False, sort_keys=True))
    return 0


def _cmd_inspect_boot(args):
    data = Path(args.image).read_bytes()
    info = parse_boot_image(data)
    out = {k: v for k, v in info.items() if k not in ("kernel", "ramdisk", "second", "dtb")}
    out["size"] = len(data)
    print(json.dumps(out, ensure_ascii=False, indent=2, sort_keys=True))
    return 0


def _cmd_build(args):
    images = {}
    for item in args.image or []:
        part, path = _parse_image_arg(item)
        if part in images:
            raise PhoneKitError("duplicate --image partition %r" % part)
        images[part] = path
    if args.kernel:
        if "boot" in images:
            raise PhoneKitError("--kernel conflicts with --image boot=...")
        kernel = Path(args.kernel).read_bytes()
        ramdisk = Path(args.ramdisk).read_bytes() if args.ramdisk else b""
        dtb = Path(args.dtb).read_bytes() if args.dtb else b""
        fmt = 2 if args.boot_format == "v2" else 0
        images["boot"] = build_boot_image(
            kernel, ramdisk, dtb, page_size=args.page_size, header_version=fmt,
            cmdline=args.cmdline, board=args.board,
        )
    elif args.ramdisk or args.dtb:
        raise PhoneKitError("--ramdisk/--dtb require --kernel")
    if not images:
        raise PhoneKitError("provide --image PART=PATH and/or --kernel")
    outputs = build_phone_packages(
        args.profile, images, args.output_dir, name=args.name,
        version=args.version, codename=args.codename, timestamp=args.timestamp,
        make_fastboot=not args.no_fastboot, make_recovery=not args.no_recovery,
    )
    for path in outputs:
        print(path)
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(
        prog="phonekit",
        description="Build Novus OS phone fastboot (线刷) and recovery (卡刷) packages.",
    )
    sub = parser.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("list-profiles", help="list supported phone profiles as JSON")
    p.set_defaults(func=_cmd_list_profiles)

    p = sub.add_parser("mkboot", help="build an Android boot image (v0/v2)")
    p.add_argument("--kernel", required=True, help="raw ARM64 kernel Image")
    p.add_argument("--ramdisk", help="optional ramdisk (cpio/gzip)")
    p.add_argument("--dtb", help="optional DTB (requires --format v2)")
    p.add_argument("--cmdline", default="", help="kernel cmdline (<512 bytes)")
    p.add_argument("--board", default="", help="board name (<16 bytes)")
    p.add_argument("--page-size", type=int, default=2048)
    p.add_argument("--format", choices=("v0", "v2"), default="v2")
    p.add_argument("--output", required=True)
    p.set_defaults(func=_cmd_mkboot)

    p = sub.add_parser("inspect-boot", help="print Android boot image header info as JSON")
    p.add_argument("--image", required=True)
    p.set_defaults(func=_cmd_inspect_boot)

    p = sub.add_parser("build", help="build fastboot and recovery packages")
    p.add_argument("--profile", required=True, help="huawei/honor/oppo/oneplus/realme/xiaomi/generic")
    p.add_argument("--output-dir", default="out/phone")
    p.add_argument("--name", default="novus")
    p.add_argument("--version", default=None)
    p.add_argument("--codename", default="", help="optional ro.product.device / fastboot product guard")
    p.add_argument("--image", action="append", metavar="PART=PATH",
                   help="payload image (repeatable), e.g. system=system.img")
    p.add_argument("--kernel", help="build boot.img from this ARM64 kernel (conflicts with boot=)")
    p.add_argument("--ramdisk", help="ramdisk for --kernel")
    p.add_argument("--dtb", help="DTB for --kernel (boot v2 only)")
    p.add_argument("--cmdline", default="")
    p.add_argument("--board", default="")
    p.add_argument("--page-size", type=int, default=2048)
    p.add_argument("--boot-format", choices=("v0", "v2"), default="v2")
    p.add_argument("--timestamp", type=int, default=None,
                   help="fixed unix timestamp for reproducible zips (default SOURCE_DATE_EPOCH)")
    p.add_argument("--no-fastboot", action="store_true")
    p.add_argument("--no-recovery", action="store_true")
    p.set_defaults(func=_cmd_build)

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except PhoneKitError as exc:
        print("phonekit: error: %s" % exc, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
