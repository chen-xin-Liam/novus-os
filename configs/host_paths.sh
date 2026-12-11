#!/usr/bin/env bash
# Novus OS - host-side resource paths (acceptance item 0018).
#
# Source this file from launcher scripts. Every value is overridable from the
# environment, so a host can be relocated without editing any script. The
# defaults preserve the current layout. Guest-side VFS paths are NOT here:
# they are kernel/nvus_paths.h and are part of the on-disk format.
: "${NOVUS_ROOT:=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
: "${NOVUS_OUT_DIR:=${NOVUS_ROOT}/out}"
: "${NOVUS_BUILD_DIR:=${NOVUS_ROOT}/build}"
: "${OVMF_DIR:=/usr/share/OVMF}"
: "${OVMF_CODE:=${OVMF_DIR}/OVMF_CODE_4M.fd}"
: "${OVMF_VARS:=${OVMF_DIR}/OVMF_VARS_4M.fd}"
