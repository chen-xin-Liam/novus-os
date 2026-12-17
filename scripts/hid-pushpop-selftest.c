/**
 * Novus OS - host selftest for HID Push/Pop global items.
 *
 * A real gaming mouse or touchpad saves and restores the global item state
 * with Push (0xA4) and Pop (0xB4): a nested block can switch usage page and
 * field geometry, then hand the previous values back to the fields that
 * follow. QEMU's fixed descriptors never use them, so a parser that ignores
 * Push/Pop looks fine in every emulated test and then mis-sizes the wheel or
 * the X/Y fields on physical hardware. These two descriptors pin the restore
 * behaviour and the overflow/underflow guards against the host compiler.
 */

#include "hid.h"
#include "kernel.h"
#include <stdio.h>

/* hid.c is linked whole, including its boot selftest, which logs through
 * these two kernel hooks. The parser itself does not call them. */
void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

static int g_fail;

static void check(const char *what, int ok) {
  if (ok != 0) {
    printf("ok   %s\n", what);
    return;
  }
  g_fail++;
  printf("FAIL %s\n", what);
}

/* (a) Push, change all six globals (page, logical range, size, id, count),
 * define two Input fields, Pop, define another Input field. Without a working
 * Pop the last field inherits the Button page, report id 2 and 16-bit
 * geometry and lands in the wrong place. */
static const UINT8 pushpop_desc[] = {
  0x05, 0x01,             /* Usage Page (Generic Desktop) */
  0x15, 0x00,             /*   Logical Minimum (0) */
  0x26, 0xFF, 0x00,       /*   Logical Maximum (255), 2 bytes so it stays + */
  0x75, 0x08,             /*   Report Size (8) */
  0x95, 0x01,             /*   Report Count (1) */
  0x09, 0x30,             /*   Usage (X) */
  0x81, 0x02,             /*   Input -> field 0: report 0, bit 0, 8 bits */
  0xA4,                   /* Push: save all six globals above */
  0x05, 0x09,             /*   Usage Page (Button) */
  0x15, 0x81,             /*   Logical Minimum (-127) */
  0x25, 0x7F,             /*   Logical Maximum (127) */
  0x75, 0x10,             /*   Report Size (16) */
  0x85, 0x02,             /*   Report ID (2) */
  0x95, 0x02,             /*   Report Count (2) */
  0x09, 0x01,             /*   Usage (Button 1) */
  0x81, 0x02,             /*   Input -> fields 1-2: report 2, bits 0/16 */
  0xB4,                   /* Pop: restore page/range/size/id/count */
  0x09, 0x31,             /*   Usage (Y) */
  0x81, 0x02              /*   Input -> field 3: report 0, bit 8, 8 bits */
};

/* (b) A Pop before any Push, one more Push than the fixed stack can hold,
 * and more Pops than there are saved states. Every one must be ignored
 * safely and the fields on either side must still parse. */
static const UINT8 guard_desc[] = {
  0xB4,                   /* Pop on an empty stack: ignored */
  0x05, 0x01,             /* Usage Page (Generic Desktop) */
  0x15, 0x00, 0x25, 0x7F, /*   Logical 0..127 */
  0x75, 0x08, 0x95, 0x01, /*   8 bits, count 1 */
  0x09, 0x30, 0x81, 0x02, /*   field 0: X at bit 0, 8 bits */
  0xA4, 0xA4, 0xA4, 0xA4, /* Push x4 */
  0xA4, 0xA4, 0xA4, 0xA4, /* Push x4: stack full at HID_MAX_PUSH */
  0xA4,                   /* one more Push: overflow, ignored */
  0x75, 0x04,             /*   Report Size (4) */
  0x09, 0x31, 0x81, 0x02, /*   field 1: Y at bit 8, 4 bits */
  0xB4,                   /* Pop: restores the 8-bit globals */
  0x09, 0x38, 0x81, 0x02, /*   field 2: Wheel at bit 12, 8 bits */
  0xB4, 0xB4, 0xB4, 0xB4, /* Pop x4 */
  0xB4, 0xB4, 0xB4, 0xB4, /* Pop x4: stack empty again */
  0xB4,                   /* one more Pop: underflow, ignored */
  0x09, 0x30, 0x81, 0x02  /* field 3: bit 20, 8 bits - still parsed */
};

static void check_pushpop(void) {
  hid_layout_t l;
  const hid_field_t *f;

  check("push/pop parse", hid_parse_report(pushpop_desc, sizeof(pushpop_desc),
                                           &l) == 1);
  check("push/pop field count", l.fields_used == 4u);
  if (l.fields_used < 4u) {
    return;
  }
  f = l.fields;
  check("before push: bit", f[0].bit == 0u);
  check("before push: size", f[0].size == 8u);
  check("before push: page", f[0].page == 0x01u);
  check("inside push: first bit", f[1].bit == 0u);
  check("inside push: first size", f[1].size == 16u);
  check("inside push: first page", f[1].page == 0x09u);
  check("inside push: logical range",
        f[1].min == -127 && f[1].max == 127);
  check("inside push: second bit", f[2].bit == 16u);
  check("inside push: second size", f[2].size == 16u);
  /* Report ID 2 put the pushed fields in another report, so the field after
   * Pop has to come back to report 0 at its restored 8-bit offset. */
  check("after pop: bit", f[3].bit == 8u);
  check("after pop: size", f[3].size == 8u);
  check("after pop: page", f[3].page == 0x01u);
  check("after pop: logical range", f[3].min == 0 && f[3].max == 255);
  check("after pop: usage Y", f[3].usage == 0x31u);
  check("pointer geometry restored",
        l.x_bit == 0u && l.x_size == 8u && l.y_bit == 8u && l.y_size == 8u);
  check("restored pointer range",
        l.y_min == 0 && l.y_max == 255 && l.report_id == 0u);
  check("buttons kept pushed count", l.btn_bit == 0u && l.btn_count == 2u);
  check("report bits after pop", l.bits == 16u);
}

static void check_guards(void) {
  hid_layout_t l;

  check("guarded parse", hid_parse_report(guard_desc, sizeof(guard_desc),
                                          &l) == 1);
  check("bounded field count",
        l.fields_used <= HID_MAX_FIELDS && l.fields_used == 4u);
  if (l.fields_used < 4u) {
    return;
  }
  check("guard field 0", l.fields[0].bit == 0u && l.fields[0].size == 8u);
  check("guard field 1", l.fields[1].bit == 8u && l.fields[1].size == 4u);
  check("guard field 2", l.fields[2].bit == 12u && l.fields[2].size == 8u);
  check("guard field 3", l.fields[3].bit == 20u && l.fields[3].size == 8u);
  check("all guard pages intact",
        l.fields[0].page == 0x01u && l.fields[1].page == 0x01u &&
            l.fields[2].page == 0x01u && l.fields[3].page == 0x01u);
  check("guard report bits", l.bits == 28u);
}

int main(void) {
  check_pushpop();
  check_guards();
  if (g_fail != 0) {
    printf("hid-pushpop: %d failure(s)\n", g_fail);
    return 1;
  }
  puts("hid-pushpop: all checks passed");
  return 0;
}
