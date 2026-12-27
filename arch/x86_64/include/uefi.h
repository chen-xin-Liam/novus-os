/**
 * Novus OS - x86_64 binding for the shared UEFI definitions.
 *
 * The protocol surface itself is architecture neutral and lives in
 * include/uefi/uefi.h so the ARM64 port can share it; this header only
 * anchors the x86_64 include path that the rest of the tree expects.
 */

#ifndef NOVUS_ARCH_X86_64_UEFI_H
#define NOVUS_ARCH_X86_64_UEFI_H

/* Relative on purpose: several builds (the Rust bridge, the host self
 * tests) compile with -Iarch/x86_64/include alone, so the shared header
 * must be reachable without an extra -I on the command line. */
#include "../../../include/uefi/uefi.h"

#endif /* NOVUS_ARCH_X86_64_UEFI_H */
