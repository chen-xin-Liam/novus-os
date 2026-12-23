/**
 * Novus OS - Terms of Use acceptance state.
 *
 * Acceptance is recorded once during first-boot setup (OOBE) and by the
 * graphical installer, then persists in /Novus/kernel/core/terms.cfg with a
 * copy of the terms version. A terms version bump invalidates an older
 * acceptance so the new text is presented again. Live ISO boots have no
 * persistent root and are treated as already accepted.
 */
#ifndef NOVUS_TERMS_H
#define NOVUS_TERMS_H

#include "uefi.h"

/* Load the persisted acceptance on a persistent root. Call after vfs_root(). */
void terms_init(void);

/* 1 when the current terms version has been accepted. */
int terms_accepted(void);

/* Record acceptance of the current terms version. */
void terms_accept(void);

/* True when this boot has no persistent root to accept terms on. */
int terms_live(void);

#endif /* NOVUS_TERMS_H */
