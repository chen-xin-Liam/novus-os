/* Freestanding declarations for vendored single-header decoders.  The
 * player codec wrapper supplies its own allocator (a vmem arena) and the
 * Rust runtime/compiler_builtins already provide memcpy/memset. */
#ifndef NOVUS_THIRD_PARTY_STDLIB_H
#define NOVUS_THIRD_PARTY_STDLIB_H
#include <stddef.h>
void *malloc(size_t n);
void *realloc(void *p, size_t n);
void free(void *p);
#endif
