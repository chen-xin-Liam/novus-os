#ifndef NOVUS_NOVU_APPLY_H
#define NOVUS_NOVU_APPLY_H

#include "novu_format.h"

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
INT32 novu_apply_undo_last(const UINT8 uuid[8]);

#endif
