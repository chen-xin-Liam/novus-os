/* Host-side check for mouse/keyboard input settings and input.cfg persistence.
 *
 * Covers: defaults, range validation, version bumps, button swapping,
 * pointer speed/acceleration with fractional carry, repeat delay ticks,
 * text config parse/serialise round-trip, and fixed-size input.cfg
 * persistence with missing/corrupt/failed-write/Live fallbacks.
 *
 * Build/run: scripts/inputcfg-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "uefi.h"
#include "nd_inputcfg.h"
#include "input_cfg.h"
#include "nvus_paths.h"
#include "vfs.h"

static vfs_fs_t g_fake_fs;
static char     g_file[INPUT_CFG_BYTES];
static int      g_present;
static int      g_persistent = 1;
static int      g_write_fail;
static UINT32   g_writes;
static UINT32   checks;
static UINT32   failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_dec(UINT64 v) { (void)v; }
void kputs_hex(UINT64 v) { (void)v; }

vfs_fs_t *vfs_root(void) { return &g_fake_fs; }
int vfs_root_persistent(void) { return g_persistent; }

int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_INPUT_CFG_FILE) != 0) {
    return -1;
  }
  if (!g_present || len != INPUT_CFG_BYTES || len > sizeof(g_file)) {
    return -1;
  }
  memcpy(buf, g_file, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_INPUT_CFG_FILE) != 0) {
    return -1;
  }
  if (g_write_fail || len != INPUT_CFG_BYTES || len > sizeof(g_file)) {
    return -1;
  }
  memcpy(g_file, buf, len);
  g_present = 1;
  g_writes++;
  return 0;
}

static void reset_medium(int present, int persistent) {
  memset(&g_fake_fs, 0, sizeof(g_fake_fs));
  memset(g_file, 0, sizeof(g_file));
  g_present = present;
  g_persistent = persistent;
  g_write_fail = 0;
  g_writes = 0;
}

int main(void) {
  char   text[512];
  char   small[24];
  UINT32 ver;
  INT32  ox = 0;
  INT32  oy = 0;
  int    n;

  /* ---- defaults ------------------------------------------------------ */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_get()->speed == 100u);
  CHECK(nd_inputcfg_get()->accel == 0u);
  CHECK(nd_inputcfg_get()->repeat_delay_ms == 500u);
  CHECK(nd_inputcfg_get()->swap_buttons == 0u);
  CHECK(nd_inputcfg_version() == 1u);
  CHECK(nd_inputcfg_repeat_ticks() == 50u);
  CHECK(nd_inputcfg_repeat_interval_ticks() == 4u);

  /* ---- validation and version bumps --------------------------------- */
  ver = nd_inputcfg_version();
  CHECK(nd_inputcfg_set_speed(100u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_version() == ver); /* unchanged value: no bump */
  CHECK(nd_inputcfg_set_speed(20u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_version() == ver + 1u);
  CHECK(nd_inputcfg_set_speed(400u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set_speed(19u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_set_speed(401u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_get()->speed == 400u);
  CHECK(nd_inputcfg_set_accel(100u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set_accel(101u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_get()->accel == 100u);
  CHECK(nd_inputcfg_set_repeat_delay(100u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_repeat_ticks() == 10u);
  CHECK(nd_inputcfg_set_repeat_delay(155u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_repeat_ticks() == 16u); /* rounded up to a 10 ms tick */
  CHECK(nd_inputcfg_set_repeat_delay(99u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_set_repeat_delay(2001u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_set_repeat_delay(2000u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_repeat_ticks() == 200u);
  CHECK(nd_inputcfg_set_swap_buttons(1) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_get()->swap_buttons == 1u);
  CHECK(nd_inputcfg_set(ND_INPUTCFG_ID_SWAP_BUTTONS, 2u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_set(ND_INPUTCFG_ID_SPEED, 150u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set(99u, 1u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_get()->speed == 150u);

  /* ---- button swapping ---------------------------------------------- */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_map_buttons(0x01u) == 0x01u);
  CHECK(nd_inputcfg_map_buttons(0x02u) == 0x02u);
  CHECK(nd_inputcfg_set_swap_buttons(1) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_map_buttons(0x00u) == 0x00u);
  CHECK(nd_inputcfg_map_buttons(0x01u) == 0x02u);
  CHECK(nd_inputcfg_map_buttons(0x02u) == 0x01u);
  CHECK(nd_inputcfg_map_buttons(0x04u) == 0x04u); /* middle unchanged */
  CHECK(nd_inputcfg_map_buttons(0x05u) == 0x06u); /* left+middle -> right+middle */
  CHECK(nd_inputcfg_map_buttons(0x0Au) == 0x09u); /* side buttons preserved */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_map_buttons(0x01u) == 0x01u);

  /* ---- pointer motion ------------------------------------------------ */
  nd_inputcfg_reset();
  nd_inputcfg_move(7, -4, &ox, &oy);
  CHECK(ox == 7 && oy == -4);
  CHECK(nd_inputcfg_set_speed(150u) == ND_INPUTCFG_OK);
  nd_inputcfg_move(10, -6, &ox, &oy);
  CHECK(ox == 15 && oy == -9);
  CHECK(nd_inputcfg_set_speed(50u) == ND_INPUTCFG_OK);
  nd_inputcfg_move(1, -1, &ox, &oy);
  CHECK(ox == 0 && oy == 0);
  nd_inputcfg_move(1, -1, &ox, &oy);
  CHECK(ox == 1 && oy == -1); /* fractional pixels carried, not dropped */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_accel(100u) == ND_INPUTCFG_OK);
  nd_inputcfg_move(16, 16, &ox, &oy);
  CHECK(ox == 32 && oy == 32); /* 32 px magnitude doubles at 100% */
  nd_inputcfg_move(2, 0, &ox, &oy);
  CHECK(ox == 2 && oy == 0); /* 2 px: +6% rounds to 2 (2.12) */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_accel(50u) == ND_INPUTCFG_OK);
  nd_inputcfg_move(32, 0, &ox, &oy);
  CHECK(ox == 48 && oy == 0); /* half strength */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_speed(400u) == ND_INPUTCFG_OK);
  nd_inputcfg_move(100, 100, &ox, &oy);
  CHECK(ox == 400 && oy == 400);
  nd_inputcfg_move_clear();
  nd_inputcfg_move(1, 0, &ox, &oy);
  nd_inputcfg_reset();

  /* ---- text config round-trip --------------------------------------- */
  CHECK(nd_inputcfg_set_speed(175u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set_accel(35u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set_repeat_delay(750u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set_swap_buttons(1) == ND_INPUTCFG_OK);
  n = (int)nd_inputcfg_serialize(text, sizeof(text));
  CHECK(n > 0 && text[n] == '\0');
  CHECK(strstr(text, "# Novus OS input settings v1\n") != NULL);
  CHECK(strstr(text, "speed=175\n") != NULL);
  CHECK(strstr(text, "accel=35\n") != NULL);
  CHECK(strstr(text, "repeat_delay_ms=750\n") != NULL);
  CHECK(strstr(text, "swap_buttons=1\n") != NULL);
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_parse_config(text, (UINT32)n) == 4);
  CHECK(nd_inputcfg_get()->speed == 175u);
  CHECK(nd_inputcfg_get()->accel == 35u);
  CHECK(nd_inputcfg_get()->repeat_delay_ms == 750u);
  CHECK(nd_inputcfg_get()->swap_buttons == 1u);

  /* Tolerant parser: CRLF, spaces, comments, unknown and invalid lines. */
  nd_inputcfg_reset();
  n = snprintf(text, sizeof(text),
               "# comment\r\n"
               " speed = 250 \r\n"
               "accel=150\n"
               "accel=25\n"
               "repeat_delay=900\n"
               "repeat_delay_ms=abc\n"
               "unknown=10\n"
               "swap_buttons=1\n"
               "swap_buttons=2\n"
               "speed=5\n");
  CHECK(nd_inputcfg_parse_config(text, (UINT32)n) == 4);
  CHECK(nd_inputcfg_get()->speed == 250u);
  CHECK(nd_inputcfg_get()->accel == 25u);
  CHECK(nd_inputcfg_get()->repeat_delay_ms == 900u);
  CHECK(nd_inputcfg_get()->swap_buttons == 1u);

  /* NUL padding ends parsing; small output buffers still terminate. */
  memset(text, 0, sizeof(text));
  strcpy(text, "speed=120\n");
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_parse_config(text, (UINT32)sizeof(text)) == 1);
  CHECK(nd_inputcfg_get()->speed == 120u);
  memset(small, 'x', sizeof(small));
  CHECK(nd_inputcfg_serialize(small, sizeof(small)) == sizeof(small) - 1u);
  CHECK(small[sizeof(small) - 1u] == '\0');
  CHECK(nd_inputcfg_serialize(NULL, 10u) == 0u);

  /* ---- persistence: input.cfg --------------------------------------- */
  reset_medium(0, 1);
  nd_inputcfg_reset();
  input_cfg_init();
  CHECK(nd_inputcfg_get()->speed == 100u);
  CHECK(g_writes == 0u);
  CHECK(nd_inputcfg_set_speed(180u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set_accel(40u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set_repeat_delay(300u) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_set_swap_buttons(1) == ND_INPUTCFG_OK);
  CHECK(input_cfg_save() == 0);
  CHECK(g_writes == 1u);
  CHECK(g_present == 1);
  CHECK(memcmp(g_file, "# Novus OS input settings v1\n", 29) == 0);
  CHECK(g_file[INPUT_CFG_BYTES - 1u] == '\0');

  /* Fresh boot reads the file back. */
  nd_inputcfg_reset();
  input_cfg_init();
  CHECK(nd_inputcfg_get()->speed == 180u);
  CHECK(nd_inputcfg_get()->accel == 40u);
  CHECK(nd_inputcfg_get()->repeat_delay_ms == 300u);
  CHECK(nd_inputcfg_get()->swap_buttons == 1u);

  /* Save failure reports -1 and leaves the previous file intact. */
  g_write_fail = 1;
  CHECK(nd_inputcfg_set_speed(220u) == ND_INPUTCFG_OK);
  CHECK(input_cfg_save() == -1);
  g_write_fail = 0;
  input_cfg_init();
  CHECK(nd_inputcfg_get()->speed == 180u);
  CHECK(nd_inputcfg_get()->swap_buttons == 1u);

  /* Corrupt file: no valid line, safe defaults remain. */
  reset_medium(1, 1);
  memset(g_file, 'g', sizeof(g_file));
  input_cfg_init();
  CHECK(nd_inputcfg_get()->speed == 100u);
  CHECK(nd_inputcfg_get()->accel == 0u);
  CHECK(nd_inputcfg_get()->repeat_delay_ms == 500u);
  CHECK(nd_inputcfg_get()->swap_buttons == 0u);
  CHECK(g_writes == 0u);

  /* Live media: no read, no write, RAM changes stay until reset/init. */
  reset_medium(0, 0);
  CHECK(nd_inputcfg_set_speed(260u) == ND_INPUTCFG_OK);
  CHECK(input_cfg_save() == 0);
  CHECK(g_writes == 0u);
  CHECK(g_present == 0);
  CHECK(nd_inputcfg_get()->speed == 260u);
  input_cfg_init();
  CHECK(nd_inputcfg_get()->speed == 100u);

  printf("inputcfg-selftest: %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
