/*
 * Compatibility names for the update carrier. The kernel service, shell
 * and packaging tool all use the layout documented in novu_format.h.
 * Use meta_offset to skip padding produced by pre-release writers.
 */
#ifndef NOVUS_UPDATE_H
#define NOVUS_UPDATE_H

#include "uefi.h"
#include "../security/novu/novu_format.h"

#define NOVU_LVL_OPTIONAL  UPDATE_LVL_OPTIONAL
#define NOVU_LVL_RECOMMEND UPDATE_LVL_RECOMMEND
#define NOVU_LVL_PREVIEW   UPDATE_LVL_PREVIEW
#define NOVU_LVL_URGENT    UPDATE_LVL_URGENT
#define NOVU_LVL_DEV       UPDATE_LVL_DEV

#define NOVU_F_RESUME    NOVU_F_RESUMABLE
#define NOVU_F_HOTKERNEL NOVU_F_KERNEL_HOT
#define NOVU_F_RWROPATH  NOVU_F_FORCE_RO
#define NOVU_F_REFRESHUI NOVU_F_REFRESH_DESKTOP
#define NOVU_F_SILENT    NOVU_F_REMOTE_SILENT
#define NOVU_F_FORCE     NOVU_F_SECURITY

/* On-disk offsets (byte offsets into the header). */
#define NOVU_OFF_MAGIC          0x00
#define NOVU_OFF_VER            0x04
#define NOVU_OFF_FILE_TYPE      0x08
#define NOVU_OFF_UPDATE_LEVEL   0x09
#define NOVU_OFF_REMOTE         0x0A
#define NOVU_OFF_FLAGS          0x0C
#define NOVU_OFF_TARGET_VER     0x10
#define NOVU_OFF_MIN_VER        0x18
#define NOVU_OFF_ENTRY_COUNT    0x20
#define NOVU_OFF_DELTA_COUNT    0x24
#define NOVU_OFF_META           0x28
#define NOVU_OFF_TABLE          0x30
#define NOVU_OFF_DATA           0x38
#define NOVU_OFF_SNAPSHOT       0x40
#define NOVU_OFF_SHA256         0x48
#define NOVU_OFF_SIG            0x68
#define NOVU_OFF_UUID           0x70

#define NOVU_SHA256_LEN 32u
#define NOVU_ED25519_SIG_LEN 64u
#define NOVU_UUID_LEN 8u

#endif /* NOVUS_UPDATE_H */
