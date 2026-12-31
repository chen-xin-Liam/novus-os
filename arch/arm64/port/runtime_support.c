/**
 * Novus OS - minimal freestanding memory/string primitives for the ARM64
 * UEFI applications. Clang may emit calls to memset/memcpy for structure
 * initialization even with -ffreestanding, and lld-link has no CRT.
 */
typedef unsigned long arm64_size_t;

void *memset(void *dst, int value, arm64_size_t count) {
  volatile unsigned char *p = (volatile unsigned char *)dst;
  unsigned char v = (unsigned char)value;
  while (count-- != 0ul) {
    *p++ = v;
  }
  return dst;
}

void *memcpy(void *dst, const void *src, arm64_size_t count) {
  volatile unsigned char *d = (volatile unsigned char *)dst;
  const volatile unsigned char *s = (const volatile unsigned char *)src;
  while (count-- != 0ul) {
    *d++ = *s++;
  }
  return dst;
}

void *memmove(void *dst, const void *src, arm64_size_t count) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  if (d < s) {
    while (count-- != 0ul) {
      *d++ = *s++;
    }
  } else if (d > s) {
    d += count;
    s += count;
    while (count-- != 0ul) {
      *--d = *--s;
    }
  }
  return dst;
}

int memcmp(const void *a, const void *b, arm64_size_t count) {
  const unsigned char *x = (const unsigned char *)a;
  const unsigned char *y = (const unsigned char *)b;
  while (count-- != 0ul) {
    if (*x != *y) {
      return (int)*x - (int)*y;
    }
    x++;
    y++;
  }
  return 0;
}
