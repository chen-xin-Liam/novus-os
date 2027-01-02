/**
 * Novus OS - UI language state and language pack registry (M11).
 *
 * One active pack is selected by a numeric id. The built-in strings remain
 * paired next to the drawing code:
 *
 *     nd_text(s, x, y, ND_L("磁盘", "Disk"), color, scale);
 *
 * `ND_L` resolves at draw time through the active pack, falling back to the
 * explicit English argument and then the source, so a language change only
 * needs a repaint, not a restart or a rebuild of the widget tree.
 *
 * The generated registry in nd_lang_dict.c is the single source of truth
 * for pack metadata and translations (built from tools/langgen/strings*.toml
 * and tools/langgen/packs/<code>.toml). Clients reach the switch through
 * SYSINFO_REQ_LANG (0x030F); the value is persisted by kernel/lang.c on a
 * persistent root.
 */

#ifndef NOVUS_ND_LANG_H
#define NOVUS_ND_LANG_H

#include "uefi.h"

/* Numeric ids match the generated pack order in tools/langgen/langgen.py. */
#define ND_LANG_ZH    0u  /* zh-CN, source strings */
#define ND_LANG_EN    1u  /* en-US */
#define ND_LANG_JA    2u  /* ja-JP */
#define ND_LANG_ZH_TW 3u  /* zh-TW */
#define ND_LANG_COUNT 4u

void        nd_lang_init(UINT32 lang);
UINT32      nd_lang_get(void);
void        nd_lang_set(UINT32 lang);
UINT32      nd_lang_version(void);
const char *nd_lang_pick(const char *zh, const char *en);

/* Generated registry: list packs and their metadata. Invalid ids return
 * NULL. */
UINT32      nd_lang_pack_count(void);
const char *nd_lang_pack_code(UINT32 lang);
const char *nd_lang_pack_native(UINT32 lang);
const char *nd_lang_pack_english(UINT32 lang);
UINT32      nd_lang_by_code(const char *code);

/* Translation of a Chinese source string through a pack, then en-US, then
 * the source unchanged, so callers never have to check or receive NULL
 * (except for a NULL input, which stays NULL). */
const char *nd_lang_translate(UINT32 lang, const char *zh);

/* Legacy English lookup kept for callers and the generated-table test:
 * English translation when present, otherwise the source unchanged. */
const char *nd_lang_lookup(const char *zh);
const char *nd_lang_tr(const char *zh);

/* Argument evaluation is harmless on both branches (string literals). */
#define ND_L(zh, en) nd_lang_pick((zh), (en))

#endif /* NOVUS_ND_LANG_H */
