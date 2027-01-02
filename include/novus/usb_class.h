/**
 * Novus OS - shared USB class recognition.
 *
 * One descriptor walker and one VID/PID table serve xHCI, EHCI, UHCI and
 * the host self-tests, so a device is filed under the same category no
 * matter which host controller enumerated it. The parser is pure: it never
 * touches registers, allocates, or writes through a pointer outside `out`.
 *
 * Covered classes:
 *   - Mass Storage (0x08), bulk-only endpoints and interface number;
 *   - CDC ACM serial (communication 0x02/0x02 + data 0x0A) plus the common
 *     USB-UART bridges (FTDI, CP210x, CH340, PL2303) that expose a
 *     vendor-specific interface with bulk endpoints;
 *   - HID (0x03), first interface endpoints and boot protocol;
 *   - Hub (0x09), plus audio/video/printer/network/wireless/image and
 *     composite/misc/vendor fallbacks so unsupported devices are reported
 *     as what they are instead of being probed as disks.
 */

#ifndef NOVUS_USB_CLASS_H
#define NOVUS_USB_CLASS_H

#include "uefi.h"

/* USB interface class codes (USB-IF Defined Class Codes). */
#define USB_CLASS_AUDIO        0x01u
#define USB_CLASS_CDC          0x02u
#define USB_CLASS_HID          0x03u
#define USB_CLASS_PHYSICAL     0x05u
#define USB_CLASS_IMAGE        0x06u
#define USB_CLASS_PRINTER      0x07u
#define USB_CLASS_MASS_STORAGE 0x08u
#define USB_CLASS_HUB          0x09u
#define USB_CLASS_CDC_DATA     0x0Au
#define USB_CLASS_SMART_CARD   0x0Bu
#define USB_CLASS_VIDEO        0x0Eu
#define USB_CLASS_WIRELESS     0xE0u
#define USB_CLASS_MISC         0xEFu
#define USB_CLASS_APPLICATION  0xFEu
#define USB_CLASS_VENDOR       0xFFu

/* USB data endpoint transfer types (bmAttributes bits 1:0). */
#define USB_XFER_CONTROL       0u
#define USB_XFER_ISOCHRONOUS   1u
#define USB_XFER_BULK          2u
#define USB_XFER_INTERRUPT     3u

/* Normalised device categories. These are stable identifiers shared by the
 * drivers, devtab and the device manager; append new values, never renumber. */
#define USB_CAT_UNKNOWN        0u
#define USB_CAT_STORAGE        1u
#define USB_CAT_SERIAL         2u
#define USB_CAT_HID            3u
#define USB_CAT_HUB            4u
#define USB_CAT_AUDIO          5u
#define USB_CAT_VIDEO          6u
#define USB_CAT_PRINTER        7u
#define USB_CAT_NETWORK        8u
#define USB_CAT_WIRELESS       9u
#define USB_CAT_COMPOSITE      10u
#define USB_CAT_IMAGE          11u
#define USB_CAT_VENDOR         12u
#define USB_CAT_OTHER          13u

/* Serial transport flavour. */
#define USB_SERIAL_NONE        0u
#define USB_SERIAL_CDC_ACM     1u
#define USB_SERIAL_FTDI        2u
#define USB_SERIAL_CP210X      3u
#define USB_SERIAL_CH340       4u
#define USB_SERIAL_PL2303      5u

typedef struct {
  /* Device descriptor identity (parsed from an 18-byte device descriptor). */
  UINT16 vendor;
  UINT16 product;
  UINT16 bcd_device;
  UINT8  device_class;
  UINT8  device_subclass;
  UINT8  device_protocol;

  /* Result. */
  UINT8  category;
  UINT8  iface_class;
  UINT8  iface_subclass;
  UINT8  iface_protocol;
  UINT8  iface_num;

  /* Mass storage (bulk-only transport). */
  UINT8  has_storage;
  UINT8  storage_iface;
  UINT8  storage_ep_in;
  UINT8  storage_ep_out;
  UINT16 storage_mps_in;
  UINT16 storage_mps_out;

  /* Serial: CDC ACM has a communication interface (interrupt IN) plus a data
   * interface (bulk IN/OUT); bridge chips use a vendor interface with bulk
   * IN/OUT and optionally an interrupt IN. */
  UINT8  has_serial;
  UINT8  serial_kind;
  UINT8  serial_iface_comm;
  UINT8  serial_iface_data;
  UINT8  serial_ep_in;
  UINT8  serial_ep_out;
  UINT8  serial_ep_int;
  UINT16 serial_mps_in;
  UINT16 serial_mps_out;
  UINT16 serial_mps_int;
  UINT8  serial_interval;

  /* First HID interface with an interrupt IN endpoint. */
  UINT8  hid_count;
  UINT8  hid_iface;
  UINT8  hid_subclass;
  UINT8  hid_protocol;
  UINT8  hid_ep_in;
  UINT16 hid_mps;
  UINT8  hid_interval;

  /* Hub and fallback information. */
  UINT8  hub_iface;
  UINT8  has_hub;
  UINT8  alt_iface;
  UINT8  alt_ep_in;
  UINT8  alt_ep_out;
  UINT16 alt_mps_in;
  UINT16 alt_mps_out;
  UINT8  iface_count;
} usb_class_info_t;

/* Decode an 18-byte (or at least 8-byte) device descriptor. Short buffers are
 * tolerated: missing bytes stay zero. */
static inline void usb_class_parse_device(const UINT8 *d, UINT32 len,
                                          usb_class_info_t *out) {
  if (out == 0) {
    return;
  }
  if (d == 0 || len < 2u) {
    return;
  }
  if (len >= 8u) {
    out->device_class = d[4];
    out->device_subclass = d[5];
    out->device_protocol = d[6];
  }
  if (len >= 12u) {
    out->vendor = (UINT16)(d[8] | ((UINT16)d[9] << 8));
    out->product = (UINT16)(d[10] | ((UINT16)d[11] << 8));
  }
  if (len >= 14u) {
    out->bcd_device = (UINT16)(d[12] | ((UINT16)d[13] << 8));
  }
}

/* Common USB-UART bridges. Most expose class 0xFF with bulk endpoints
 * instead of CDC ACM, so interface class alone cannot identify them. */
static inline UINT8 usb_class_bridge_kind(UINT16 vendor, UINT16 product) {
  switch (vendor) {
  case 0x0403u: /* FTDI */
    if (product == 0x6001u || product == 0x6010u || product == 0x6011u ||
        product == 0x6014u || product == 0x6015u || product == 0x8372u) {
      return USB_SERIAL_FTDI;
    }
    break;
  case 0x10C4u: /* Silicon Labs */
    if (product == 0xEA60u || product == 0xEA70u || product == 0xEA71u ||
        product == 0xEA63u) {
      return USB_SERIAL_CP210X;
    }
    break;
  case 0x1A86u: /* WCH */
    if (product == 0x7523u || product == 0x5523u || product == 0x55D3u ||
        product == 0x55D4u) {
      return USB_SERIAL_CH340;
    }
    break;
  case 0x067Bu: /* Prolific */
    if (product == 0x2303u || product == 0x23A3u || product == 0x23C3u ||
        product == 0x23D3u) {
      return USB_SERIAL_PL2303;
    }
    break;
  default:
    break;
  }
  return USB_SERIAL_NONE;
}

static inline const char *usb_serial_kind_name(UINT8 kind) {
  switch (kind) {
  case USB_SERIAL_CDC_ACM: return "cdc-acm";
  case USB_SERIAL_FTDI:    return "ftdi";
  case USB_SERIAL_CP210X:  return "cp210x";
  case USB_SERIAL_CH340:   return "ch340";
  case USB_SERIAL_PL2303:  return "pl2303";
  default:                 return "none";
  }
}

static inline const char *usb_class_name(UINT8 cat) {
  switch (cat) {
  case USB_CAT_STORAGE:   return "storage";
  case USB_CAT_SERIAL:    return "serial";
  case USB_CAT_HID:       return "hid";
  case USB_CAT_HUB:       return "hub";
  case USB_CAT_AUDIO:     return "audio";
  case USB_CAT_VIDEO:     return "video";
  case USB_CAT_PRINTER:   return "printer";
  case USB_CAT_NETWORK:   return "network";
  case USB_CAT_WIRELESS:  return "wireless";
  case USB_CAT_COMPOSITE: return "composite";
  case USB_CAT_IMAGE:     return "image";
  case USB_CAT_VENDOR:    return "vendor";
  case USB_CAT_OTHER:     return "other";
  default:                return "unknown";
  }
}

/* Walk a configuration descriptor blob and classify it. `out` must already
 * carry the device identity (from usb_class_parse_device) so the bridge
 * table can refine a vendor-class interface into USB_CAT_SERIAL. */
static inline void usb_class_parse_config(const UINT8 *cfg, UINT32 len,
                                          usb_class_info_t *out) {
  UINT32 i = 0u;
  UINT8 cur_iface = 0xFFu;
  UINT8 cur_class = 0u;
  UINT8 cur_sub = 0u;
  UINT8 cur_proto = 0u;
  UINT8 cur_alt = 0u;
  UINT8 serial_comm_seen = 0u;
  UINT8 serial_comm_intr = 0u;
  UINT8 first_class = 0u;
  UINT8 multi_class = 0u;

  if (out == 0) {
    return;
  }
  if (cfg == 0) {
    len = 0u;
  }
  out->category = USB_CAT_UNKNOWN;
  out->iface_class = 0u;
  out->iface_subclass = 0u;
  out->iface_protocol = 0u;
  out->iface_num = 0u;
  out->has_storage = 0u;
  out->storage_iface = 0u;
  out->storage_ep_in = 0u;
  out->storage_ep_out = 0u;
  out->storage_mps_in = 0u;
  out->storage_mps_out = 0u;
  out->has_serial = 0u;
  out->serial_kind = USB_SERIAL_NONE;
  out->serial_iface_comm = 0u;
  out->serial_iface_data = 0u;
  out->serial_ep_in = 0u;
  out->serial_ep_out = 0u;
  out->serial_ep_int = 0u;
  out->serial_mps_in = 0u;
  out->serial_mps_out = 0u;
  out->serial_mps_int = 0u;
  out->serial_interval = 0u;
  out->hid_count = 0u;
  out->hid_iface = 0u;
  out->hid_subclass = 0u;
  out->hid_protocol = 0u;
  out->hid_ep_in = 0u;
  out->hid_mps = 0u;
  out->hid_interval = 0u;
  out->hub_iface = 0u;
  out->has_hub = 0u;
  out->alt_iface = 0u;
  out->alt_ep_in = 0u;
  out->alt_ep_out = 0u;
  out->alt_mps_in = 0u;
  out->alt_mps_out = 0u;
  out->iface_count = 0u;

  while (i + 2u <= len) {
    UINT8 dlen = cfg[i];
    UINT8 dtype = cfg[i + 1u];

    if (dlen < 2u || i + dlen > len) {
      break;
    }
    if (dtype == 4u && dlen >= 9u) {
      cur_iface = cfg[i + 2u];
      cur_alt = cfg[i + 3u];
      cur_class = cfg[i + 5u];
      cur_sub = cfg[i + 6u];
      cur_proto = cfg[i + 7u];
      if (cur_alt == 0u) {
        out->iface_count++;
        if (out->iface_class == 0u) {
          out->iface_class = cur_class;
          out->iface_subclass = cur_sub;
          out->iface_protocol = cur_proto;
          out->iface_num = cur_iface;
          first_class = cur_class;
        } else if (cur_class != first_class && cur_class != USB_CLASS_CDC_DATA) {
          /* Several genuinely different functions: composite device. Multiple
           * interfaces of the same class (an audio card's streaming
           * interfaces, a multi-interface HID) are not composite. */
          multi_class = 1u;
        }
        if (cur_class == USB_CLASS_MASS_STORAGE) {
          out->has_storage = 1u;
          out->storage_iface = cur_iface;
        } else if (cur_class == USB_CLASS_CDC &&
                   (cur_sub == 0x02u || cur_sub == 0x06u ||
                    cur_sub == 0x0Du)) {
          /* CDC ACM (02/02/01), ECM (02/06) or NCM (02/0D). Serial uses
           * ACM; the data interface below supplies the bulk endpoints. */
          if (cur_sub == 0x02u && cur_proto == 0x01u) {
            out->serial_kind = USB_SERIAL_CDC_ACM;
          }
          if (cur_sub == 0x02u) {
            serial_comm_seen = 1u;
            out->serial_iface_comm = cur_iface;
          }
        } else if (cur_class == USB_CLASS_CDC_DATA) {
          out->serial_iface_data = cur_iface;
          if (out->serial_kind == USB_SERIAL_NONE) {
            out->serial_kind = USB_SERIAL_CDC_ACM;
          }
        } else if (cur_class == USB_CLASS_HUB) {
          out->has_hub = 1u;
          out->hub_iface = cur_iface;
        }
        /* Each HID interface with its own interrupt IN endpoint is counted
         * once, when its endpoint descriptor is seen below. */
      }
    } else if (dtype == 5u && dlen >= 7u && cur_alt == 0u) {
      UINT8 addr = cfg[i + 2u];
      UINT8 xfer = (UINT8)(cfg[i + 3u] & 0x03u);
      UINT8 ep = (UINT8)(addr & 0x0Fu);
      UINT16 mps = (UINT16)((cfg[i + 4u] | ((UINT16)cfg[i + 5u] << 8)) &
                            0x7FFu);
      UINT8 interval = cfg[i + 6u];

      if (cur_class == USB_CLASS_MASS_STORAGE && xfer == USB_XFER_BULK) {
        if ((addr & 0x80u) != 0u) {
          if (out->storage_ep_in == 0u) {
            out->storage_ep_in = ep;
            out->storage_mps_in = mps;
          }
        } else if (out->storage_ep_out == 0u) {
          out->storage_ep_out = ep;
          out->storage_mps_out = mps;
        }
      } else if (cur_class == USB_CLASS_CDC_DATA &&
                 xfer == USB_XFER_BULK) {
        if ((addr & 0x80u) != 0u) {
          if (out->serial_ep_in == 0u) {
            out->serial_ep_in = ep;
            out->serial_mps_in = mps;
          }
        } else if (out->serial_ep_out == 0u) {
          out->serial_ep_out = ep;
          out->serial_mps_out = mps;
        }
      } else if (cur_class == USB_CLASS_CDC && serial_comm_seen != 0u &&
                 (cur_sub == 0x02u) && xfer == USB_XFER_INTERRUPT &&
                 (addr & 0x80u) != 0u && serial_comm_intr == 0u) {
        serial_comm_intr = 1u;
        out->serial_ep_int = ep;
        out->serial_mps_int = mps;
        out->serial_interval = interval;
      } else if (cur_class == USB_CLASS_HID &&
                 xfer == USB_XFER_INTERRUPT && (addr & 0x80u) != 0u) {
        out->hid_count++;
        if (out->hid_ep_in == 0u) {
          out->hid_iface = cur_iface;
          out->hid_subclass = cur_sub;
          out->hid_protocol = cur_proto;
          out->hid_ep_in = ep;
          out->hid_mps = mps;
          out->hid_interval = interval;
        }
      } else if (cur_class == USB_CLASS_HUB && cur_alt == 0u) {
        /* Hub interrupt endpoint is optional for our purposes. */
      } else if (cur_class == USB_CLASS_VENDOR ||
                 cur_class == USB_CLASS_MISC ||
                 cur_class == USB_CLASS_APPLICATION) {
        /* Bridge chips put their data pipe on a vendor-specific interface.
         * Remember the first bulk pair so a VID/PID match can still claim it. */
        if (xfer == USB_XFER_BULK) {
          if ((addr & 0x80u) != 0u) {
            if (out->alt_ep_in == 0u) {
              out->alt_ep_in = ep;
              out->alt_mps_in = mps;
            }
          } else if (out->alt_ep_out == 0u) {
            out->alt_ep_out = ep;
            out->alt_mps_out = mps;
          }
        } else if (xfer == USB_XFER_INTERRUPT && (addr & 0x80u) != 0u &&
                   out->alt_iface == 0u) {
          out->alt_iface = cur_iface;
        }
      }
    }
    i += dlen;
  }

  /* A CDC serial function needs bulk data endpoints; a communication-only
   * descriptor without data cannot carry bytes. */
  if (out->serial_kind == USB_SERIAL_CDC_ACM && out->serial_ep_in != 0u &&
      out->serial_ep_out != 0u) {
    out->has_serial = 1u;
  } else if (out->serial_kind == USB_SERIAL_CDC_ACM) {
    out->serial_kind = USB_SERIAL_NONE;
  }

  /* Vendor-class USB-UART bridge: the VID/PID table decides, then the
   * vendor interface's bulk pair supplies the pipes. */
  if (out->has_serial == 0u) {
    UINT8 bridge = usb_class_bridge_kind(out->vendor, out->product);
    if (bridge != USB_SERIAL_NONE && out->alt_ep_in != 0u &&
        out->alt_ep_out != 0u) {
      out->serial_kind = bridge;
      out->serial_ep_in = out->alt_ep_in;
      out->serial_ep_out = out->alt_ep_out;
      out->serial_mps_in = out->alt_mps_in;
      out->serial_mps_out = out->alt_mps_out;
      out->serial_ep_int = 0u;
      out->has_serial = 1u;
    }
  }

  /* Pick one primary category. A real mass-storage interface wins over a
   * composite HID; then serial, HID, hub, and the passive class names. */
  if (out->has_storage != 0u && out->storage_ep_in != 0u &&
      out->storage_ep_out != 0u) {
    out->category = USB_CAT_STORAGE;
    out->iface_class = USB_CLASS_MASS_STORAGE;
    out->iface_subclass = 0u;
    out->iface_protocol = 0u;
    out->iface_num = out->storage_iface;
  } else if (out->has_serial != 0u) {
    out->category = USB_CAT_SERIAL;
    if (out->serial_kind == USB_SERIAL_CDC_ACM) {
      out->iface_class = USB_CLASS_CDC;
      out->iface_subclass = 0x02u;
      out->iface_protocol = 0x01u;
      out->iface_num = out->serial_iface_comm;
    } else {
      out->iface_class = USB_CLASS_VENDOR;
      out->iface_subclass = 0u;
      out->iface_protocol = 0u;
      out->iface_num = out->alt_iface;
    }
  } else if (out->hid_count != 0u && out->hid_ep_in != 0u) {
    out->category = USB_CAT_HID;
    out->iface_class = USB_CLASS_HID;
    out->iface_subclass = out->hid_subclass;
    out->iface_protocol = out->hid_protocol;
    out->iface_num = out->hid_iface;
  } else if (out->has_hub != 0u) {
    out->category = USB_CAT_HUB;
    out->iface_class = USB_CLASS_HUB;
    out->iface_subclass = 0u;
    out->iface_protocol = 0u;
    out->iface_num = out->hub_iface;
  } else {
    UINT8 dc = out->device_class;
    UINT8 cls = (first_class != 0u) ? first_class : dc;

    if (dc == USB_CLASS_MISC || cls == USB_CLASS_MISC ||
        multi_class != 0u) {
      out->category = USB_CAT_COMPOSITE;
    } else if (cls == USB_CLASS_AUDIO) {
      out->category = USB_CAT_AUDIO;
    } else if (cls == USB_CLASS_VIDEO) {
      out->category = USB_CAT_VIDEO;
    } else if (cls == USB_CLASS_PRINTER) {
      out->category = USB_CAT_PRINTER;
    } else if (cls == USB_CLASS_IMAGE) {
      out->category = USB_CAT_IMAGE;
    } else if (cls == USB_CLASS_WIRELESS) {
      out->category = USB_CAT_WIRELESS;
    } else if (cls == USB_CLASS_CDC ||
               cls == USB_CLASS_CDC_DATA) {
      out->category = USB_CAT_NETWORK;
    } else if (cls == USB_CLASS_VENDOR || dc == USB_CLASS_VENDOR) {
      out->category = USB_CAT_VENDOR;
    } else if (cls == USB_CLASS_HUB) {
      out->category = USB_CAT_HUB;
    } else if (cls == USB_CLASS_HID || dc == USB_CLASS_HID) {
      out->category = USB_CAT_HID;
    } else if (cls == USB_CLASS_MASS_STORAGE || dc == USB_CLASS_MASS_STORAGE) {
      /* Storage interface without a usable bulk pair: still report it as a
       * storage-class device, just not one this BOT driver can register. */
      out->category = USB_CAT_STORAGE;
    } else if (cls == 0u && dc == 0u) {
      out->category = USB_CAT_UNKNOWN;
    } else {
      out->category = USB_CAT_OTHER;
    }
  }
}

#endif /* NOVUS_USB_CLASS_H */
