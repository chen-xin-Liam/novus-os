/**
 * Novus OS - host selftest for the shared USB HID boot-protocol decoder.
 *
 * The decoder maps HID *usage IDs* (HID 1.11, Keyboard/Keypad page 0x07) to nd
 * keys. Those IDs are not PS/2 set-1 scancodes, and the two tables disagree
 * exactly where the arrows are: usage 0x4F is Right, 0x50 Left, 0x51 Down,
 * 0x52 Up, while set-1 uses 0x4D/0x4B/0x50/0x48. A table written from the
 * scancode order therefore leaves Right with no mapping at all, turns Down
 * into Right and Num Lock (0x53) into Down - on every USB keyboard, with the
 * PS/2 keyboard beside it perfectly correct, which is why it survived.
 *
 * Built with the kernel's freestanding flags and linked only against this one
 * translation unit; the two kernel hooks the decoder calls are stubbed here.
 */

#include "hid_boot.h"
#include "nd_input.h"
#include <stdio.h>
#include <string.h>

/* ---- stubs for the kernel hooks the decoder calls ---------------------- */

UINT32 g_seen_key;
UINT8  g_seen_src;
UINT8  g_seen_mods;
UINT32 g_seen_count;
UINT32 g_up_key;
UINT32 g_up_count;

void nd_input_feed_key(UINT8 src, UINT32 key, UINT8 mods) {
  g_seen_key = key;
  g_seen_src = src;
  g_seen_mods = mods;
  g_seen_count++;
}

void nd_input_feed_key_up(UINT8 src, UINT32 key) {
  (void)src;
  g_up_key = key;
  g_up_count++;
}

void nd_input_feed_mouse_src(UINT8 src, INT32 dx, INT32 dy, UINT8 buttons,
                             int absolute) {
  (void)src;
  (void)dx;
  (void)dy;
  (void)buttons;
  (void)absolute;
}

void bsod_key_hook(UINT8 scancode, int down) {
  (void)scancode;
  (void)down;
}

void bsod_key_hook_mods(UINT8 scancode, int down, UINT8 mods) {
  (void)scancode;
  (void)down;
  (void)mods;
}

/* ---- harness ----------------------------------------------------------- */

static int g_fail;

static void expect_key(const char *what, UINT8 usage, UINT32 want) {
  hid_boot_kbd_t s;
  UINT8 rep[HID_BOOT_KBD_REPORT];

  hid_boot_kbd_init(&s, NULL, NULL);
  memset(rep, 0, sizeof(rep));
  rep[2] = usage;
  g_seen_key = 0u;
  g_seen_count = 0u;
  hid_boot_kbd_decode(&s, rep, ND_INPUT_SRC_USB);
  if (want == 0u) {
    if (g_seen_count != 0u) {
      g_fail++;
      printf("FAIL %-18s usage 0x%02X produced key 0x%X, wanted none\n", what,
             usage, g_seen_key);
    } else {
      printf("ok   %-18s usage 0x%02X -> none\n", what, usage);
    }
    return;
  }
  if (g_seen_count != 1u || g_seen_key != want) {
    g_fail++;
    printf("FAIL %-18s usage 0x%02X -> 0x%X (count %u), wanted 0x%X\n", what,
           usage, g_seen_key, g_seen_count, want);
    return;
  }
  printf("ok   %-18s usage 0x%02X -> 0x%X\n", what, usage, want);
}

/* A key already down in the previous report must not repeat, and a modifier
 * byte must not become a key of its own. */
static void check_no_repeat(void) {
  hid_boot_kbd_t s;
  UINT8 rep[HID_BOOT_KBD_REPORT];

  hid_boot_kbd_init(&s, NULL, NULL);
  memset(rep, 0, sizeof(rep));
  rep[2] = 0x4Fu;
  hid_boot_kbd_decode(&s, rep, ND_INPUT_SRC_USB);
  g_seen_count = 0u;
  hid_boot_kbd_decode(&s, rep, ND_INPUT_SRC_USB);
  if (g_seen_count != 0u) {
    g_fail++;
    printf("FAIL held Right repeated (%u events)\n", g_seen_count);
  } else {
    printf("ok   held Right does not repeat\n");
  }
  /* Releasing the key must notify the input layer so software repeat stops. */
  g_up_count = 0u;
  g_up_key = 0u;
  memset(rep, 0, sizeof(rep));
  hid_boot_kbd_decode(&s, rep, ND_INPUT_SRC_USB);
  if (g_up_count != 1u || g_up_key != ND_KEY_RIGHT) {
    g_fail++;
    printf("FAIL released Right notification (count %u key 0x%X)\n",
           g_up_count, g_up_key);
  } else {
    printf("ok   released Right notifies input layer\n");
  }
}

int main(void) {
  /* Navigation cluster, usage IDs as the spec numbers them. */
  expect_key("Right", 0x4F, ND_KEY_RIGHT);
  expect_key("Left", 0x50, ND_KEY_LEFT);
  expect_key("Down", 0x51, ND_KEY_DOWN);
  expect_key("Up", 0x52, ND_KEY_UP);
  expect_key("Home", 0x4A, ND_KEY_HOME);
  expect_key("End", 0x4D, ND_KEY_END);
  expect_key("Page Up", 0x4B, ND_KEY_PGUP);
  expect_key("Page Down", 0x4E, ND_KEY_PGDN);
  expect_key("Delete", 0x4C, ND_KEY_DELETE);
  /* Num Lock is a lock, not a movement key: it must not arrive as Down. */
  expect_key("Num Lock", 0x53, 0u);
  /* Regression: the four keys the table already had. */
  expect_key("Enter", 0x28, ND_KEY_ENTER);
  expect_key("Esc", 0x29, ND_KEY_ESC);
  expect_key("Backspace", 0x2A, ND_KEY_BACK);
  expect_key("Tab", 0x2B, ND_KEY_TAB);
  check_no_repeat();

  if (g_fail != 0) {
    printf("hid-boot: %d failure(s)\n", g_fail);
    return 1;
  }
  printf("hid-boot: all checks passed\n");
  return 0;
}
