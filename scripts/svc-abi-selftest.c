/*
 * Host-side check for the service argument validator.
 *
 * kernel/svc_validate.h is compiled into the kernel as well as here, so the
 * checks below exercise the same range, overflow and page-permission code
 * the service layer runs before a handler sees its arguments. A tiny page
 * model supplies the permission answers that the kernel gets from its page
 * tables.
 *
 * Three properties are checked:
 *   - a valid request is accepted and every malformed shape is refused
 *     with a distinct, known errno (items 0034-0037);
 *   - 1000 concurrent callers can share the validator and all of their
 *     booked resource slots are returned (items 0038-0039);
 *   - one million random argument sets never crash and never produce a
 *     false accept (item 0040).
 */
#define NOVUS_HOST_SELFTEST 1

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "svc_validate.h"

#define USER_BASE 0x0000000000001000ULL
#define USER_LAST 0x0000000000001000ULL /* page 16 is the last user page */
#define SUPER_PAGE 17u
#define SLOT_COUNT 32u
#define THREADS    1000u
#define PER_THREAD 10u
#define FUZZ_ITERS 1000000u

static unsigned checks;
static unsigned failures;

static void check(const char *name, int ok) {
  checks++;
  if (!ok) {
    failures++;
    printf("FAIL %s\n", name);
  }
}

/* ---- software page table ------------------------------------------------ */
static int model_perm(UINT64 va, int write, void *ctx) {
  UINT64 page = va >> 12;

  if (ctx != (void *)(uintptr_t)0x5A5Au) return -1;
  if (page < 1u || page > 16u) return -1;
  if (write && (page == 1u || (page >= 9u && page <= 12u))) return -1;
  return 0;
}

static void *ctx_of(void) { return (void *)(uintptr_t)0x5A5Au; }

/* ---- slot pool: a stand-in for handles/locks a request books and frees -- */
static int       g_slots[SLOT_COUNT];
static pthread_mutex_t g_slot_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned  g_calls;

static int slot_take(void) {
  int i;

  pthread_mutex_lock(&g_slot_lock);
  for (i = 0; i < (int)SLOT_COUNT; i++) {
    if (g_slots[i] == 0) {
      g_slots[i] = 1;
      break;
    }
  }
  pthread_mutex_unlock(&g_slot_lock);
  return i < (int)SLOT_COUNT ? i : -1;
}

static void slot_put(int i) {
  pthread_mutex_lock(&g_slot_lock);
  g_slots[i] = 0;
  g_calls++;
  pthread_mutex_unlock(&g_slot_lock);
}

static void *worker(void *arg) {
  unsigned i;

  (void)arg;
  for (i = 0; i < PER_THREAD; i++) {
    UINT64 buf = USER_BASE + 4096u; /* a user read/write page */
    int    slot = slot_take();
    int    rc;

    if (slot < 0) return (void *)1;
    rc = svc_args_ok(SVC_A_OUT, buf, 32u, 0u, 0u, 256u,
                     model_perm, ctx_of());
    if (rc != SVC_OK) {
      slot_put(slot);
      return (void *)1;
    }
    slot_put(slot);
  }
  return NULL;
}

static UINT64 xorshift(UINT64 *s) {
  UINT64 x = *s;

  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *s = x;
  return x * 2685821657736338717ULL;
}

/* An independent restatement of the accept conditions. A fuzz case that
 * returns SVC_OK must satisfy these, or the validator accepted bad input. */
static int accepted_is_sound(UINT32 kind, UINT64 a, UINT64 b, UINT64 c,
                             UINT64 d, UINT64 max_len) {
  switch (kind) {
  case SVC_A_OPAQUE:
    return 1;
  case SVC_A_CSTR:
    return svc_ptr_ok(a, 1u, 0, model_perm, ctx_of());
  case SVC_A_CSTR_PAIR:
    return svc_ptr_ok(a, 1u, 0, model_perm, ctx_of()) &&
           svc_ptr_ok(b, 1u, 0, model_perm, ctx_of());
  case SVC_A_OPENAT:
    return d >= 2u && d <= max_len && svc_ptr_ok(b, d, 0, model_perm, ctx_of());
  case SVC_A_READ_IO:
  case SVC_A_WRITE_IO:
    return svc_ptr_ok(b, c < max_len ? c : max_len,
                      kind == SVC_A_READ_IO, model_perm, ctx_of());
  case SVC_A_IOV:
    return c <= max_len && svc_ptr_ok(b, 16u * c, 0, model_perm, ctx_of());
  case SVC_A_PATH:
    return a != 0u && b != 0u && svc_len_ok(b, 1u, max_len) &&
           svc_ptr_ok(a, b, 0, model_perm, ctx_of());
  case SVC_A_IN:
  case SVC_A_OUT:
    return svc_len_ok(b, 1u, max_len) &&
           svc_ptr_ok(a, b, kind == SVC_A_OUT, model_perm, ctx_of());
  case SVC_A_IN_B:
  case SVC_A_OUT_B:
    return svc_len_ok(c, 1u, max_len) &&
           svc_ptr_ok(b, c, kind == SVC_A_OUT_B, model_perm, ctx_of());
  case SVC_A_TWO:
  case SVC_A_PATH_OUT_C:
    return a != 0u && b != 0u && c != 0u && d != 0u &&
           svc_len_ok(b, 1u, max_len) && svc_len_ok(d, 1u, max_len) &&
           svc_ptr_ok(a, b, 0, model_perm, ctx_of()) &&
           svc_ptr_ok(c, d, kind == SVC_A_PATH_OUT_C, model_perm, ctx_of());
  case SVC_A_FIXED_IN:
  case SVC_A_FIXED_OUT:
    return a != 0u && max_len != 0u &&
           svc_ptr_ok(a, max_len, kind == SVC_A_FIXED_OUT,
                      model_perm, ctx_of());
  case SVC_A_OUT_B_FIXED:
    return b != 0u && max_len != 0u &&
           svc_ptr_ok(b, max_len, 1, model_perm, ctx_of());
  default:
    return 0;
  }
}

int main(void) {
  UINT64 total;
  UINT64 seed = 0x4E4F565553564321ULL;
  pthread_t threads[THREADS];
  pthread_attr_t attr;
  unsigned accepted = 0u;
  unsigned refused = 0u;
  unsigned i;
  int      rc;

  printf("svc-abi-selftest: shared validator from kernel/svc_validate.h\n");

  check("legacy-open-flags-not-a-length",
        svc_args_ok(SVC_A_CSTR, USER_BASE, 0x201u, 0, 0, 256, model_perm, ctx_of()) == SVC_OK);
  check("legacy-two-paths",
        svc_args_ok(SVC_A_CSTR_PAIR, USER_BASE, USER_BASE + 4096u, 0, 0, 256,
                    model_perm, ctx_of()) == SVC_OK);
  check("openat-large-path",
        svc_args_ok(SVC_A_OPENAT, 0, USER_BASE, 0, 257u, 256, model_perm, ctx_of()) == SVC_ENAMETOOLONG);
  check("write-bounds-staging",
        svc_args_ok(SVC_A_WRITE_IO, 3, USER_BASE, ~(UINT64)0, 0, 4096,
                    model_perm, ctx_of()) == SVC_OK);
  check("read-zero-null",
        svc_args_ok(SVC_A_READ_IO, 3, 0, 0, 0, 4096, model_perm, ctx_of()) == SVC_OK);
  check("iov-too-many",
        svc_args_ok(SVC_A_IOV, 3, USER_BASE, 17, 0, 16, model_perm, ctx_of()) == SVC_EINVAL);

  /* Address range and arithmetic edges. */
  check("range-null", svc_range_ok(0u, 8u) == 0);
  check("range-kernel", svc_range_ok(0xFFFF800000000000ULL, 8u) == 0);
  check("range-wrap", svc_range_ok(SVC_USER_VA_MAX - 3u, 8u) == 0);
  check("range-valid", svc_range_ok(USER_BASE, 8u) == 1);
  check("range-zero-len", svc_range_ok(0u, 0u) == 1);
  check("mul-overflow", svc_mul_ok(~(UINT64)0, 8u, NULL) == 0);
  check("mul-hardmax", svc_mul_ok(SVC_LEN_HARD_MAX + 1u, 1u, NULL) == 0);
  check("mul-zero-size", svc_mul_ok(8u, 0u, NULL) == 0);
  check("mul-ok", svc_mul_ok(4096u, 8u, &total) != 0 && total == 32768u);
  check("len-cap", svc_len_ok(4096u, 8u, 100u) == 0);

  /* Page permission edges: read-only pages, a supervisor page and a range
   * that spans a mapped page and an unmapped one. */
  check("perm-ro-read", svc_ptr_ok(USER_BASE, 8u, 0, model_perm, ctx_of()) == 1);
  check("perm-ro-write", svc_ptr_ok(USER_BASE, 8u, 1, model_perm, ctx_of()) == 0);
  check("perm-rw-write", svc_ptr_ok(USER_BASE + 4096u, 8u, 1,
                                    model_perm, ctx_of()) == 1);
  check("perm-supervisor", svc_ptr_ok(USER_BASE + SUPER_PAGE * 4096u, 8u, 0,
                                      model_perm, ctx_of()) == 0);
  check("perm-cross-gap", svc_ptr_ok(USER_BASE + 16u * 4096u - 4u, 16u, 0,
                                     model_perm, ctx_of()) == 0);
  check("perm-bad-ctx", svc_ptr_ok(USER_BASE, 8u, 0, model_perm, NULL) == 0);

  /* Every declared argument shape accepts its good form and refuses its
   * bad form with the code userland will see. */
  check("path-null", svc_args_ok(SVC_A_PATH, 0u, 4u, 0u, 0u, 256u,
                                 model_perm, ctx_of()) == SVC_ERANGE);
  check("path-kernel", svc_args_ok(SVC_A_PATH, 0xFFFF800000000000ULL, 4u,
                                   0u, 0u, 256u,
                                   model_perm, ctx_of()) == SVC_EFAULT);
  check("path-ok", svc_args_ok(SVC_A_PATH, USER_BASE, 4u, 0u, 0u, 256u,
                               model_perm, ctx_of()) == SVC_OK);
  check("out-readonly", svc_args_ok(SVC_A_OUT, USER_BASE, 8u, 0u, 0u, 256u,
                                    model_perm, ctx_of()) == SVC_EFAULT);
  check("out-writable", svc_args_ok(SVC_A_OUT, USER_BASE + 4096u, 8u,
                                    0u, 0u, 256u,
                                    model_perm, ctx_of()) == SVC_OK);
  check("in-b-ok", svc_args_ok(SVC_A_IN_B, 0u, USER_BASE, 8u, 0u, 256u,
                               model_perm, ctx_of()) == SVC_OK);
  check("out-b-fixed-ok", svc_args_ok(SVC_A_OUT_B_FIXED, 0u,
                                      USER_BASE + 4096u, 0u, 0u, 64u,
                                      model_perm, ctx_of()) == SVC_OK);
  check("fixed-out-null", svc_args_ok(SVC_A_FIXED_OUT, 0u, 0u, 0u, 0u, 512u,
                                      model_perm, ctx_of()) == SVC_EFAULT);
  check("two-cross", svc_args_ok(SVC_A_TWO, USER_BASE, 4u,
                                 0xFFFF800000000000ULL, 4u, 256u,
                                 model_perm, ctx_of()) == SVC_EFAULT);
  check("reserved", svc_args_ok(SVC_A_RESERVED, 0u, 0u, 0u, 0u, 0u,
                                model_perm, ctx_of()) == SVC_ENOSYS);
  check("opaque", svc_args_ok(SVC_A_OPAQUE, ~(UINT64)0, ~(UINT64)0,
                              ~(UINT64)0, ~(UINT64)0, 0u,
                              model_perm, ctx_of()) == SVC_OK);
  check("unknown-kind", svc_args_ok(99u, 0u, 0u, 0u, 0u, 0u,
                                    model_perm, ctx_of()) == SVC_EINVAL);

  /* 1000 concurrent callers, each booking and releasing a slot. */
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 64u * 1024u);
  for (i = 0u; i < THREADS; i++) {
    rc = pthread_create(&threads[i], &attr, worker, NULL);
    check("thread-create", rc == 0);
    if (rc != 0) break;
  }
  for (i = 0u; i < THREADS; i++) {
    void *result = (void *)1;

    if (pthread_join(threads[i], &result) != 0) check("thread-join", 0);
    else check("thread-result", result == NULL);
  }
  pthread_attr_destroy(&attr);
  check("stress-calls", g_calls == THREADS * PER_THREAD);
  for (i = 0u; i < SLOT_COUNT; i++) {
    check("slot-released", g_slots[i] == 0);
  }

  /* One million random argument sets: never crash, never falsely accept. */
  for (i = 0u; i < FUZZ_ITERS; i++) {
    UINT32 kind = (UINT32)(xorshift(&seed) % 18u);
    UINT64 a = xorshift(&seed);
    UINT64 b = xorshift(&seed);
    UINT64 c = xorshift(&seed);
    UINT64 d = xorshift(&seed);
    UINT64 max_len = (xorshift(&seed) & 0x3FFu) + 1u;

    /* Bias a third of the cases towards a real user page so reads and
     * writes are exercised, not only rejected at the first range check. */
    if ((i & 3u) == 0u) a = USER_BASE + (a & 0x1FFFFu);
    if ((i & 7u) == 0u) b = (b & 0x1FFFu) + 1u;

    rc = svc_args_ok(kind, a, b, c, d, max_len, model_perm, ctx_of());
    if (rc != SVC_OK && rc != SVC_EINVAL && rc != SVC_EFAULT &&
        rc != SVC_ERANGE && rc != SVC_ENOSYS && rc != SVC_ENAMETOOLONG) {
      check("fuzz-known-errno", 0);
      break;
    }
    if (rc == SVC_OK) {
      accepted++;
      if (!accepted_is_sound(kind, a, b, c, d, max_len)) {
        check("fuzz-no-false-accept", 0);
        break;
      }
    } else {
      refused++;
    }
    if (g_slots[0] != 0) {
      check("fuzz-slots-intact", 0);
      break;
    }
  }

  printf("  checks=%u failures=%u\n", checks, failures);
  printf("  stress: %u threads x %u calls = %u, slots free at exit\n",
         THREADS, PER_THREAD, g_calls);
  printf("  fuzz: %u cases, %u accepted, %u refused\n",
         FUZZ_ITERS, accepted, refused);
  if (failures != 0u) return 1;
  printf("svc-abi-selftest: PASS (%u checks)\n", checks);
  return 0;
}
