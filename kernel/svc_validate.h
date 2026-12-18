/**
 * Novus OS - the argument-validation primitives of the service ABI.
 *
 * Every service operation receives its arguments as four raw u64 values.
 * Before a handler sees them, the service layer checks the ones that are
 * user pointers: the address must be in the user half of the address space,
 * the byte range must not wrap, a length multiplied by an element size must
 * not overflow, and every page in the range must carry the requested user
 * read/write permission.
 *
 * The checks live in this header, without any page-table dependency, so the
 * host selftest (scripts/svc-abi-selftest.c) exercises exactly the code the
 * kernel runs. The kernel supplies the page-table answer through a callback;
 * the selftest supplies a small software page model.
 */

#ifndef NOVUS_SVC_VALIDATE_H
#define NOVUS_SVC_VALIDATE_H

#ifndef NOVUS_HOST_SELFTEST
#include "uefi.h"
#else
#include <stdint.h>
typedef uint64_t UINT64;
typedef uint32_t UINT32;
typedef int64_t INT64;
#endif

#include "errno.h"

/* The canonical user range. Kernel addresses and non-canonical values are
 * refused before any page-table walk is attempted. */
#define SVC_USER_VA_MAX  0x00007FFFFFFFFFFFULL

/* No declared user buffer may exceed 64 MiB. Handlers that legitimately map
 * large regions (mmap) declare SVC_A_OPAQUE and bound themselves. */
#define SVC_LEN_HARD_MAX 0x0000000400000000ULL

/* Argument shapes registered in kernel/svc.c. OPAQUE means the handler
 * validates its own arguments; it is used for structured requests whose
 * pointer lanes depend on a sub-operation number. */
#define SVC_A_RESERVED    0u /* slot exists, operation is not callable  */
#define SVC_A_OPAQUE      1u /* handler validates                       */
#define SVC_A_PATH        2u /* a = NUL path, b = byte length           */
#define SVC_A_IN          3u /* a = read buffer, b = byte length        */
#define SVC_A_OUT         4u /* a = write buffer, b = byte length       */
#define SVC_A_IN_B        5u /* b = read buffer, c = byte length        */
#define SVC_A_OUT_B       6u /* b = write buffer, c = byte length       */
#define SVC_A_TWO         7u /* a/b and c/d are two read ranges         */
#define SVC_A_PATH_OUT_C  8u /* a/b read path, c/d write buffer         */
#define SVC_A_FIXED_IN    9u /* a = read buffer, max_len bytes          */
#define SVC_A_FIXED_OUT  10u /* a = write buffer, max_len bytes         */
#define SVC_A_OUT_B_FIXED 11u /* b = write buffer, max_len bytes        */

#define SVC_A_CSTR       12u /* a = bounded NUL string, handler scans */
#define SVC_A_CSTR_PAIR  13u /* a/b = two bounded NUL strings       */
#define SVC_A_OPENAT     14u /* b = path, d = length including NUL   */
#define SVC_A_READ_IO    15u /* b/c = output; c capped to max_len    */
#define SVC_A_WRITE_IO   16u /* b/c = input; c capped to max_len     */
#define SVC_A_IOV        17u /* b = iovec array, c = entry count     */

/** Ask whether `va` carries (P|U), and (P|U|W) when `write` is set. */
typedef int (*svc_perm_fn)(UINT64 va, int write, void *ctx);

/** True when [va, va+len) is a non-empty, non-wrapping user range. */
static inline int svc_range_ok(UINT64 va, UINT64 len) {
  if (len == 0u) return 1;
  if (va == 0u || va > SVC_USER_VA_MAX) return 0;
  return (len - 1u) <= (SVC_USER_VA_MAX - va);
}

/** True when len * size fits and stays inside the declared buffer ceiling. */
static inline int svc_mul_ok(UINT64 len, UINT64 size, UINT64 *total) {
  if (size == 0u || len > SVC_LEN_HARD_MAX) return 0;
  if (len > (~(UINT64)0) / size) return 0;
  if (total != 0) *total = len * size;
  return 1;
}

static inline int svc_len_ok(UINT64 len, UINT64 size, UINT64 max_len) {
  UINT64 total;

  if (!svc_mul_ok(len, size, &total)) return 0;
  return max_len == 0u || total <= max_len;
}

/** Walk every page touched by a range, so a gap in the middle is not missed. */
static inline int svc_ptr_ok(UINT64 va, UINT64 len, int write,
                             svc_perm_fn perm, void *ctx) {
  UINT64 done = 0u;

  if (!svc_range_ok(va, len)) return 0;
  if (perm == 0) return 1;
  while (done < len) {
    UINT64 here = va + done;

    if (perm(here, write, ctx) != 0) return 0;
    done += 4096u - (here & 0xFFFULL);
  }
  return 1;
}

/**
 * Validate the four raw arguments of one operation.
 * Returns SVC_OK, or the errno the caller will see.
 */
static inline int svc_args_ok(UINT32 kind, UINT64 a, UINT64 b, UINT64 c,
                              UINT64 d, UINT64 max_len,
                              svc_perm_fn perm, void *ctx) {
  switch (kind) {
  case SVC_A_RESERVED:
    return SVC_ENOSYS;
  case SVC_A_OPAQUE:
    return SVC_OK;
  case SVC_A_CSTR:
  case SVC_A_CSTR_PAIR:
    if (!svc_ptr_ok(a, 1u, 0, perm, ctx) ||
        (kind == SVC_A_CSTR_PAIR && !svc_ptr_ok(b, 1u, 0, perm, ctx)))
      return SVC_EFAULT;
    return SVC_OK;
  case SVC_A_OPENAT:
    if (d < 2u) return SVC_EINVAL;
    if (d > max_len) return SVC_ENAMETOOLONG;
    return svc_ptr_ok(b, d, 0, perm, ctx) ? SVC_OK : SVC_EFAULT;
  case SVC_A_READ_IO:
  case SVC_A_WRITE_IO:
    if (c > max_len) c = max_len;
    return svc_ptr_ok(b, c, kind == SVC_A_READ_IO, perm, ctx) ? SVC_OK : SVC_EFAULT;
  case SVC_A_IOV:
    if (c > max_len) return SVC_EINVAL;
    return svc_ptr_ok(b, c * 16u, 0, perm, ctx) ? SVC_OK : SVC_EFAULT;
  case SVC_A_PATH:
    if (a == 0u || b == 0u || !svc_len_ok(b, 1u, max_len)) return SVC_ERANGE;
    return svc_ptr_ok(a, b, 0, perm, ctx) ? SVC_OK : SVC_EFAULT;
  case SVC_A_IN:
  case SVC_A_OUT: {
    int write = (kind == SVC_A_OUT);

    if (!svc_len_ok(b, 1u, max_len)) return SVC_ERANGE;
    return svc_ptr_ok(a, b, write, perm, ctx) ? SVC_OK : SVC_EFAULT;
  }
  case SVC_A_IN_B:
  case SVC_A_OUT_B: {
    int write = (kind == SVC_A_OUT_B);

    if (!svc_len_ok(c, 1u, max_len)) return SVC_ERANGE;
    return svc_ptr_ok(b, c, write, perm, ctx) ? SVC_OK : SVC_EFAULT;
  }
  case SVC_A_TWO:
    if (a == 0u || b == 0u || c == 0u || d == 0u ||
        !svc_len_ok(b, 1u, max_len) || !svc_len_ok(d, 1u, max_len)) {
      return SVC_ERANGE;
    }
    if (!svc_ptr_ok(a, b, 0, perm, ctx) ||
        !svc_ptr_ok(c, d, 0, perm, ctx)) return SVC_EFAULT;
    return SVC_OK;
  case SVC_A_PATH_OUT_C:
    if (a == 0u || b == 0u || c == 0u || d == 0u ||
        !svc_len_ok(b, 1u, max_len) || !svc_len_ok(d, 1u, max_len)) {
      return SVC_ERANGE;
    }
    if (!svc_ptr_ok(a, b, 0, perm, ctx) ||
        !svc_ptr_ok(c, d, 1, perm, ctx)) return SVC_EFAULT;
    return SVC_OK;
  case SVC_A_FIXED_IN:
  case SVC_A_FIXED_OUT: {
    int write = (kind == SVC_A_FIXED_OUT);

    if (a == 0u || max_len == 0u) return SVC_EFAULT;
    return svc_ptr_ok(a, max_len, write, perm, ctx) ? SVC_OK : SVC_EFAULT;
  }
  case SVC_A_OUT_B_FIXED:
    if (b == 0u || max_len == 0u) return SVC_EFAULT;
    return svc_ptr_ok(b, max_len, 1, perm, ctx) ? SVC_OK : SVC_EFAULT;
  default:
    return SVC_EINVAL;
  }
}

#endif /* NOVUS_SVC_VALIDATE_H */
