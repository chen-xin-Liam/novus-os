/* Host regression for the generated UI string table (graphics/nd_lang_dict.c).
 *
 * The renderer translates every string it draws through nd_lang_tr(), and the
 * table behind it is binary-searched by UTF-8 bytes (graphics/nd_font.c,
 * graphics/nd_core.c). Binary search is only correct on a *sorted* array, so
 * two properties have to hold at all times or the English UI silently keeps
 * Chinese text:
 *
 *   1. the keys are in strictly ascending unsigned-byte order;
 *   2. every key in the table is found by the lookup that searches it.
 *
 * Neither was true. The table is generated, but one entry was hand-added
 * ("已切换到该应用", the toast the settings app raises when you pick a running
 * window) in the wrong place - after "已在运行" instead of two entries
 * earlier - and the lookup that was also hand-rewritten to a closed range
 * (`hi = mid - 1` over size_t) wrapped to SIZE_MAX for any key that sorts
 * before the first entry, reading g_pairs[] around index 2^63. The hand-added
 * row was not in strings.toml either, so regenerating the table dropped it and
 * that toast lost its English text instead.
 *
 * This test builds the shipped table and the shipped lookup, then:
 *   - checks the strict ordering (this is what catches a hand-added row),
 *   - proves every published key resolves to its own English string,
 *   - feeds the keys that sort before the first entry ("" and whitespace) and
 *     the first table key's predecessor, which is the range that used to walk
 *     off the array,
 *   - drives nd_lang_tr() in both languages so the gate in front of the table
 *     is covered too.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The table and the lookup are one translation unit; the accessors in
 * nd_lang.c are the ones the renderer calls. */
#include "../graphics/nd_lang_dict.c"

static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

static int bytes_cmp(const char *a, const char *b) {
  const unsigned char *pa = (const unsigned char *)a;
  const unsigned char *pb = (const unsigned char *)b;

  while (*pa != 0 && *pa == *pb) {
    pa++;
    pb++;
  }
  return (int)*pa - (int)*pb;
}

/* The lookup has to hand the source text back for anything it does not know:
 * the UI must never receive a null pointer to draw. */
static void check_untranslated(const char *key) {
  const char *got = nd_lang_lookup(key);

  CHECK(got == key);
}

int main(void) {
  size_t i;

  CHECK(ND_PAIR_COUNT > 0u);

  /* ---- 1. strict ascending order, compared the way the search does ------ */
  for (i = 1u; i < ND_PAIR_COUNT; i++) {
    if (bytes_cmp(g_pairs[i - 1u].zh, g_pairs[i].zh) >= 0) {
      fprintf(stderr, "order: \"%s\" is not before \"%s\"\n",
              g_pairs[i - 1u].zh, g_pairs[i].zh);
      CHECK(0);
    }
  }

  /* ---- 2. every key resolves to its own row ----------------------------- */
  for (i = 0u; i < ND_PAIR_COUNT; i++) {
    const char *en = nd_lang_lookup(g_pairs[i].zh);

    if (en != g_pairs[i].en) {
      fprintf(stderr, "lookup: \"%s\" -> %s\n", g_pairs[i].zh,
              (en == g_pairs[i].zh) ? "itself (not found)" : "another row");
      CHECK(0);
    }
  }

  /* ---- 3. keys below the first row -------------------------------------- */
  /* The empty string sorts before every table key, and the old closed-range
   * search turned that into a read at g_pairs[SIZE_MAX / 2]. */
  check_untranslated("");
  check_untranslated(" ");
  check_untranslated("  ");
  check_untranslated("\t");
  /* A whole key that is shorter than another one but sorts first. */
  check_untranslated("   bad");

  /* ---- 4. unknown text is handed back untouched ------------------------- */
  check_untranslated("不存在的字符串");
  check_untranslated("zzz");
  CHECK(nd_lang_lookup(NULL) == NULL);

  /* ---- 5. known strings, including the ones the broken table list lost --- */
  CHECK(strcmp(nd_lang_lookup("已固定"), "Pinned") == 0);
  CHECK(strcmp(nd_lang_lookup("已在运行"), "Already running") == 0);
  /* The row that used to be hand-added after "已在运行" and reachable from
   * neither side of the split: it has to be in strings.toml and in order. */
  CHECK(strcmp(nd_lang_lookup("已切换到该应用"),
               "Switched to the running app") == 0);
  CHECK(strcmp(nd_lang_lookup("取消"), "Cancel") == 0);
  CHECK(strcmp(nd_lang_lookup("（空）"), "(empty)") == 0);

  /* ---- 6. the language gate in front of the table ----------------------- */
  nd_lang_init(ND_LANG_ZH);
  CHECK(nd_lang_get() == ND_LANG_ZH);
  {
    const char *zh = "已固定";

    CHECK(nd_lang_tr(zh) == zh); /* Chinese mode: the table is not touched */
  }

  {
    UINT32 before = nd_lang_version();

    nd_lang_init(ND_LANG_EN);
    CHECK(nd_lang_get() == ND_LANG_EN);
    CHECK(nd_lang_version() == before); /* init is not a switch */
    CHECK(strcmp(nd_lang_tr("已固定"), "Pinned") == 0);
    CHECK(strcmp(nd_lang_tr("不存在的字符串"), "不存在的字符串") == 0);
    CHECK(strcmp(nd_lang_tr(""), "") == 0);
    CHECK(nd_lang_tr(NULL) == NULL);

    nd_lang_set(ND_LANG_ZH);
    CHECK(nd_lang_version() == before + 1u);
    CHECK(strcmp(nd_lang_tr("已固定"), "已固定") == 0);

    /* A refused value must not bump the version or change the language. */
    nd_lang_set(7u);
    CHECK(nd_lang_get() == ND_LANG_ZH);
    CHECK(nd_lang_version() == before + 1u);
  }

  fprintf(stderr, "[LANG-DICT] %u checks, %u failures (%u strings)\n",
          checks, failures, (unsigned)ND_PAIR_COUNT);
  return failures == 0u ? 0 : 1;
}
