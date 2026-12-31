/**
 * Novus OS - LZNT1 decoder. See fs/ntfs/lznt1.h for the format.
 */
#include "lznt1.h"

#define LZ_SIG 3u

static UINT16 lz_le16(const UINT8 *p) {
  return (UINT16)(p[0] | ((UINT32)p[1] << 8));
}

int lznt1_decompress(const UINT8 *src, UINT32 slen, UINT8 *dst, UINT32 dcap,
                     UINT32 *out_len) {
  UINT32 sp = 0u;
  UINT32 dp = 0u;

  if (out_len == 0 || src == 0 || dst == 0) {
    return -1;
  }
  *out_len = 0u;
  while (sp < slen && dp < dcap) {
    UINT16 h;
    UINT32 pay;
    UINT32 end;
    UINT32 chunk_start;
    UINT32 chunk_end;

    /* A lone trailing byte is cluster padding, not the start of a header. */
    if (slen - sp < 2u) {
      break;
    }
    h = lz_le16(src + sp);
    sp += 2u;
    /* Zeroed cluster tail: the unit was shorter than the clusters it occupies
     * and the formatter (or the encoder) filled the rest with zeroes. */
    if (h == 0u) {
      break;
    }
    if (((h >> 12) & 7u) != LZ_SIG) {
      return -1;
    }
    pay = (UINT32)(h & 0xFFFu) + 1u;
    if (pay > slen - sp) {
      return -1; /* the chunk's payload runs past what was read */
    }
    end = sp + pay;
    if ((h & 0x8000u) == 0u) {
      /* Raw chunk: the payload is the output, byte for byte. */
      if (pay > dcap - dp) {
        return -1;
      }
      memcpy(dst + dp, src + sp, pay);
      dp += pay;
      sp = end;
      continue;
    }
    /* Compressed chunk. Back-references may only reach back into this chunk,
     * so the window starts at chunk_start, and the chunk's output can never
     * pass 4 KiB. */
    chunk_start = dp;
    chunk_end = dp + LZNT1_CHUNK_BYTES;
    if (chunk_end > dcap) {
      chunk_end = dcap;
    }
    while (sp < end && dp < chunk_end) {
      UINT8  flags = src[sp++];
      UINT32 bit;

      for (bit = 0u; bit < 8u && sp < end && dp < chunk_end; bit++) {
        if ((flags & (UINT8)(1u << bit)) != 0u) {
          UINT32 v;
          UINT32 dist;
          UINT32 n;
          UINT32 k;

          if (end - sp < 2u) {
            return -1; /* flags promised a token the chunk does not hold */
          }
          v = (UINT32)src[sp] | ((UINT32)src[sp + 1u] << 8);
          sp += 2u;
          dist = (v >> 12) + 1u;
          n = (v & 0xFFFu) + 3u;
          if (dist > dp - chunk_start) {
            return -1; /* reference before the chunk's first byte */
          }
          if (n > chunk_end - dp) {
            return -1; /* phrase would spill past the 4 KiB window */
          }
          /* Byte at a time: overlapping copies are the normal case here
           * (dist 1 repeats one byte), which a block memcpy cannot express. */
          for (k = 0u; k < n; k++) {
            dst[dp] = dst[dp - dist];
            dp++;
          }
        } else {
          dst[dp++] = src[sp++];
        }
      }
    }
    sp = end;
  }
  *out_len = dp;
  return 0;
}
