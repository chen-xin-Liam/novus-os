/* Host regression for the LZNT1 decoder (fs/ntfs/lznt1.c).
 *
 * The decoder is what turns an NTFS compressed $DATA stream into file bytes.
 * Before it existed the driver refused such a file outright; what this test
 * pins down is that the decoder produces the bytes the format says it should,
 * and that it refuses - rather than half-delivers - every malformed shape:
 *
 *   - raw chunks (payload is the output) and compressed chunks (flag byte, then
 *     eight tokens, back-references may only reach inside their own 4 KiB
 *     chunk);
 *   - the phrase that fills a whole chunk (literal + 4095-byte repetition),
 *     which is the shape the NTFS fixture uses;
 *   - zero padding after the last chunk, which is how a compression unit fills
 *     the clusters it occupies;
 *   - a chunk header without the 0b011 signature, a payload that runs past the
 *     bytes given, a back-reference before the chunk's first byte, a phrase that
 *     would spill past the 4 KiB window, a reference into a previous chunk, and
 *     an output buffer smaller than the data.
 *
 * Every stream here is built by hand, byte for byte, so a failure names the
 * format rule that broke, not a fixture's accident.
 */
#include <stdio.h>
#include <string.h>

#include "lznt1.h"

static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

/* A chunk header: payload length - 1, signature 0b011, optional compressed bit. */
static UINT32 put_hdr(UINT8 *p, UINT32 payload, int compressed) {
  UINT16 h = (UINT16)(0x3000u | (payload - 1u) |
                      (compressed ? 0x8000u : 0u));

  p[0] = (UINT8)(h & 0xFFu);
  p[1] = (UINT8)(h >> 8);
  return 2u;
}

int main(void) {
  static UINT8 src[16384];
  static UINT8 out[16384];
  UINT32      n;
  UINT32      o;
  UINT32      i;

  /* ---- 1. raw chunk: the payload is the output, byte for byte ------------ */
  o = put_hdr(src, 4u, 0);
  memcpy(src + o, "ABCD", 4u);
  n = 0xFFFFFFFFu;
  memset(out, 0, sizeof(out));
  CHECK(lznt1_decompress(src, o + 4u, out, sizeof(out), &n) == 0);
  CHECK(n == 4u);
  CHECK(memcmp(out, "ABCD", 4u) == 0);

  /* ---- 2. compressed chunk of pure literals ------------------------------ */
  o = put_hdr(src, 9u, 1);
  src[o++] = 0x00u; /* eight literals, no phrases */
  for (i = 0u; i < 8u; i++) {
    src[o++] = (UINT8)('a' + i);
  }
  n = 0;
  memset(out, 0, sizeof(out));
  CHECK(lznt1_decompress(src, o, out, sizeof(out), &n) == 0);
  CHECK(n == 8u);
  CHECK(memcmp(out, "abcdefgh", 8u) == 0);

  /* ---- 3. one literal then a back-reference over it ---------------------- */
  o = put_hdr(src, 4u, 1);
  src[o++] = 0x02u; /* token 1 literal, token 2 phrase */
  src[o++] = 'A';
  src[o++] = 0x02u; /* length 5 - 3 */
  src[o++] = 0x00u; /* distance 1 - 1 */
  n = 0;
  memset(out, 0, sizeof(out));
  CHECK(lznt1_decompress(src, o, out, sizeof(out), &n) == 0);
  CHECK(n == 6u);
  CHECK(memcmp(out, "AAAAAA", 6u) == 0);

  /* ---- 4. zero padding after the last chunk is not an error -------------- */
  {
    UINT32 at = o;

    memset(src + at, 0, 4u);
    n = 0;
    memset(out, 0, sizeof(out));
    CHECK(lznt1_decompress(src, at + 4u, out, sizeof(out), &n) == 0);
    CHECK(n == 6u);
    CHECK(memcmp(out, "AAAAAA", 6u) == 0);
  }

  /* ---- 5. a chunk header without the signature is refused ---------------- */
  src[0] = 0x03u;
  src[1] = 0x70u; /* signature bits 0b111 */
  n = 0;
  CHECK(lznt1_decompress(src, 2u, out, sizeof(out), &n) == -1);

  /* ---- 6. a payload that runs past the bytes given is refused ------------ */
  src[0] = 0xFFu;
  src[1] = 0xB0u; /* claims 256 payload bytes */
  src[2] = 0x00u;
  src[3] = 0x00u;
  n = 0;
  CHECK(lznt1_decompress(src, 4u, out, sizeof(out), &n) == -1);

  /* ---- 7. a back-reference before the chunk's first byte is refused ------ */
  o = put_hdr(src, 3u, 1);
  src[o++] = 0x01u; /* token 1 is a phrase ... */
  src[o++] = 0x00u;
  src[o++] = 0x00u; /* ... pointing one byte before the chunk start */
  n = 0;
  CHECK(lznt1_decompress(src, o, out, sizeof(out), &n) == -1);

  /* ---- 8. a phrase that would spill past the 4 KiB window is refused ----- */
  o = put_hdr(src, 4u, 1);
  src[o++] = 0x02u;
  src[o++] = 'A';
  src[o++] = 0xFFu; /* length 4098 - more than one more chunk can hold */
  src[o++] = 0x0Fu;
  n = 0;
  CHECK(lznt1_decompress(src, o, out, sizeof(out), &n) == -1);

  /* ---- 9. an output buffer too small for the data is refused ------------- */
  o = put_hdr(src, 4u, 0);
  memcpy(src + o, "ABCD", 4u);
  n = 0;
  CHECK(lznt1_decompress(src, o + 4u, out, 3u, &n) == -1);

  /* ---- 10. the phrase that fills a whole chunk --------------------------
   * Literal 'Z' then 4095 more: the shape the NTFS fixture writes, and the
   * only one where the chunk's output lands exactly on its 4096-byte edge. */
  o = put_hdr(src, 4u, 1);
  src[o++] = 0x02u;
  src[o++] = 'Z';
  src[o++] = 0xFCu; /* length 4095 - 3 */
  src[o++] = 0x0Fu; /* distance 1 - 1 */
  n = 0;
  memset(out, 0, sizeof(out));
  CHECK(lznt1_decompress(src, o, out, sizeof(out), &n) == 0);
  CHECK(n == 4096u);
  CHECK(out[0] == 'Z' && out[4095] == 'Z');
  {
    UINT32 bad = 0u;

    for (i = 0u; i < 4096u; i++) {
      if (out[i] != 'Z') {
        bad++;
      }
    }
    CHECK(bad == 0u);
  }

  /* ---- 11. two raw chunks: the decoder keeps going past the first -------- */
  o = 0u;
  for (i = 0u; i < 2u; i++) {
    o += put_hdr(src + o, 4096u, 0);
    memset(src + o, (int)('X' + i), 4096u);
    o += 4096u;
  }
  n = 0;
  memset(out, 0, sizeof(out));
  CHECK(lznt1_decompress(src, o, out, sizeof(out), &n) == 0);
  CHECK(n == 8192u);
  CHECK(out[0] == 'X' && out[4095] == 'X');
  CHECK(out[4096] == 'Y' && out[8191] == 'Y');

  /* ---- 12. a reference into the *previous* chunk is refused --------------
   * Back-references are chunk-local by definition; letting one reach further
   * back would decode real files wrongly on a stream the encoder never
   * produced, so the window check has to be per chunk. */
  o = put_hdr(src, 4u, 0);
  memcpy(src + o, "AAAA", 4u);
  o += 4u;
  o += put_hdr(src + o, 3u, 1);
  src[o++] = 0x01u;
  src[o++] = 0x02u; /* length 5 */
  src[o++] = 0x00u; /* distance 1 */
  n = 0;
  CHECK(lznt1_decompress(src, o, out, sizeof(out), &n) == -1);

  /* ---- 13. no input, no output, no complaint ----------------------------- */
  n = 0xFFFFFFFFu;
  CHECK(lznt1_decompress(src, 0u, out, sizeof(out), &n) == 0);
  CHECK(n == 0u);

  printf("lznt1 selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
