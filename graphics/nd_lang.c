/**
 * Novus OS - UI language state.
 *
 * Version starts at 1 so a client that records 0 on startup always sees
 * the first real value as a change; every switch bumps it once.
 */

#include "nd_lang.h"

static UINT32 g_lang;
static UINT32 g_version = 1u;

void nd_lang_init(UINT32 lang) {
  if (lang >= ND_LANG_COUNT) {
    lang = ND_LANG_ZH;
  }
  g_lang = lang;
}

UINT32 nd_lang_get(void) { return g_lang; }

void nd_lang_set(UINT32 lang) {
  if (lang >= ND_LANG_COUNT || lang == g_lang) {
    return;
  }
  g_lang = lang;
  g_version++;
}

UINT32 nd_lang_version(void) { return g_version; }

/* Inline pair: source + explicit English text. Non-English packs consult
 * the generated registry; a missing entry falls back to the explicit
 * English argument so the label never blanks. */
const char *nd_lang_pick(const char *zh, const char *en) {
  const char *t;

  if (g_lang == ND_LANG_ZH) {
    return (zh != 0) ? zh : en;
  }
  if (g_lang == ND_LANG_EN) {
    return (en != 0) ? en : zh;
  }
  if (zh != 0) {
    t = nd_lang_translate(g_lang, zh);
    if (t != 0 && t != zh) {
      return t;
    }
  }
  if (en != 0) {
    return en;
  }
  return (zh != 0) ? zh : "";
}

const char *nd_lang_tr(const char *zh) {
  return nd_lang_translate(g_lang, zh);
}
