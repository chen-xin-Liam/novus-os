/* Host regression for the generated pinyin table (graphics/nd_ime_dict.c).
 *
 * graphics/nd_ime.c searches this table two ways and neither is checked
 * anywhere else:
 *
 *   lookup()          binary-searches for a syllable equal to the composing
 *                     buffer and then indexes g_ime_cand[] through
 *                     g_ime_start[] / g_ime_len[] as one contiguous run;
 *   syllable_prefix() binary-searches for *any* syllable starting with the
 *                     buffer, and refuses the keystroke when there is none -
 *                     so a syllable whose prefixes are not all present in the
 *                     table can never be typed in full.
 *
 * Both are binary searches, so the invariants they depend on (strictly
 * ascending syllables, offsets that really point at syllable i, candidate
 * runs that are contiguous and inside the flat array) have to hold in the
 * *generated* file, not just in pinyin.txt. The generator is the only thing
 * keeping them true and it had already drifted from its output: running the
 * documented `--gen` deleted both explanatory comments from the committed
 * file. This test builds the shipped table and asserts:
 *
 *   - the pool is exactly the concatenation of the syllables, offsets ascend,
 *     and nothing points past the pool;
 *   - the syllables are in strict byte order (binary-search precondition);
 *   - every candidate run is contiguous, ordered by g_ime_start/g_ime_len, and
 *     fills the flat candidate array exactly once;
 *   - every candidate is a BMP CJK codepoint, never a surrogate or zero, and
 *     no syllable lists the same character twice;
 *   - each syllable has 1..ND_IME_CANDS candidates, so the 1..6 number keys
 *     always reach the whole list;
 *   - every prefix of every syllable is accepted by the same binary search
 *     nd_ime.c uses (cross-checked against a linear scan), i.e. no syllable is
 *     unreachable by typing it letter by letter;
 *   - the phrase table is in non-decreasing pinyin order, every phrase is
 *     2..4 BMP CJK codepoints, its pinyin is a complete sequence of syllables
 *     from the table, and the common words used by the regression test exist.
 *
 * Build and run: scripts/ime-dict-selftest.sh.
 */
#include <stdio.h>
#include <string.h>

#include "../graphics/nd_ime_dict.c"

static unsigned checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

static const char *syl(unsigned i) {
  return g_ime_pool + g_ime_off[i];
}

/* Mirrors ND_IME_CANDS in graphics/nd_ime.h: the picker offers digits 1..6. */
#define CAND_SLOTS 6

/* The prefix predicate from graphics/nd_ime.c, kept textually close to it so
 * a change in that comparator shows up as a failure here. */
static int prefix_binary(const char *py) {
  UINT32 lo = 0, hi = g_ime_count, len = 0;

  while (py[len] != '\0') {
    len++;
  }
  while (lo < hi) {
    UINT32 mid = (lo + hi) / 2u;
    const char *s = g_ime_pool + g_ime_off[mid];
    UINT32 i;
    int cmp = 0;

    for (i = 0; i < len; i++) {
      if (s[i] == '\0') {
        cmp = -1;
        break;
      }
      if ((unsigned char)s[i] != (unsigned char)py[i]) {
        cmp = ((unsigned char)s[i] < (unsigned char)py[i]) ? -1 : 1;
        break;
      }
    }
    if (cmp == 0) {
      return 1;
    }
    if (cmp < 0) {
      lo = mid + 1u;
    } else {
      hi = mid;
    }
  }
  return 0;
}

static int prefix_linear(const char *py) {
  unsigned i;

  for (i = 0; i < g_ime_count; i++) {
    if (strncmp(syl(i), py, strlen(py)) == 0) {
      return 1;
    }
  }
  return 0;
}


static int find_syllable(const char *py, unsigned len) {
  unsigned i;

  for (i = 0; i < g_ime_count; i++) {
    if (strlen(syl(i)) == len && strncmp(syl(i), py, len) == 0) {
      return 1;
    }
  }
  return 0;
}

static int phrase_pinyin_segmentable(const char *py) {
  unsigned len = (unsigned)strlen(py);
  unsigned reach[64];
  unsigned i, l;

  if (len == 0u || len >= 64u) {
    return 0;
  }
  memset(reach, 0, sizeof(reach));
  reach[0] = 1u;
  for (i = 0; i <= len; i++) {
    if (!reach[i]) {
      continue;
    }
    for (l = 1u; l <= 6u && i + l <= len; l++) {
      if (find_syllable(py + i, l)) {
        reach[i + l] = 1u;
      }
    }
  }
  return reach[len] != 0u;
}

static int phrase_is(const char *py, UINT32 a, UINT32 b) {
  unsigned i;

  for (i = 0; i < g_ime_phrase_count; i++) {
    if (strcmp(g_ime_phrase_pool + g_ime_phrase_off[i], py) == 0 &&
        g_ime_phrase_len[i] == 2u &&
        g_ime_phrase_cand[g_ime_phrase_start[i]] == a &&
        g_ime_phrase_cand[g_ime_phrase_start[i] + 1u] == b) {
      return 1;
    }
  }
  return 0;
}

int main(void) {
  const unsigned pool_len = (unsigned)sizeof g_ime_pool;
  const unsigned cand_len = (unsigned)(sizeof g_ime_cand / sizeof g_ime_cand[0]);
  const unsigned ppool_len = (unsigned)sizeof g_ime_phrase_pool;
  const unsigned pcand_len = (unsigned)(sizeof g_ime_phrase_cand / sizeof g_ime_phrase_cand[0]);
  unsigned i, expect_off = 0, expect_start = 0;
  unsigned pexpect_off = 0, pexpect_start = 0;
  char buf[8];

  CHECK(g_ime_count > 0);
  /* IME_STRLEN is "pool bytes + 1" by construction: it is used as the bound
   * for the last syllable's terminating NUL. */
  CHECK(IME_STRLEN == (int)pool_len + 1);
  CHECK(cand_len > g_ime_count);

  for (i = 0; i < g_ime_count; i++) {
    const char *s = syl(i);
    unsigned n = (unsigned)strlen(s);
    unsigned j;

    /* The offset array must walk the pool syllable by syllable. */
    CHECK(g_ime_off[i] == expect_off);
    CHECK(g_ime_off[i] < pool_len);
    CHECK(n >= 1u && n <= 6u);
    CHECK(g_ime_off[i] + n < pool_len);
    CHECK(g_ime_pool[g_ime_off[i] + n] == '\0');
    expect_off += n + 1u;

    for (j = 0; j < n; j++) {
      CHECK(s[j] >= 'a' && s[j] <= 'z');
    }

    /* Strict byte order: binary search is only correct on a sorted table. */
    if (i + 1u < g_ime_count) {
      CHECK(strcmp(s, syl(i + 1u)) < 0);
    }

    /* Candidate run layout. */
    CHECK(g_ime_len[i] >= 1u);
    CHECK(g_ime_len[i] <= CAND_SLOTS);
    CHECK(g_ime_start[i] == expect_start);
    CHECK((UINT32)g_ime_start[i] + g_ime_len[i] <= cand_len);
    expect_start += g_ime_len[i];

    for (j = 0; j < g_ime_len[i]; j++) {
      UINT32 cp = g_ime_cand[g_ime_start[i] + j];
      unsigned k;

      CHECK(cp >= 0x3400u && cp <= 0x9FFFu); /* BMP CJK, Ext A included */
      CHECK(!(cp >= 0xD800u && cp <= 0xDFFFu));
      for (k = 0; k < j; k++) {
        CHECK(g_ime_cand[g_ime_start[i] + k] != cp);
      }
    }

    /* Every prefix must be accepted, or the word cannot be typed. */
    for (j = 1; j <= n; j++) {
      memcpy(buf, s, j);
      buf[j] = '\0';
      CHECK(prefix_binary(buf));
      CHECK(prefix_linear(buf) == prefix_binary(buf));
    }
  }

  CHECK(expect_off == pool_len);
  CHECK(expect_start == cand_len);

  /* Keys that are not a prefix of anything must be refused, so the buffer
   * never holds a dead string. The empty buffer is a prefix of everything by
   * construction (both searches match on the first zero bytes compared); the
   * IME only calls this after appending a letter, so it never sees one. */
  CHECK(prefix_binary(""));
  CHECK(prefix_linear(""));
  CHECK(!prefix_binary("zzz"));
  CHECK(!prefix_binary("v"));
  CHECK(!prefix_binary("bq"));

  /* ...and the single letters that do start syllables must be accepted. */
  CHECK(prefix_binary("z"));
  CHECK(prefix_binary("zh"));
  CHECK(prefix_binary("a"));

  /* Phrase table invariants. */
  CHECK(g_ime_phrase_count > 0u);
  CHECK(IME_PHRASE_STRLEN == (int)ppool_len + 1);
  for (i = 0; i < g_ime_phrase_count; i++) {
    const char *s = g_ime_phrase_pool + g_ime_phrase_off[i];
    unsigned n = (unsigned)strlen(s);
    unsigned j;

    CHECK(g_ime_phrase_off[i] == pexpect_off);
    CHECK(g_ime_phrase_off[i] < ppool_len);
    CHECK(n >= 2u && n <= 16u);
    CHECK(g_ime_phrase_off[i] + n < ppool_len);
    CHECK(g_ime_phrase_pool[g_ime_phrase_off[i] + n] == '\0');
    pexpect_off += n + 1u;
    for (j = 0; j < n; j++) {
      CHECK(s[j] >= 'a' && s[j] <= 'z');
    }
    if (i + 1u < g_ime_phrase_count) {
      CHECK(strcmp(s, g_ime_phrase_pool + g_ime_phrase_off[i + 1u]) <= 0);
    }
    CHECK(phrase_pinyin_segmentable(s));

    CHECK(g_ime_phrase_len[i] >= 2u && g_ime_phrase_len[i] <= 4u);
    CHECK(g_ime_phrase_start[i] == pexpect_start);
    CHECK((UINT32)g_ime_phrase_start[i] + g_ime_phrase_len[i] <= pcand_len);
    pexpect_start += g_ime_phrase_len[i];
    for (j = 0; j < g_ime_phrase_len[i]; j++) {
      UINT32 cp = g_ime_phrase_cand[g_ime_phrase_start[i] + j];

      CHECK(cp >= 0x3400u && cp <= 0x9FFFu);
      CHECK(!(cp >= 0xD800u && cp <= 0xDFFFu));
    }
  }
  CHECK(pexpect_off == ppool_len);
  CHECK(pexpect_start == pcand_len);
  /* The multi-syllable path must find actual words, not just single chars. */
  CHECK(phrase_is("nihao", 0x4F60u, 0x597Du));   /* 你好 */
  CHECK(phrase_is("zhongguo", 0x4E2Du, 0x56FDu)); /* 中国 */
  CHECK(phrase_is("shijie", 0x4E16u, 0x754Cu));   /* 世界 */

  printf("ime-dict: %u syllables, %u candidates, %u phrases, %u checks, %u failures\n",
         (unsigned)g_ime_count, cand_len, (unsigned)g_ime_phrase_count,
         checks, failures);
  if (failures != 0) {
    printf("ime-dict: FAILED\n");
    return 1;
  }
  printf("ime-dict: ok\n");
  return 0;
}
