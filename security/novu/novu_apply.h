#ifndef NOVUS_NOVU_APPLY_H
#define NOVUS_NOVU_APPLY_H

#include "novu_format.h"
#include "vfs.h"

#define NOVU_PACKAGE_MAX (1024u * 1024u)
#define NOVU_OS_VERSION 1u
#define NOVU_APPLY_OK           0
#define NOVU_APPLY_EDENY       -1
#define NOVU_APPLY_EMANIFEST   -2
#define NOVU_APPLY_EOOB        -3
#define NOVU_APPLY_EIO         -4
#define NOVU_APPLY_EFULL       -5
#define NOVU_APPLY_ENOBACKUP   -6
#define NOVU_APPLY_EPENDING    -7
#define NOVU_APPLY_EVERIFY     -8
#define NOVU_APPLY_EMISMATCH   -9

/* Read and verify a local carrier, then apply its manifest to the installed
 * NovusFS root. The previous file versions are durable before any target
 * changes. One completed update or an interrupted application can be undone. */
INT32 novu_apply_path(const char *path);
/* Authenticate and apply an in-memory carrier without staging extra disk blocks. */
INT32 novu_apply_buffer(UINT8 *pkg, UINT64 size);
int novu_apply_ready(void);
int novu_apply_active_uuid(const UINT8 uuid[8]);
INT32 novu_apply_undo_last(const UINT8 uuid[8]);

/* Delete the staged carrier file after its manifest has been applied, so the
 * package's blocks go back to the volume instead of sitting beside the backup
 * bank until the next update needs them. Refuses when `fs` is not the writable
 * NovusFS root. */
INT32 novu_apply_discard_package(vfs_fs_t *fs, const char *path);

/* Delete backup banks that neither the active nor the pending slot names.
 * One-level undo can only reach those two, so a third file is a copy from
 * two updates ago that nothing reads back -- yet it still owns a full
 * backup's worth of blocks. Returns the number of banks removed, or a
 * negative NOVU_APPLY_* code. */
INT32 novu_apply_release_stale_bank(vfs_fs_t *fs);

#endif
