/* Hosted GCC: compile with -O2 -fwhole-program to discard hardware paths.
 * Exercise the actual driver parser and register writes against local RAM.
 *
 * The translation unit is the driver itself, so the two console sinks it
 * writes diagnostics through have to exist on the host: they are defined here
 * (after the include) rather than in host_stubs.c because that file also
 * defines kernel symbols this one pulls in from its own copy of usb.c. */
#include "../drivers/usb/xhci/usb.c"

#include <stdio.h>

void kputs(const char *s) { fputs(s, stderr); }
void kputs_hex(UINT64 v) { fprintf(stderr, "%llx", (unsigned long long)v); }

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

int main(void) {
  static const UINT8 cfg[] = {
    9,4,0,0,0,3,0,0,0, /* unsupported first interface */
    9,4,1,0,1,3,1,1,0, 7,5,0x83,3,8,0,10,
    9,4,2,0,1,3,1,2,0, 7,5,0x81,3,4,0,8,
    9,4,2,1,1,3,1,2,0, 7,5,0x82,3,8,0,1
  };
  static UINT32 regs[0x800 / 4];
  usb_t *u = usb_entry_for_new_device();
  UINT8 iface = 0xffu, count = 0, code = 0;
  UINT32 resid;
  CHECK(u != NULL);
  CHECK(cfg_hid_iface(cfg, sizeof(cfg), 2, &iface, &count) == 2);
  CHECK(count == 3 && iface == 2);
  CHECK(parse_config_iface(u, cfg, sizeof(cfg), 0) != 0);
  CHECK(parse_config_iface(u, cfg, sizeof(cfg), 1) == 0);
  CHECK(u->hid_in_dci == 7 && u->hid_kind == USB_HID_KEYBOARD);
  u->hid_boot = 1;
  CHECK(parse_config_iface(u, cfg, sizeof(cfg), 2) == 0);
  CHECK(u->hid_in_dci == 3 && u->hid_interval == 8 && !u->hid_boot);
  CHECK(u->hid_kind == USB_HID_MOUSE && u->hid_in_mps == 4);
  /* A parser pass must not inherit the previous interface's report state:
   * the second HID interface of a composite device reuses the same usb_t
   * until it is published, so a stale pending/length pair reports the old
   * interface's bytes under the new one's endpoint. */
  u->hid_pending = 1u;
  u->hid_last_len = 9u;
  u->hid_layout.x_size = 3u;
  CHECK(parse_config_iface(u, cfg, sizeof(cfg), 1) == 0);
  CHECK(u->hid_pending == 0u && u->hid_last_len == 0u);
  CHECK(u->hid_layout.x_size == 0u);
  usb_entry_commit(u);
  CHECK(usb_entry_for_new_device() != u);
  usb_t *second = usb_entry_for_new_device();
  second->owner = u;
  u->ep0_idx = 17;
  slot_owner(second)->ep0_idx++;
  CHECK(slot_owner(u)->ep0_idx == 18 && second->ep0_idx == 0);
  u->gone = 1;
  CHECK(usb_entry_for_new_device() == u);
  g_hc[0].op = regs;
  g_hc[0].scan_ports = 24;
  regs[USB_PORT_OFF(22)/4] = (1u<<17) | (1u<<21) | (1u<<9) | 3u;
  xhci_port_changes(&g_hc[0]);
  /* RAM captures the write value: PP preserved, no CSC or PED ack. */
  CHECK(regs[USB_PORT_OFF(22)/4] == ((1u<<21) | (1u<<9)));
  usb_defer_push(&g_hc[0].deferred, 1, 3, 1, 1, 4);
  CHECK(!usb_defer_take(&g_hc[1].deferred, 1, 3, 1, &code, &resid));
  CHECK(usb_defer_take(&g_hc[0].deferred, 1, 3, 1, &code, &resid));
  CHECK(code == 1 && resid == 4);

  /* Shared class recognition through the real xHCI parse_config path. */
  {
    static const UINT8 cfg_msc[] = {
      9,2,32,0,1,1,0,0x80,50,
      9,4,0,0,2,0x08,0x06,0x50,0,
      7,5,0x81,2,0,2,0, 7,5,0x02,2,0,2,0
    };
    static const UINT8 cfg_cdc[] = {
      9,2,75,0,2,1,0,0x80,50,
      9,4,0,0,1,0x02,0x02,0x01,0, 7,5,0x83,3,16,0,16,
      9,4,1,0,2,0x0A,0,0,0, 7,5,0x82,2,64,0,0, 7,5,0x02,2,64,0,0
    };
    static const UINT8 cfg_bridge[] = {
      9,2,32,0,1,1,0,0xFF,0,
      9,4,0,0,2,0xFF,0,0,0,
      7,5,0x81,2,64,0,0, 7,5,0x02,2,64,0,0
    };
    static const UINT8 cfg_audio[] = {
      9,2,32,0,1,1,0,0x80,50,
      9,4,0,0,1,0x01,1,0,0, 7,5,0x81,1,16,0,4,
      7,5,0x82,1,16,0,4
    };
    usb_t nu;

    memset(&nu, 0, sizeof(nu));
    nu.vendor = 0x0582u; nu.product = 0x5560u; nu.iface_class = 0;
    CHECK(parse_config(&nu, cfg_msc, sizeof(cfg_msc)) == 0);
    CHECK(nu.kind == USB_KIND_STORAGE && nu.category == USB_CAT_STORAGE);
    CHECK(nu.ep_in_num == 1u && nu.ep_out_num == 2u && nu.ep_in_mps == 512u);

    memset(&nu, 0, sizeof(nu));
    nu.vendor = 0x1234u; nu.product = 0x5678u;
    CHECK(parse_config(&nu, cfg_cdc, sizeof(cfg_cdc)) == 0);
    CHECK(nu.kind == USB_KIND_SERIAL && nu.category == USB_CAT_SERIAL);
    CHECK(nu.serial_kind == USB_SERIAL_CDC_ACM);
    CHECK(nu.serial_ep_int_num == 3u && nu.serial_ep_int_mps == 16u);
    CHECK(nu.ep_in_num == 2u && nu.ep_out_num == 2u &&
          nu.ep_in_mps == 64u && nu.ep_out_mps == 64u);

    memset(&nu, 0, sizeof(nu));
    nu.vendor = 0x0403u; nu.product = 0x6001u;
    CHECK(parse_config(&nu, cfg_bridge, sizeof(cfg_bridge)) == 0);
    CHECK(nu.kind == USB_KIND_SERIAL && nu.serial_kind == USB_SERIAL_FTDI);

    memset(&nu, 0, sizeof(nu));
    nu.vendor = 0x1234u; nu.product = 0x5678u;
    CHECK(parse_config(&nu, cfg_audio, sizeof(cfg_audio)) == 0);
    CHECK(nu.kind == USB_KIND_OTHER && nu.category == USB_CAT_AUDIO);
  }
  return 0;
}
