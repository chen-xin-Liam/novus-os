/* Host test for the shared USB class recogniser (include/novus/usb_class.h).
 * Every case drives the real parser on descriptor bytes shaped like real
 * devices; no hardware or kernel is involved. */
#include "novus/usb_class.h"
#include <stdio.h>
#include <string.h>

static int checks;

#define CHECK(expr) do { \
  checks++; \
  if (!(expr)) { \
    printf("FAIL line %d: %s\n", __LINE__, #expr); \
    return 1; \
  } \
} while (0)

static const UINT8 dev_generic[18] = {
  18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64,
  0x34, 0x12, 0x78, 0x56, 0x00, 0x02, 0, 0, 0, 1
};

static const UINT8 dev_hid[18] = {
  18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 8,
  0x6D, 0x04, 0x77, 0xC0, 0x00, 0x04, 1, 2, 0, 1
};

static void init_dev(usb_class_info_t *ci, const UINT8 *dev) {
  memset(ci, 0, sizeof(*ci));
  usb_class_parse_device(dev, 18u, ci);
}

static const UINT8 cfg_storage[] = {
  9, 2, 32, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 2, 0x08, 0x06, 0x50, 0,
  7, 5, 0x81, 0x02, 0x00, 0x02, 0,
  7, 5, 0x02, 0x02, 0x00, 0x02, 0
};

static const UINT8 cfg_cdc_acm[] = {
  9, 2, 75, 0, 2, 1, 0, 0x80, 50,
  9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,
  5, 0x24, 0x00, 0x10, 0x01,
  5, 0x24, 0x01, 0x00, 0x01,
  4, 0x24, 0x02, 0x02,
  5, 0x24, 0x06, 0x00, 0x01,
  7, 5, 0x83, 0x03, 16, 0, 16,
  9, 4, 1, 0, 2, 0x0A, 0, 0, 0,
  7, 5, 0x82, 0x02, 64, 0, 0,
  7, 5, 0x02, 0x02, 64, 0, 0
};

static const UINT8 cfg_hid_multi[] = {
  9, 2, 59, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 1, 3, 1, 1, 0,
  7, 5, 0x81, 3, 8, 0, 10,
  9, 4, 1, 0, 1, 3, 1, 2, 0,
  7, 5, 0x82, 3, 4, 0, 8
};

static const UINT8 cfg_hid_generic[] = {
  9, 2, 25, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 1, 3, 0, 0, 0,
  7, 5, 0x84, 3, 8, 0, 8
};

static const UINT8 cfg_hid_alt[] = {
  9, 2, 34, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 1, 3, 1, 1, 0,
  7, 5, 0x81, 3, 8, 0, 10,
  9, 4, 0, 1, 1, 3, 1, 2, 0,
  7, 5, 0x82, 3, 4, 0, 8
};

static const UINT8 cfg_hub[] = {
  9, 2, 25, 0, 1, 1, 0, 0xE0, 0,
  9, 4, 0, 0, 1, 0x09, 0, 0, 0,
  7, 5, 0x81, 3, 4, 0, 12
};

static const UINT8 cfg_vendor_bridge[] = {
  9, 2, 32, 0, 1, 1, 0, 0xFF, 0,
  9, 4, 0, 0, 2, 0xFF, 0, 0, 0,
  7, 5, 0x81, 2, 64, 0, 0,
  7, 5, 0x02, 2, 64, 0, 0
};

static const UINT8 cfg_audio[] = {
  9, 2, 46, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 1, 1, 1, 0, 0,
  7, 5, 0x81, 1, 16, 0, 4,
  9, 4, 1, 0, 1, 1, 2, 0, 0,
  7, 5, 0x82, 1, 16, 0, 4,
  9, 4, 2, 0, 1, 1, 2, 0, 0,
  7, 5, 0x83, 1, 16, 0, 4,
  9, 4, 3, 0, 1, 1, 2, 0, 0,
  7, 5, 0x84, 1, 16, 0, 4
};

static const UINT8 cfg_video[] = {
  9, 2, 32, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 1, 0x0E, 1, 0, 0,
  7, 5, 0x81, 1, 16, 0, 4,
  7, 5, 0x82, 1, 16, 0, 4
};

static const UINT8 cfg_printer[] = {
  9, 2, 32, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 2, 0x07, 1, 2, 0,
  7, 5, 0x81, 2, 64, 0, 0,
  7, 5, 0x02, 2, 64, 0, 0
};

static const UINT8 cfg_wireless[] = {
  9, 2, 32, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 2, 0xE0, 1, 1, 0,
  7, 5, 0x81, 2, 64, 0, 0,
  7, 5, 0x02, 2, 64, 0, 0
};

static const UINT8 cfg_composite[] = {
  9, 2, 32, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 0, 0xEF, 2, 1, 0
};

static const UINT8 cfg_storage_no_ep[] = {
  9, 2, 18, 0, 1, 1, 0, 0x80, 50,
  9, 4, 0, 0, 0, 0x08, 0x06, 0x50, 0
};

static const UINT8 dev_msc[18] = {
  18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64,
  0x82, 0x05, 0x60, 0x55, 0x00, 0x01, 1, 2, 0, 1
};

int main(void) {
  usb_class_info_t ci;

  /* Device descriptor identity. */
  init_dev(&ci, dev_generic);
  CHECK(ci.vendor == 0x1234u && ci.product == 0x5678u);
  CHECK(ci.bcd_device == 0x0200u && ci.device_class == 0u);
  init_dev(&ci, dev_hid);
  CHECK(ci.vendor == 0x046Du && ci.product == 0xC077u);
  usb_class_parse_device(NULL, 18u, &ci);
  CHECK(ci.vendor == 0x046Du); /* NULL is ignored */
  {
    UINT8 shortd[8] = {8, 1, 0, 2, 0x08, 0x06, 0x50, 64};
    memset(&ci, 0, sizeof(ci));
    usb_class_parse_device(shortd, 8u, &ci);
    CHECK(ci.device_class == 0x08u && ci.device_subclass == 0x06u &&
          ci.device_protocol == 0x50u && ci.vendor == 0u);
  }

  /* USB mass storage bulk-only. */
  memset(&ci, 0, sizeof(ci));
  usb_class_parse_device(dev_msc, 18u, &ci);
  usb_class_parse_config(cfg_storage, sizeof(cfg_storage), &ci);
  CHECK(ci.category == USB_CAT_STORAGE && ci.has_storage == 1u);
  CHECK(ci.storage_iface == 0u && ci.storage_ep_in == 1u &&
        ci.storage_ep_out == 2u);
  CHECK(ci.storage_mps_in == 512u && ci.storage_mps_out == 512u);
  CHECK(ci.iface_class == USB_CLASS_MASS_STORAGE);
  CHECK(strcmp(usb_class_name(ci.category), "storage") == 0);

  /* Storage interface with no bulk pair: classified, not usable by BOT. */
  init_dev(&ci, dev_msc);
  usb_class_parse_config(cfg_storage_no_ep, sizeof(cfg_storage_no_ep), &ci);
  CHECK(ci.category == USB_CAT_STORAGE);
  CHECK(ci.storage_ep_in == 0u && ci.storage_ep_out == 0u);

  /* CDC ACM: comm interrupt IN + data bulk pair. */
  init_dev(&ci, dev_generic);
  usb_class_parse_config(cfg_cdc_acm, sizeof(cfg_cdc_acm), &ci);
  CHECK(ci.category == USB_CAT_SERIAL && ci.has_serial == 1u);
  CHECK(ci.serial_kind == USB_SERIAL_CDC_ACM);
  CHECK(ci.serial_iface_comm == 0u && ci.serial_iface_data == 1u);
  CHECK(ci.serial_ep_int == 3u && ci.serial_mps_int == 16u &&
        ci.serial_interval == 16u);
  CHECK(ci.serial_ep_in == 2u && ci.serial_ep_out == 2u);
  CHECK(ci.serial_mps_in == 64u && ci.serial_mps_out == 64u);
  CHECK(strcmp(usb_serial_kind_name(ci.serial_kind), "cdc-acm") == 0);

  /* CDC comm interface alone without data endpoints is not a serial port. */
  {
    static const UINT8 cfg_cdc_bad[] = {
      9, 2, 25, 0, 1, 1, 0, 0x80, 50,
      9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,
      7, 5, 0x83, 3, 16, 0, 16
    };
    init_dev(&ci, dev_generic);
    usb_class_parse_config(cfg_cdc_bad, sizeof(cfg_cdc_bad), &ci);
    CHECK(ci.has_serial == 0u && ci.serial_kind == USB_SERIAL_NONE);
    CHECK(ci.category != USB_CAT_SERIAL);
  }

  /* HID: two interfaces, first HID endpoint kept and both counted. */
  init_dev(&ci, dev_hid);
  usb_class_parse_config(cfg_hid_multi, sizeof(cfg_hid_multi), &ci);
  CHECK(ci.category == USB_CAT_HID && ci.hid_count == 2u);
  CHECK(ci.hid_iface == 0u && ci.hid_ep_in == 1u && ci.hid_mps == 8u &&
        ci.hid_interval == 10u);
  CHECK(ci.hid_subclass == 1u && ci.hid_protocol == 1u);

  /* HID without boot protocol is still HID. */
  init_dev(&ci, dev_hid);
  usb_class_parse_config(cfg_hid_generic, sizeof(cfg_hid_generic), &ci);
  CHECK(ci.category == USB_CAT_HID && ci.hid_count == 1u);
  CHECK(ci.hid_ep_in == 4u && ci.hid_mps == 8u &&
        ci.hid_protocol == 0u && ci.hid_subclass == 0u);

  /* Alternate setting must not replace alt 0's endpoint/interface. */
  init_dev(&ci, dev_hid);
  usb_class_parse_config(cfg_hid_alt, sizeof(cfg_hid_alt), &ci);
  CHECK(ci.hid_count == 1u && ci.hid_iface == 0u && ci.hid_ep_in == 1u &&
        ci.hid_protocol == 1u);

  /* Hub. */
  init_dev(&ci, dev_generic);
  usb_class_parse_config(cfg_hub, sizeof(cfg_hub), &ci);
  CHECK(ci.category == USB_CAT_HUB && ci.has_hub == 1u && ci.hub_iface == 0u);

  /* Vendor-class USB-UART bridges by VID/PID with bulk endpoints. */
  {
    struct { UINT16 vid, pid; UINT8 kind; const char *name; } b[] = {
      {0x0403u, 0x6001u, USB_SERIAL_FTDI, "ftdi"},
      {0x0403u, 0x6014u, USB_SERIAL_FTDI, "ftdi"},
      {0x10C4u, 0xEA60u, USB_SERIAL_CP210X, "cp210x"},
      {0x1A86u, 0x7523u, USB_SERIAL_CH340, "ch340"},
      {0x067Bu, 0x2303u, USB_SERIAL_PL2303, "pl2303"}
    };
    unsigned k;

    for (k = 0; k < sizeof(b) / sizeof(b[0]); k++) {
      UINT8 dd[18];

      memcpy(dd, dev_generic, sizeof(dd));
      dd[8] = (UINT8)(b[k].vid & 0xFFu);
      dd[9] = (UINT8)(b[k].vid >> 8);
      dd[10] = (UINT8)(b[k].pid & 0xFFu);
      dd[11] = (UINT8)(b[k].pid >> 8);
      memset(&ci, 0, sizeof(ci));
      usb_class_parse_device(dd, 18u, &ci);
      usb_class_parse_config(cfg_vendor_bridge, sizeof(cfg_vendor_bridge), &ci);
      CHECK(ci.category == USB_CAT_SERIAL && ci.has_serial == 1u);
      CHECK(ci.serial_kind == b[k].kind);
      CHECK(ci.serial_ep_in == 1u && ci.serial_ep_out == 2u);
      CHECK(ci.serial_mps_in == 64u && ci.serial_mps_out == 64u);
      CHECK(strcmp(usb_serial_kind_name(ci.serial_kind), b[k].name) == 0);
    }

    /* A bridge VID/PID without bulk endpoints must not become a serial port. */
    {
      static const UINT8 cfg_no_bulk[] = {
        9, 2, 18, 0, 1, 1, 0, 0xFF, 0,
        9, 4, 0, 0, 0, 0xFF, 0, 0, 0
      };
      UINT8 dd[18];

      memcpy(dd, dev_generic, sizeof(dd));
      dd[8] = 0x03u; dd[9] = 0x04u; dd[10] = 0x01u; dd[11] = 0x60u;
      memset(&ci, 0, sizeof(ci));
      usb_class_parse_device(dd, 18u, &ci);
      usb_class_parse_config(cfg_no_bulk, sizeof(cfg_no_bulk), &ci);
      CHECK(ci.category == USB_CAT_VENDOR && ci.has_serial == 0u);
    }
  }

  /* Passive classes: reported by name, never mistaken for storage. */
  init_dev(&ci, dev_generic);
  usb_class_parse_config(cfg_audio, sizeof(cfg_audio), &ci);
  CHECK(ci.category == USB_CAT_AUDIO && ci.has_storage == 0u);
  init_dev(&ci, dev_generic);
  usb_class_parse_config(cfg_video, sizeof(cfg_video), &ci);
  CHECK(ci.category == USB_CAT_VIDEO);
  init_dev(&ci, dev_generic);
  usb_class_parse_config(cfg_printer, sizeof(cfg_printer), &ci);
  CHECK(ci.category == USB_CAT_PRINTER);
  init_dev(&ci, dev_generic);
  usb_class_parse_config(cfg_wireless, sizeof(cfg_wireless), &ci);
  CHECK(ci.category == USB_CAT_WIRELESS);
  init_dev(&ci, dev_generic);
  usb_class_parse_config(cfg_composite, sizeof(cfg_composite), &ci);
  CHECK(ci.category == USB_CAT_COMPOSITE);
  init_dev(&ci, dev_generic);
  usb_class_parse_config(cfg_vendor_bridge, sizeof(cfg_vendor_bridge), &ci);
  CHECK(ci.category == USB_CAT_VENDOR);

  /* Empty/truncated descriptors terminate without inventing a class. */
  init_dev(&ci, dev_generic);
  usb_class_parse_config(NULL, 0u, &ci);
  CHECK(ci.category == USB_CAT_UNKNOWN && ci.hid_count == 0u);
  init_dev(&ci, dev_generic);
  {
    static const UINT8 junk1[] = { 0, 0, 4, 5, 0xFF, 0xFF };
    usb_class_parse_config(junk1, sizeof(junk1), &ci);
    CHECK(ci.category == USB_CAT_UNKNOWN);
  }
  init_dev(&ci, dev_generic);
  {
    static const UINT8 junk2[] = { 9, 2, 9, 0, 1, 1, 0, 0, 0, 9, 4, 0 };
    usb_class_parse_config(junk2, sizeof(junk2), &ci);
    CHECK(ci.category == USB_CAT_UNKNOWN);
  }

  /* Name table coverage. */
  CHECK(strcmp(usb_class_name(USB_CAT_UNKNOWN), "unknown") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_SERIAL), "serial") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_HID), "hid") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_HUB), "hub") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_AUDIO), "audio") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_VIDEO), "video") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_PRINTER), "printer") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_NETWORK), "network") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_WIRELESS), "wireless") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_COMPOSITE), "composite") == 0);
  CHECK(strcmp(usb_class_name(USB_CAT_VENDOR), "vendor") == 0);
  CHECK(strcmp(usb_serial_kind_name(USB_SERIAL_NONE), "none") == 0);

  printf("usb-class-selftest: %d checks, 0 failures\n", checks);
  return 0;
}
