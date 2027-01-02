#include <stdio.h>
#include <stdlib.h>
#include "kernel.h"
#include "nd.h"
#include "acpi.h"

#define NOVUS_CPU_H
#define NOVUS_IRQ_H
#include "uefi.h"

#define IRQ_FIRST_VECTOR 33u
#define IRQ_LAST_VECTOR 254u
#define IRQ_SPURIOUS_VECTOR 255u
#define IRQ_MAX_LINES 256u
#define IRQ_LOW 1u
#define IRQ_LEVEL 2u
typedef void (*irq_handler_t)(void *ctx);
typedef struct {
  UINT32 gsi, vector, flags, handlers;
  UINT64 count, unhandled;
  const char *name;
} irq_info_t;

static UINT64 test_if;
static UINT32 eoi_count;
static UINT32 io_reads;
static UINT8 port_data[512];
static UINT8 port_aux[512];
static UINT32 port_head, port_tail;
static UINT8 serial_ier;
static UINT8 tx_data[4096];
static UINT32 tx_count;
static UINT32 mmio[8];
static nd_display_t display;

/* ---- scripted 8042 ------------------------------------------------------
 * The plain queue above can only inject bytes. The keyboard bring-up is
 * decided by *commands*: 0x20/0x60 read and write the config byte, 0xAD/0xAE
 * open and close the keyboard port, 0xD4 addresses the aux port, and the
 * device side answers every parameter byte with 0xFA. Without a model of that
 * conversation the retry and watchdog paths cannot be exercised at all, so
 * `m_active` switches io_in8/io_out8 into a small state machine. The old
 * queue-only behaviour stays for test_ps2().
 * Status bits are spelled numerically here because nd_input.c, which defines
 * PS2_ST_*, is included further down. */
static int    m_active;
static UINT8  m_cfg;          /* controller config byte behind 0x20/0x60 */
static int    m_in_busy;      /* status reads that report IN_FULL */
static int    m_drop_kbd_ack; /* keyboard ACKs to swallow (lost-ACK case) */
static int    m_kbd_dead;     /* keyboard answers nothing, not even 0xEE */
static int    m_to_mouse;     /* the next 0x60 write is an aux parameter */
static int    m_cfg_pending;  /* the next 0x60 write is the config byte */
static int    m_busy_ae;      /* fill the input buffer right after 0xAE */
static int    m_port_closed;  /* keyboard port closed: a device byte cannot leave */
static UINT32 m_wedge;        /* device bytes written into a closed port */
static UINT32 m_ff;           /* 0xFF writes that reached the device side */
static UINT32 m_aux_period;   /* one aux byte every N status reads: a moving mouse */
static UINT32 m_aux_reads;
static UINT8  m_cfg_stray;    /* device byte queued ahead of the 0x20 answer */
/* Lock lamps: 0xED takes one parameter byte. The model latches it so a case can
 * assert what the driver told the keyboard, not just that bytes went out. */
static UINT8  m_led;          /* last mask the device latched */
static int    m_ed_pending;   /* the next device byte is the 0xED parameter */
static UINT32 m_ed;           /* 0xED commands that reached the device */
static int    m_drop_param;   /* device bytes to refuse while 0xED is pending */
static UINT32 m_param_drops;  /* parameter bytes the controller refused */
/* Make codes the user was already pressing when the next 0xF4 goes out: they
 * are in the output buffer ahead of its ACK, exactly as on real hardware. */
static int    m_stray_before_f4;
static UINT32 m_cmds, m_ae, m_f4, m_ee, m_kbd_writes, m_cfg_writes;

static void mock_reset(void) {
  m_active = 1;
  m_cfg = 0x44u;
  m_in_busy = 0;
  m_drop_kbd_ack = 0;
  m_kbd_dead = 0;
  m_to_mouse = 0;
  m_cfg_pending = 0;
  m_busy_ae = 0;
  m_port_closed = 0;
  m_wedge = 0;
  m_ff = 0;
  m_aux_period = 0;
  m_aux_reads = 0;
  m_cfg_stray = 0;
  m_led = 0xFFu;
  m_ed_pending = 0;
  m_ed = 0;
  m_drop_param = 0;
  m_param_drops = 0;
  m_stray_before_f4 = 0;
  m_cmds = m_ae = m_f4 = m_ee = m_kbd_writes = m_cfg_writes = 0;
  port_head = 0;
  port_tail = 0;
}

static void mock_reply(UINT8 value, UINT8 aux) {
  if (port_head < 512u) {
    port_data[port_head] = value;
    port_aux[port_head] = aux;
    port_head++;
  }
}

static UINT64 irq_save(void) {
  UINT64 saved = test_if;
  test_if = 0;
  return saved;
}
static void irq_restore(UINT64 flags) { test_if = flags; }
void bsod_key_hook_mods(UINT8 scancode, int down, UINT8 mods) {
  (void)scancode;
  (void)down;
  (void)mods;
}
static void io_wait(void) {}
static void cpuid(UINT32 leaf, UINT32 sub, UINT32 *a, UINT32 *b,
                  UINT32 *c, UINT32 *d) {
  (void)leaf; (void)sub;
  if (a) *a = 0;
  if (b) *b = 0;
  if (c) *c = 0;
  if (d) *d = 0;
}
static UINT8 io_in8(UINT16 port) {
  io_reads++;
  if (port == 0x64u) {
    /* 0x01 out-full, 0x02 in-full: a stuck input buffer is what makes
     * ps2_wait_in() time out and the command byte vanish. */
    if (m_active && m_in_busy > 0) {
      m_in_busy--;
      return 0x03u;
    }
    /* A pointer that keeps reporting while the guest waits on the keyboard:
     * one aux byte every m_aux_period status reads is what a hand on the
     * mouse looks like from inside the 8042's one-byte output buffer. */
    if (m_active && m_aux_period > 0 && (++m_aux_reads % m_aux_period) == 0u) {
      mock_reply(0x08u, 0x20u);
    }
    return port_tail < port_head ? (UINT8)(1u | port_aux[port_tail]) : 0u;
  }
  if (port == 0x60u) {
    return port_data[port_tail++];
  }
  if (port == 0x3FAu) {
    return port_tail < port_head ? 4u : ((serial_ier & 2u) ? 2u : 1u);
  }
  if (port == 0x3FDu) {
    return (UINT8)(0x20u | (port_tail < port_head ? 1u : 0u));
  }
  if (port == 0x3F8u) {
    return port_data[port_tail++];
  }
  return 0u;
}
static void io_out8(UINT16 port, UINT8 value) {
  if (port == 0x3F9u) {
    serial_ier = value;
    return;
  }
  if (port == 0x3F8u) {
    tx_data[tx_count++] = value;
    return;
  }
  if (!m_active || (port != 0x64u && port != 0x60u)) {
    return;
  }
  if (port == 0x64u) {
    m_cmds++;
    m_to_mouse = 0;
    switch (value) {
    case 0xAAu: mock_reply(0x55u, 0); break; /* self test pass */
    case 0xABu: mock_reply(0x00u, 0); break; /* interface test */
    case 0xA9u: mock_reply(0x00u, 0); break; /* aux port test pass */
    case 0x20u:                              /* read config */
      if (m_cfg_stray != 0u) {
        mock_reply(m_cfg_stray, 0);          /* the device spoke first */
        m_cfg_stray = 0;
      }
      mock_reply(m_cfg, 0);
      break;
    case 0x60u: m_cfg_pending = 1; break;    /* write config */
    case 0xAEu: m_ae++;                      /* open keyboard port */
      m_port_closed = 0;
      if (m_busy_ae) {
        m_busy_ae = 0;
        m_in_busy = 100000; /* the next command cannot reach the controller */
      }
      break;
    case 0xADu: m_port_closed = 1; break;    /* close keyboard port */
    case 0xD4u: m_to_mouse = 1; break;       /* next byte goes to aux */
    default: break;
    }
    return;
  }
  /* Data port: a controller parameter or a device byte. */
  if (m_cfg_pending) {
    m_cfg_pending = 0;
    m_cfg = value;
    m_cfg_writes++;
    return;
  }
  if (m_to_mouse) {
    m_to_mouse = 0;
    mock_reply(0xFAu, 0x20u);
    if (value == 0xFFu) {          /* reset: ACK, BAT, device id */
      mock_reply(0xAAu, 0x20u);
      mock_reply(0x00u, 0x20u);
    } else if (value == 0xF2u) {   /* get id */
      mock_reply(0x00u, 0x20u);
    }
    return;
  }
  /* A device byte behind a closed port never reaches the device: it stays in
   * the controller's input buffer, and every later command times out until a
   * reboot. This is the wedge the reset rung used to walk into. */
  if (m_port_closed) {
    m_wedge++;
    m_in_busy = 1000000;
    return;
  }
  m_kbd_writes++;
  if (value == 0xFFu) m_ff++;
  if (value == 0xF4u) m_f4++;
  if (value == 0xEEu) m_ee++;
  if (m_kbd_dead) {
    return; /* scanning off, or the port is closed under the device */
  }
  /* A parameter the controller refuses: the byte never reaches the device, which
   * therefore stays in "waiting for the mask" state. This is the case that used
   * to be answered with a second 0xED. */
  if (m_ed_pending && m_drop_param > 0) {
    m_drop_param--;
    m_param_drops++;
    return;
  }
  if (m_ed_pending) {
    m_ed_pending = 0;
    m_led = value;           /* the parameter byte: lights the three lamps */
    mock_reply(0xFAu, 0);
    return;
  }
  if (value == 0xEDu) {
    m_ed++;
    m_ed_pending = 1;
    mock_reply(0xFAu, 0);    /* and one more ACK for the parameter */
    return;
  }
  if (value == 0xF4u && m_stray_before_f4 > 0) {
    m_stray_before_f4--;
    mock_reply(0x1Eu, 0);    /* the key was already on its way out */
  }
  if (value == 0xF4u || value == 0xEEu) {
    if (m_drop_kbd_ack > 0) {
      m_drop_kbd_ack--;
      return;
    }
    mock_reply(0xFAu, 0);
    if (value == 0xEEu) mock_reply(0xEEu, 0); /* echo */
  } else {
    mock_reply(0xFAu, 0); /* set rate / resolution / scaling */
  }
}
UINT64 lapic_base(void) { return 0xFEE00000u; }
UINT32 lapic_read(UINT64 base, UINT32 reg) {
  (void)base;
  (void)reg;
  return 0;
}
void lapic_write(UINT64 base, UINT32 reg, UINT32 value) {
  (void)base;
  (void)value;
  eoi_count += reg == 0xB0u;
}
void kputs(const char *text) { fputs(text, stdout); }
void kputs_hex(UINT64 value) { printf("%llx", (unsigned long long)value); }
void kputs_dec(UINT64 value) { printf("%llu", (unsigned long long)value); }
const nd_display_t *nd_display(void) { return &display; }
/* nd_input.c clips pointer coordinates against the logical desktop canvas
 * (extended multi-monitor); this suite has no compositor, so no separate
 * canvas exists and the code falls back to nd_display(). */
nd_surface_t *nd_canvas(void) { return 0; }
/* nd_input.c schedules its keyboard ladder on sched_ticks(), which lives in
 * kernel/sched.c and is not part of this suite. Without this stub the file no
 * longer links at all, which is how the ladder's time gate went in with the
 * PS/2 cases silently unbuilt. The clock only moves when a case moves it, so
 * "wait 15 s of ticks" is an exact number of iterations here instead of a
 * wall-clock race. */
static UINT64 test_ticks = 1u;
UINT64 sched_ticks(void) { return test_ticks; }

/* nd_input.c reports every PS/2 key to the stop screen's hidden sequence
 * (kernel/bsod.c). The stop screen owns the glass itself and is not part of
 * this suite. The stub has to sit in this translation unit: the suite is
 * built with -fwhole-program, so a definition in a separate file is
 * internalised and then dropped by --gc-sections, leaving the reference
 * unresolved. */
void bsod_key_hook(UINT8 scancode, int down) {
  (void)scancode;
  (void)down;
}
#include "../kernel/irq.c"
#include "../graphics/nd_inputcfg.c"
#include "../graphics/nd_input.c"
#include "../kernel/serial.c"
#include "../drivers/net/net_e1000.c"

static UINT32 checks;
#define CHECK(condition) do { \
  checks++; \
  if (!(condition)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
    exit(1); \
  } \
} while (0)

static void counted(void *ctx) { (*(UINT32 *)ctx)++; }

static UINT32 probe_regs[0x6000u / 4u];
static UINT8 probe_pages[TX_COUNT + RX_COUNT + 2u][4096]
    __attribute__((aligned(4096)));
static UINT32 allocated, released, fail_after;

int pci_scan(pci_dev_t *out, int max) {
  if (max < 1) return 0;
  memset(out, 0, sizeof(*out));
  out->class_code = 2u;
  out->irq = 20u;
  out->bar[0] = (UINT64)(UINTN)probe_regs;
  return 1;
}
UINT8 net_id_family(UINT16 vendor, UINT16 device) {
  (void)vendor; (void)device;
  return NET_FAMILY_E1000;
}
const char *net_id_name(UINT16 vendor, UINT16 device) {
  (void)vendor; (void)device;
  return "e1000";
}
const char *net_vendor_name(UINT16 vendor) { (void)vendor; return "Intel"; }
int net_count(void) { return 0; }
void net_strcpy(char *dst, UINT32 cap, const char *src) {
  if (cap != 0u) snprintf(dst, cap, "%s", src);
}
void usb_hid_poll(void) {}
void i2c_hid_poll(void) {}
void pci_enable_device(const pci_dev_t *dev) { (void)dev; }
UINT16 pci_read16(UINT8 bus, UINT8 dev, UINT8 fn, UINT8 off) {
  (void)bus; (void)dev; (void)fn; (void)off;
  return 0;
}
void pci_write32(UINT8 bus, UINT8 dev, UINT8 fn, UINT8 off, UINT32 value) {
  (void)bus; (void)dev; (void)fn; (void)off; (void)value;
}
void *pmm_alloc_page(void) {
  if (allocated >= fail_after || allocated >= TX_COUNT + RX_COUNT + 2u) {
    return NULL;
  }
  return probe_pages[allocated++];
}
void *pmm_alloc_contig(UINT32 count) { return count == 1u ? pmm_alloc_page() : NULL; }
void pmm_free_page(void *page) { released += page != NULL; }
void *phys_to_virt(UINT64 phys) { return (void *)(UINTN)phys; }
void net_register(netdev_t *dev) { (void)dev; }

static void test_irq(void) {
  UINT8 table[66];
  acpi_table_t *header = (acpi_table_t *)table;
  UINT32 first = 0, base = 0xFEC00000u, override = 19u;
  UINT16 attrs = 15u;
  UINT32 calls = 0, other = 0;
  irq_info_t info;
  int vector;

  memset(table, 0, sizeof(table));
  header->length = sizeof(table);
  table[44] = 1u;
  table[45] = 12u;
  memcpy(table + 48, &base, 4);
  memcpy(table + 52, &first, 4);
  table[56] = 2u;
  table[57] = 10u;
  table[59] = 9u;
  memcpy(table + 60, &override, 4);
  memcpy(table + 64, &attrs, 2);
  for (first = 0; first < 16u; first++) {
    g_isa_gsi[first] = first;
  }
  CHECK(parse_madt(header));
  CHECK(g_ioapic_count == 1u && g_isa_gsi[9] == 19u);
  table[57] = 0;
  CHECK(!parse_madt(header));
  CHECK(g_isa_gsi[9] == 19u);
  table[57] = 10u;
  table[64] = 2u;
  CHECK(!parse_madt(header));

  g_ioapic[0].base = (UINT32)(UINTN)mmio;
  CHECK((UINTN)mmio <= 0xFFFFFFFFu);
  g_ioapic[0].first = 0;
  g_ioapic[0].pins = 24u;
  g_ready = 1;
  g_next_vector = IRQ_FIRST_VECTOR;
  memset(g_vector_gsi, 0xFF, sizeof(g_vector_gsi));
  test_if = 0x200u;
  vector = irq_register(9u, 0u, counted, &calls, "test-a");
  CHECK(vector == 33 && test_if == 0x200u);
  CHECK(irq_register(19u, IRQ_LOW | IRQ_LEVEL, counted, &other, "test-b") == vector);
  CHECK(irq_register(19u, 0u, counted, &other, "bad-flags") == -1);
  CHECK(irq_query(9u, &info) == 0 && info.gsi == 19u && info.handlers == 2u);
  CHECK(info.flags == (IRQ_LOW | IRQ_LEVEL));
  test_if = 0;
  irq_dispatch((UINT32)vector);
  CHECK(calls == 1u && other == 1u && eoi_count == 1u && test_if == 0u);
  irq_dispatch(IRQ_SPURIOUS_VECTOR);
  CHECK(eoi_count == 1u);
  CHECK(irq_unregister(9u, counted, &calls) == 0);
  irq_dispatch((UINT32)vector);
  CHECK(calls == 1u && other == 2u && eoi_count == 2u);
  CHECK(irq_unregister(19u, counted, &other) == 0);
  CHECK((mmio[4] & IOAPIC_MASK) != 0u);
  irq_dispatch((UINT32)vector);
  CHECK(irq_query(9u, &info) == 0 && info.count == 3u && info.unhandled == 1u);
  CHECK(irq_register(19u, IRQ_LOW | IRQ_LEVEL, counted, &calls, "again") == vector);
  CHECK(irq_register(99u, 0, counted, &calls, "invalid") == -1);
  CHECK(irq_unregister(19u, counted, &calls) == 0);
}

static UINT32 masked;
static void mask_device(void *ctx) { (void)ctx; masked++; }

static void test_accounting(void) {
  irq_stats_t st;
  UINT32 calls = 0, vectors[IRQ_VECTOR_USABLE], extra, i;
  int v = irq_register(19, 0, counted, &calls, "rate");
  CHECK(v > 0 && irq_register(19, 0, counted, &calls, "rate") == v);
  CHECK(irq_leak_count() == 1 && irq_handler_total() == 1);
  CHECK(irq_delivered_total() == 2 && irq_unhandled_total() == 1);
  for (i = 0; i < 1000000u; i++) {
    if (i % 1000u == 0) irq_tick_account();
    irq_dispatch((UINT32)v);
  }
  CHECK(calls == 1000000u && !irq_lost_total() && !irq_storm_count());
  irq_tick_account();
  for (i = 0; i < IRQ_STORM_RATE_WARN + 2; i++) irq_dispatch((UINT32)v);
  CHECK(irq_storm_count() == 1 && irq_lost_total() == 2);
  CHECK((mmio[4] & IOAPIC_MASK) && calls == 1000000u + IRQ_STORM_RATE_WARN);
  CHECK(irq_register(19, 0, counted, &calls, "recover") == v);
  CHECK(!(mmio[4] & IOAPIC_MASK));
  irq_dispatch((UINT32)v);
  CHECK(calls == 1000001u + IRQ_STORM_RATE_WARN);
  CHECK(irq_unregister(19, counted, &calls) == 0);
  CHECK(irq_unregister(19, counted, &calls) == -1);
  for (i = 0; i < IRQ_VECTOR_USABLE; i++) {
    CHECK(irq_msi_register(&vectors[i], counted, &calls, "msi") == 0);
    CHECK(vectors[i] != 128 && vectors[i] != IRQ_SPURIOUS_VECTOR);
  }
  CHECK(irq_msi_register(&extra, counted, &calls, "full") == -1);
  CHECK(!irq_stats(&st) && !st.vectors_free && st.msi_live == IRQ_VECTOR_USABLE);
  CHECK(irq_msi_set_mask(vectors[0], mask_device) == 0);
  for (i = 0; i < IRQ_STORM_RATE_WARN + 5; i++) irq_dispatch(vectors[0]);
  CHECK(masked == 1 && irq_storm_count() == 2 && irq_lost_total() == 7);
  for (i = 0; i < IRQ_VECTOR_USABLE; i++) {
    CHECK(irq_msi_unregister(vectors[i]) == 0);
    CHECK(irq_msi_unregister(vectors[i]) == -1);
  }
  CHECK(irq_stats(&st) == 0 && st.leak == 0 && st.handlers == 0);
  CHECK(st.dispatches == st.delivered + st.unhandled + st.lost);
  CHECK(st.registered == st.unregistered && st.vectors_free == IRQ_VECTOR_USABLE);
  CHECK(irq_registered_count() == irq_unregistered_count());
  puts("IRQ: 1000000 normal deliveries, 2 floods contained, all vectors free");
}

static void test_ps2(void) {
  nd_event_t event;
  UINT32 before;
  UINT32 index;

  memset(&display, 0, sizeof(display));
  /* The real boot path calls this before any PS/2 byte is decoded; without
   * it the packet length stays 0 and a three-byte packet never completes. */
  nd_input_init();
  g_mx = 100;
  g_my = 100;
  port_head = 5;
  port_tail = 0;
  port_data[0] = 0x1Eu;
  port_data[1] = 0x9Eu;
  port_data[2] = 0x08u;
  port_data[3] = 5u;
  port_data[4] = 2u;
  port_aux[2] = port_aux[3] = port_aux[4] = 0x20u;
  ps2_irq(NULL);
  CHECK(port_tail == port_head && g_raw_head == 5u);
  CHECK(!nd_input_pop(&event));
  before = io_reads;
  nd_input_poll();
  CHECK(io_reads > before && port_tail == port_head);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE);
  CHECK(event.x == 105 && event.y == 98 && !nd_input_pop(&event));
  port_tail = 0;
  port_head = 1;
  nd_input_poll();
  CHECK(port_tail == 1u && nd_input_pop(&event) &&
        event.type == ND_EV_KEY && event.key == 'a');
  g_raw_head = ND_RAW_QUEUE - 1u;
  g_raw_tail = 0;
  port_head = 1;
  port_tail = 0;
  ps2_irq(NULL);
  CHECK(g_raw_dropped == 1u && port_tail == 1u);
  for (index = 0; index < ND_EVENT_QUEUE + 8u; index++) {
    nd_input_push(&event);
  }
  CHECK((g_head + 1u) % ND_EVENT_QUEUE == g_tail);

  /* Numeric keypad. Set 1 sends 0x47..0x53 without the 0xE0 prefix, so these
   * bytes are only ever the pad; the decoder used to look them up in the
   * printable map, find nothing there and drop them. NumLock (0x45) picks
   * between the digits and the navigation labels printed on the same keys. */
  while (nd_input_pop(&event)) {
    /* the queue was filled to the brim above */
  }
  g_num = 1;
  g_extended = 0;
  key_down(0x48u); /* KP8 */
  key_down(0x52u); /* KP0 */
  key_down(0x53u); /* KP. */
  key_down(0x4Au); /* KP- */
  key_down(0x4Eu); /* KP+ */
  key_down(0x37u); /* KP* */
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == '8');
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == '0');
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == '.');
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == '-');
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == '+');
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == '*');
  CHECK(!nd_input_pop(&event));
  key_down(0x45u); /* NumLock off: the pad becomes the navigation cluster */
  key_down(0x47u); /* KP7 -> Home */
  key_down(0x48u); /* KP8 -> Up */
  key_down(0x4Bu); /* KP4 -> Left */
  key_down(0x51u); /* KP3 -> PgDn */
  key_down(0x53u); /* KP. -> Delete */
  key_down(0x4Cu); /* KP5: nothing, and nothing logged as swallowed */
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == ND_KEY_HOME);
  CHECK(nd_input_pop(&event) && event.key == ND_KEY_UP);
  CHECK(nd_input_pop(&event) && event.key == ND_KEY_LEFT);
  CHECK(nd_input_pop(&event) && event.key == ND_KEY_PGDN);
  CHECK(nd_input_pop(&event) && event.key == ND_KEY_DELETE);
  CHECK(!nd_input_pop(&event));
  key_down(0x45u); /* back to digits */
  key_down(0x47u);
  CHECK(nd_input_pop(&event) && event.key == '7');
  CHECK(!nd_input_pop(&event));
}

/* irq_unregister() only masks a line; it keeps the vector and the flags, so a
 * gsi reused by the next case would be refused for a stale reason. Clearing
 * the two lines the PS/2 driver owns keeps the cases independent. */
static void ps2_lines_clear(void) {
  UINT32 v;

  for (v = IRQ_FIRST_VECTOR; v <= IRQ_LAST_VECTOR; v++) {
    if (g_vector_gsi[v] == 1u || g_vector_gsi[v] == 12u) {
      g_vector_gsi[v] = 0xFFu;
    }
  }
  memset(&g_lines[1], 0, sizeof(g_lines[1]));
  memset(&g_lines[12], 0, sizeof(g_lines[12]));
}

/* Poll n times with the synthetic clock advancing one tick per pass, the way
 * the 10 ms timer feeds nd_input_poll() on the real machine. The ladder is
 * budgeted in wall time, so a case that wants "a rung has had its chance"
 * has to move that clock, not just count poll passes. */
static void ps2_poll_ticks(UINT32 n) {
  UINT32 i;

  for (i = 0; i < n; i++) {
    test_ticks++;
    nd_input_poll();
  }
}

/* Bring-up and self-repair of the keyboard. Every case below drives the
 * scripted 8042 through nd_input_init()/nd_input_poll() and asserts on what
 * went out on the wire, because "the keyboard works" is not observable from a
 * unit test otherwise. */
static void test_ps2_bringup(void) {
  nd_event_t event;
  irq_info_t info;
  UINT32 i;
  UINT32 keys = 0;

  /* 1. A well-behaved controller: one 0xAE + one 0xF4, both IRQ lines up. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  CHECK(g_ps2_kbd_enable == 1u);
  CHECK(m_ae == 1u && m_f4 == 1u);
  /* The lamps are written once the keyboard takes 0xF4: 0xED plus the mask the
   * decoder starts from (NumLock lit, CapsLock off). Nothing in the 8042 can
   * report the firmware's lock state, so the driver states its own instead of
   * leaving the lamps showing a state that contradicts the next keystroke. */
  CHECK(m_led == 0x02u && m_ed == 1u && g_led_sets == 1u);
  CHECK(g_led_pending == 0u && g_led_mask == 0x02u);
  CHECK(m_cfg_writes >= 1u);
  CHECK(g_ps2_irq == 1u);
  CHECK(irq_query(1u, &info) == 0 && info.handlers >= 1u);
  CHECK(irq_query(12u, &info) == 0 && info.handlers >= 1u);

  /* 2. The first 0xF4 ACK is lost: the pair must be retried, not abandoned.
   * Before the retry existed this left g_ps2_kbd_enable at 0 with the device
   * still scanning off - a keyboard that stays dead until the next boot. */
  mock_reset();
  ps2_lines_clear();
  m_drop_kbd_ack = 1;
  nd_input_init();
  CHECK(m_f4 == 2u && g_ps2_kbd_enable == 1u);

  /* 3. The controller's input buffer is full when 0xF4 is about to be
   * written: the byte used to disappear without a trace. It is now reported
   * and retried. */
  mock_reset();
  ps2_lines_clear();
  m_busy_ae = 1;
  nd_input_init();
  CHECK(m_ae == 2u && m_f4 == 1u && g_ps2_kbd_enable == 1u);

  /* 4. IRQ12 cannot be registered (a level-triggered ACPI override wins):
   * the keyboard's IRQ1 must stay, which the old branch tore down. */
  mock_reset();
  ps2_lines_clear();
  {
    UINT32 squatter = 0;

    CHECK(irq_register(12u, IRQ_LOW | IRQ_LEVEL, counted, &squatter,
                       "aux-taken") >= 0);
    nd_input_init();
    CHECK(g_ps2_irq == 2u);
    CHECK(irq_query(1u, &info) == 0 && info.handlers >= 1u);
  }

  /* 5. An idle keyboard answers the 0xEE probe: no re-arm, no stray key. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  m_ee = 0;
  m_f4 = 0;
  g_kbd_repairs = 0;
  ps2_poll_ticks(ND_KBD_GRACE_TICKS + ND_KBD_SILENT_POLLS + 20u);
  CHECK(m_ee >= 1u && m_f4 == 0u && g_kbd_repairs == 0u);
  while (nd_input_pop(&event)) {
    keys++;
  }
  CHECK(keys == 0u);

  /* 6. A keyboard that stops answering is re-armed after the silence
   * window, and the attempts inside the re-arm are the retried ones. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  m_ee = 0;
  m_f4 = 0;
  g_kbd_repairs = 0;
  m_kbd_dead = 1;
  ps2_poll_ticks(ND_KBD_GRACE_TICKS + ND_KBD_SILENT_POLLS + 20u);
  CHECK(m_ee == 1u);
  CHECK(g_kbd_repairs == 1u);
  CHECK(m_f4 == 3u); /* one 0xAE/0xF4 pair per PS2_TRIES attempt */
  CHECK(g_ps2_kbd_enable == 2u);

  /* 7. The ladder is finite and ordered: the remaining re-arms, then one
   * device reset, then one controller re-init. A rung needs the silence
   * window to reopen *and* the inter-rung gap to pass, and the watchdog
   * restarts the window on every look it takes, so step in whole windows and
   * stop the moment the last rung has run - a fixed overshoot would walk into
   * the verdict case below. */
  for (i = 0; i < 12u && g_kbd_reinits == 0u; i++) {
    ps2_poll_ticks(ND_KBD_RUNG_GAP_TICKS + 100u);
  }
  CHECK(g_kbd_repairs == ND_KBD_REPAIR_MAX);
  CHECK(g_kbd_resets == ND_KBD_RESET_MAX);
  CHECK(g_kbd_reinits == ND_KBD_REINIT_MAX);
  CHECK(g_kbd_gaveup == 0u);

  /* 7b. One more silence window spends the ladder: the verdict is printed on
   * the probe that finds the last rung exhausted, so 0xEE did go out. */
  m_ee = 0;
  ps2_poll_ticks(ND_KBD_RUNG_GAP_TICKS + ND_KBD_SILENT_POLLS + 20u);
  CHECK(g_kbd_gaveup == 1u);
  CHECK(m_ee == 1u);

  /* 7c. The verdict is no longer permanent: the probe stays off for the slow
   * interval, then one slow re-arm goes out. A wedge that clears later (a
   * re-run POST, an EC reopening the port) recovers without a reboot. */
  m_ee = 0;
  m_f4 = 0;
  ps2_poll_ticks(ND_KBD_SILENT_POLLS + 100u);
  CHECK(m_ee == 0u && m_f4 == 0u && g_kbd_slow_retries == 0u);
  ps2_poll_ticks(ND_KBD_SLOW_TICKS + 20u);
  CHECK(g_kbd_slow_retries == 1u);
  CHECK(m_f4 >= 1u);

  /* 8. A live byte still reaches the decoder with the watchdog in the poll
   * path: the probe must not have eaten the keyboard stream. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  g_kbd_silent = 0;
  mock_reply(0x1Eu, 0); /* 'a' make code */
  nd_input_poll();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
  CHECK(g_kbd_silent == 0u); /* a byte resets the silence counter */

  /* 9. A moving mouse must not hide a dead keyboard. The pointer's bytes and
   * the keyboard's arrive through the same one-byte output buffer, so the old
   * probe read the next mouse byte as "the device spoke, it is alive", and a
   * mouse byte waiting when the silence window closed reset the counter before
   * the probe ran. The measured result was the open field report: the keyboard
   * stops delivering for the rest of the session, the pointer keeps working,
   * and no [PS2] line ever appears - the ladder never got to run. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  m_ee = 0;
  m_f4 = 0;
  g_kbd_repairs = 0;
  m_kbd_dead = 1;      /* the keyboard answers nothing */
  m_aux_period = 4u;   /* the hand is on the mouse the whole time */
  ps2_poll_ticks(ND_KBD_GRACE_TICKS + ND_KBD_SILENT_POLLS + 20u);
  CHECK(g_kbd_repairs == 1u); /* the ladder ran instead of believing the mouse */
  CHECK(m_ee == 1u);
  CHECK(m_f4 == 3u);          /* one 0xAE/0xF4 pair per PS2_TRIES attempt */
  m_aux_period = 0;

  /* 9b. The budget is per wedge, not per boot. A keyboard rescued by a real
   * keystroke never reaches the 0xEE probe: the byte zeroes the silence
   * counter in the same pass, the watchdog returns at its first line, and
   * g_kbd_ladder_used stayed 1 forever. Every later wedge then kept its rung
   * spent, so a long session that wedged three times was left with nothing but
   * the 18000-tick slow re-arm - the open field report "the keyboard never
   * comes back until I restart". A decoded key is the same proof of life the
   * echo is, so it refunds the ladder. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  m_ee = 0;
  m_f4 = 0;
  m_kbd_dead = 1;                 /* wedge one */
  ps2_poll_ticks(ND_KBD_GRACE_TICKS + ND_KBD_SILENT_POLLS + 20u);
  CHECK(g_kbd_repairs == 1u);
  CHECK(g_kbd_ladder_used == 1u);

  /* A reply is not a key: 0xFA sitting in the buffer must not refund anything,
   * or any stray ACK would hand the ladder an unbounded budget. */
  mock_reply(0xFAu, 0);
  nd_input_poll();
  CHECK(g_kbd_ladder_used == 1u && g_kbd_repairs == 1u);

  /* The wedge clears and a real key gets through: budget back to full. */
  m_kbd_dead = 0;
  mock_reply(0x1Eu, 0);           /* 'a' make code */
  nd_input_poll();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
  CHECK(g_kbd_ladder_used == 0u);
  CHECK(g_kbd_repairs == 0u);
  CHECK(g_kbd_next_retry == 0u);  /* no leftover slow-re-arm interval */

  /* The next wedge starts from rung one again instead of inheriting the spent
   * ladder. */
  m_kbd_dead = 1;
  m_f4 = 0;
  m_ee = 0;
  ps2_poll_ticks(ND_KBD_SILENT_POLLS + 60u);
  CHECK(g_kbd_repairs == 1u);
  CHECK(m_f4 == 3u);              /* one 0xAE/0xF4 pair per PS2_TRIES attempt */

  /* 10. The controller's answer to 0x20 must not be read from the keyboard.
   * Rung three of the ladder runs immediately behind a 0xFF reset and a failed
   * 0xF4, so a 0xFA or the slow BAT 0xAA can still be sitting in the shared
   * output buffer when the config byte is fetched. Written back unmasked, a
   * make code like 0x1E becomes 0x1F and a reply like 0xFA becomes 0xFB: both
   * set bit 4, the keyboard clock disable, and turn a keyboard the ladder was
   * about to rescue into one that is silent for the rest of the boot while the
   * pointer - USB on the affected machine - keeps working. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  CHECK((m_cfg & 0x46u) == 0x46u); /* bring-up leaves irq + translation on */
  m_cfg_stray = 0x1Eu;             /* a make code ahead of the answer */
  CHECK(ps2_kbd_reinit() == 1);
  CHECK((m_cfg & 0x46u) == 0x46u);
  CHECK((m_cfg & 0x38u) == 0u);    /* no clock line disabled */
  m_cfg_stray = 0xFAu;             /* the other shape: a device reply */
  CHECK(ps2_kbd_reinit() == 1);
  CHECK((m_cfg & 0x46u) == 0x46u);
  CHECK((m_cfg & 0x38u) == 0u);
  /* A configuration that really does gate the keyboard clock - firmware state,
   * not a misread - must come back out with the clock open. Read-and-write-back
   * left it gated, so the rung meant to reopen the port closed it instead. */
  m_cfg = 0x54u;
  CHECK(ps2_kbd_reinit() == 1);
  CHECK((m_cfg & 0x41u) == 0x41u); /* keyboard irq + translation kept on */
  CHECK((m_cfg & 0x38u) == 0u);
  /* The make code the config read skipped is still a real keystroke: it must
   * reach the decoder instead of being thrown away with the stray reply. */
  nd_input_poll();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');

  /* 11. Rung two must open the port before it writes 0xFF. A firmware POST, a
   * suspend/resume or a lost 0xAE leaves the keyboard port closed; a device
   * byte written into a closed port is never clocked out, it just occupies the
   * controller's input buffer, after which every command - including the 0x60
   * write that would reopen the port - times out until a reboot. That is the
   * field report "the keyboard never comes back until I restart", and the old
   * order walked into it at the worst moment: the rung meant to rescue a
   * silent keyboard was the one that made it unrecoverable. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  m_kbd_dead = 1;
  m_port_closed = 1;                 /* the port was closed behind the driver */
  g_kbd_silent = ND_KBD_SILENT_POLLS;
  g_kbd_repairs = ND_KBD_REPAIR_MAX; /* skip ahead to the reset rung */
  g_kbd_resets = 0;
  g_kbd_reinits = 0;
  g_kbd_gaveup = 0;
  g_kbd_next_retry = 0;
  m_ff = 0;
  nd_input_poll();
  CHECK(g_kbd_resets == 1u);
  CHECK(m_ff == 1u);      /* the reset byte did reach the device side */
  CHECK(m_wedge == 0u);   /* and only after 0xAE had opened the port */
  CHECK(g_in_busy == 0u); /* nothing was left wedged in the input buffer */

  /* 11b. Counter-check, so the assertion above cannot pass vacuously: the old
   * order - 0xFF straight to 0x60 - does wedge this mock, and the command that
   * would open the port is then refused for good. */
  mock_reset();
  m_port_closed = 1;
  CHECK(ps2_write(0xFFu) == 1);
  CHECK(m_wedge == 1u);
  CHECK(ps2_cmd(0xAEu) == 0); /* every later command times out */
  mock_reset();

  /* 12. A repair rung runs while the user may be typing. The flush after it
   * used to drop up to 64 bytes unconditionally, make codes included, so a
   * repair that worked could still lose the keystroke that proved it. Replies
   * to commands already given up on still go, and a dropped pointer byte now
   * marks a gap instead of silently breaking the mouse packet. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  g_raw_head = 0;
  g_raw_tail = 0;
  g_raw_gap = 0;
  g_kbd_flush_kept = 0;
  mock_reply(0x1Eu, 0);     /* 'a', pressed during the rung */
  mock_reply(0xFAu, 0);     /* a reply to a command that is already gone */
  mock_reply(0x08u, 0x20u); /* half a pointer packet */
  ps2_flush_keep(1);
  CHECK(g_kbd_flush_kept == 1u);
  CHECK((g_raw_head + ND_RAW_QUEUE - g_raw_tail) % ND_RAW_QUEUE == 1u);
  CHECK(g_raw_gap == 1u); /* the dropped pointer byte broke its packet */
  nd_input_poll();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');

  /* 12b. Bring-up still drops everything: those bytes predate the driver. */
  mock_reply(0x1Eu, 0);
  ps2_flush();
  CHECK(g_raw_head == g_raw_tail);

  /* 12c. A repair rung also runs while a key is *held*, so the byte in front of
   * the reply can be a break code. "bit 7 set" is not "reply": 0xAA is the left
   * Shift release and 0x9D the Ctrl release, both spelled exactly like the
   * command answers 0xAA/0xFE. The bit-7 test dropped them, key_up() never ran,
   * and g_shift/g_ctrl stayed set - after a successful repair every following
   * keystroke arrived shifted or as a control code, which reads as a keyboard
   * that is still broken. Only the values no set-2 break code can take are
   * dropped now. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  g_raw_head = 0;
  g_raw_tail = 0;
  g_raw_gap = 0;
  mock_reply(0x2Au, 0);  /* left Shift down */
  mock_reply(0x1Du, 0);  /* left Ctrl down */
  nd_input_poll();
  CHECK(g_shift == 1 && g_ctrl == 1);
  mock_reply(0xAAu, 0);  /* Shift up, sitting in front of a reply */
  mock_reply(0x9Du, 0);  /* Ctrl up */
  mock_reply(0xFAu, 0);  /* and the answer to a command already gone */
  ps2_flush_keep(1);
  CHECK(g_kbd_flush_kept == 2u);  /* both releases survived the flush */
  CHECK(g_raw_gap == 0u);         /* and neither was read as a pointer byte */
  nd_input_poll();
  CHECK(g_shift == 0 && g_ctrl == 0);
  CHECK(!nd_input_pop(&event));   /* a release is state, not a keystroke */

  /* 12d. Counter-check on the same path: the byte that really is a reply is
   * still dropped, so 12c cannot pass by keeping everything. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  g_raw_head = 0;
  g_raw_tail = 0;
  g_raw_gap = 0;
  g_kbd_flush_kept = 0;
  mock_reply(0xFAu, 0);
  mock_reply(0xFEu, 0);
  mock_reply(0xFFu, 0);
  mock_reply(0xEEu, 0);
  ps2_flush_keep(1);
  CHECK(g_kbd_flush_kept == 0u);
  CHECK(g_raw_head == g_raw_tail);

  /* 12e. Pause/Break is not a scan code: set 2 sends E1 1D 45 E1 9D C5 for one
   * press. Only the E1 used to be skipped, so 0x1D latched Ctrl and 0x45
   * toggled NumLock - pressing Pause flipped the numeric pad between digits
   * and navigation and moved its lamp - while nothing had been pressed on the
   * pad. The whole sequence is swallowed now, and the decoder must be back in
   * normal state on the next byte. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  g_raw_head = 0;
  g_raw_tail = 0;
  g_raw_gap = 0;
  {
    static const UINT8 pause_seq[6] = {0xE1u, 0x1Du, 0x45u,
                                       0xE1u, 0x9Du, 0xC5u};
    UINT8 num_before = (UINT8)g_num;
    UINT32 i;

    for (i = 0; i < 6u; i++) {
      mock_reply(pause_seq[i], 0);
      nd_input_poll();
    }
    CHECK(g_num == num_before);          /* the pad's mode did not flip */
    CHECK(g_shift == 0 && g_ctrl == 0 && g_alt == 0);
    CHECK(!nd_input_pop(&event));        /* Pause is not a character */
    /* Counter-check: a real Ctrl press right after still works, so 12e cannot
     * pass by ignoring 0x1D/0x45 everywhere. */
    mock_reply(0x1Du, 0);
    nd_input_poll();
    CHECK(g_ctrl == 1);
    mock_reply(0x9Du, 0);
    nd_input_poll();
    CHECK(g_ctrl == 0);
    mock_reply(0x1Eu, 0);                /* 'a' */
    nd_input_poll();
    CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
  }
}

/* Lock lamps follow the keys. Nothing in the 8042 can be asked which lock is
 * lit - the lamps belong to the keyboard - so the two states can only agree if
 * the driver writes the mask on every change and once at bring-up. Before
 * this the lamps kept the firmware's boot state while the decoder uppercased
 * from its own, and a machine whose firmware boots with NumLock off showed a
 * dark lamp over a pad that typed digits. */
static void test_ps2_leds(void) {
  nd_event_t event;

  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  CHECK(m_led == 0x02u && g_led_pending == 0u); /* bring-up synced them */

  /* NumLock off: the lamp goes with it. key_down() runs in the IRQ handler and
   * only leaves a flag; the command goes out from the poll pass. */
  key_down(0x45u);
  CHECK(g_led_pending == 1u);
  CHECK(m_ed == 1u);              /* nothing new from interrupt context */
  nd_input_poll();
  CHECK(m_led == 0x00u && g_led_mask == 0x00u && g_led_pending == 0u);

  /* CapsLock: lamp on, and the next letter really is uppercase. */
  key_down(0x3Au);
  nd_input_poll();
  CHECK(m_led == 0x04u && g_led_mask == 0x04u);
  key_down(0x1Eu); /* 'a' */
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'A');

  /* In sync already: no conversation, which on a real keyboard is two round
   * trips that would otherwise be paid on every poll pass. */
  {
    UINT32 ed = m_ed;

    nd_input_poll();
    CHECK(m_ed == ed);
  }

  /* A keyboard that does not take 0xED is asked three times and then left
   * alone: one attempt per poll pass would cost the rest of the session a
   * timeout after a timeout. What is left behind is a *parameter* debt, not a
   * command to retry - see test_ps2_led_parameter() for why that one is never
   * abandoned. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();                /* the bring-up set went out and was taken */
  m_kbd_dead = 1;
  g_led_pending = 1u;
  g_num = 0;                      /* differs from the lit 0x02 */
  nd_input_poll();
  CHECK(g_led_fails == 1u && g_led_pending == 1u && g_led_gaveup == 0u);
  CHECK(g_kbd_param_pending == 1u); /* 0xED was written; only its ACK was lost */
  g_led_param_wait = 0u;            /* skip the rate limit, not the debt */
  nd_input_poll();
  g_led_param_wait = 0u;
  nd_input_poll();
  CHECK(g_led_fails == 3u && g_led_pending == 1u && g_led_gaveup == 0u);
  CHECK(g_kbd_param_pending == 1u); /* still owed: a dead device cannot clear it */
  m_kbd_dead = 0;
  /* None of that may take the key path with it. */
  mock_reply(0x1Eu, 0);
  nd_input_poll();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
  g_caps = 0;
  g_num = 1;
}

/* 0xED takes a parameter byte, and the device treats whatever arrives next as
 * that parameter. Retrying the command instead of the parameter is how a
 * keyboard ends up with 0xED latched as its lamp mask, and how one whose
 * parameter byte the controller refuses ends up waiting for a parameter for the
 * rest of the session - every later scan code is swallowed as that byte, so the
 * keyboard "stops working until reboot" while the mouse keeps working.
 *
 * Three things are pinned here:
 *   - a lost ACK to 0xED does not produce a second 0xED (m_ed stays 1) and the
 *     real mask still reaches the device;
 *   - a parameter the controller refuses is kept pending and delivered on the
 *     next poll pass, without a second 0xED;
 *   - a parameter that keeps being refused is retried at a slow rate instead of
 *     being given up on, and lands as soon as the controller takes bytes again.
 *
 * The last one is the difference between "the lamps are stale" and "the
 * keyboard is dead until reboot": once 0xED has been acknowledged the device
 * is in command state, and it reads every scan code it sends as the missing
 * parameter until one arrives. Dropping the retry with the command budget is
 * what made that state permanent. */
static void test_ps2_led_parameter(void) {
  nd_event_t event;
  UINT32 ed_base;

  /* A: the ACK to 0xED is lost. The command still reached the keyboard. */
  g_caps = 0;
  g_num = 1;                      /* bring-up lights NumLock: m_led = 0x02 */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  CHECK(m_led == 0x02u && g_kbd_param_pending == 0u);
  ed_base = m_ed;                 /* bring-up already sent one 0xED */
  m_drop_kbd_ack = 1;
  g_num = 0;                      /* differs from the lit 0x02 */
  g_led_pending = 1u;
  nd_input_poll();
  CHECK(m_ed == ed_base + 1u);    /* one command byte, not two */
  CHECK(m_led == 0x00u);          /* the device latched the mask, not 0xED */
  CHECK(g_kbd_param_pending == 0u && g_led_pending == 0u && g_led_mask == 0x00u);

  /* B: the parameter byte is refused once. It has to be delivered on the next
   * pass; a second 0xED here would hand the device the wrong parameter. */
  g_caps = 0;
  g_num = 1;
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  CHECK(m_led == 0x02u);
  ed_base = m_ed;
  m_drop_param = 1;
  g_num = 0;
  g_led_pending = 1u;
  nd_input_poll();
  CHECK(m_ed == ed_base + 1u && m_param_drops == 1u);
  CHECK(m_led == 0x02u);          /* still the old lamps: nothing landed */
  CHECK(g_kbd_param_pending == 1u && g_led_pending == 1u);
  nd_input_poll();                /* the next pass delivers the kept parameter */
  CHECK(m_ed == ed_base + 1u);    /* and does not start over with 0xED */
  CHECK(m_led == 0x00u && g_kbd_param_pending == 0u);
  CHECK(g_led_mask == 0x00u && g_led_pending == 0u);
  /* The keyboard kept reporting keys throughout. */
  mock_reply(0x1Eu, 0);
  nd_input_poll();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');

  /* C: a device that never takes the parameter. The command is not re-sent and
   * the retries are spaced out, but the debt is never dropped: while the device
   * waits for that byte it reports no keys at all, so abandoning it is the one
   * outcome this path cannot afford. */
  g_caps = 0;
  g_num = 1;
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  m_drop_param = 100;
  g_num = 0;
  g_led_pending = 1u;
  ed_base = m_ed;
  nd_input_poll();                /* 0xED acknowledged, the mask is refused */
  CHECK(g_kbd_param_pending == 1u);
  g_led_param_wait = 0u;          /* skip the rate limit, not the debt */
  nd_input_poll();
  g_led_param_wait = 0u;
  nd_input_poll();
  CHECK(g_kbd_param_pending == 1u);
  CHECK(g_led_gaveup == 0u && g_led_pending == 1u); /* still owed, still tried */
  CHECK(m_ed == ed_base + 1u);    /* the command is never re-sent */
  CHECK(g_led_param_wait != 0u);  /* and each try is spaced out */
  CHECK(m_led == 0x02u);          /* nothing has landed yet */
  /* A fourth pass proves the debt outlives the command budget: with the retry
   * tied to ND_LED_TRIES_MAX this is exactly where the old code walked away
   * from a keyboard that could no longer report a key. */
  g_led_param_wait = 0u;
  nd_input_poll();
  CHECK(g_kbd_param_pending == 1u && g_led_gaveup == 0u);

  /* D: the controller takes bytes again, so the owed parameter lands and the
   * keyboard starts reporting keys instead of swallowing them. */
  m_drop_param = 0;
  g_led_param_wait = 0u;
  nd_input_poll();
  CHECK(m_led == 0x00u);
  CHECK(g_kbd_param_pending == 0u && g_led_mask == 0x00u && g_led_pending == 0u);
  CHECK(g_led_fails == 0u);       /* budget handed back with the device state */
  mock_reply(0x1Eu, 0);
  nd_input_poll();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
  g_caps = 0;
  g_num = 1;
}

/* What a keyboard answer has to survive: the user typing while the command is
 * in flight.
 *
 * ps2_read_kbd() hands back the first non-aux byte it finds, and 0xF4 and 0xFF
 * used to be answered that way. A make code already in the output buffer was
 * therefore read *as the answer*: the command was judged refused, the keystroke
 * was gone with it, and for 0xF4 the loss was not one key. nd_input_init()
 * records a refused 0xF4 as g_ps2_kbd_enable == 2 and skips the bring-up lamp
 * sync, and kbd_led_flush() returns on its first line from then on - so the
 * lock lamps disagreed with the decoder for the rest of the session (dark
 * NumLock over a pad that types digits, CapsLock lamp off while the next letter
 * comes out uppercase), and nothing ever asked again: the ladder only fires
 * after ND_KBD_SILENT_POLLS empty passes, which a scanning keyboard never
 * leaves.
 *
 * ps2_kbd_reply() is the reader that keeps the keystroke and waits for a real
 * reply. Its old filter was "bit 7 set", which is also true of every break code
 * (0x9E, 0x8A, ...), so a key *release* could still be taken for an answer. */
static void test_ps2_kbd_answers(void) {
  nd_event_t event;

  /* 1. A make code in front of the 0xF4 ACK is neither the answer nor lost. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  g_raw_head = 0;
  g_raw_tail = 0;
  g_raw_gap = 0;
  mock_reply(0x1Eu, 0);          /* 'a', pressed as 0xF4 goes out */
  CHECK(ps2_kbd_arm("test arm") == 1);
  CHECK((g_raw_head + ND_RAW_QUEUE - g_raw_tail) % ND_RAW_QUEUE == 1u);
  nd_input_poll();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');

  /* 2. A break code is a key release, not a reply, even though bit 7 is set. */
  mock_reset();
  ps2_lines_clear();
  nd_input_init();
  {
    UINT8 reply = 0u;

    mock_reply(0x9Eu, 0);        /* 'a' released */
    mock_reply(0xFAu, 0);        /* the real ACK, behind it */
    CHECK(ps2_kbd_reply(&reply, PS2_TMO_CMD) == 1 && reply == 0xFAu);
    mock_reply(0x9Eu, 0);
    CHECK(ps2_kbd_arm("test arm") == 1);
    CHECK((g_raw_head + ND_RAW_QUEUE - g_raw_tail) % ND_RAW_QUEUE >= 1u);
  }
  g_raw_head = 0;
  g_raw_tail = 0;

  /* 3. A keystroke in flight during bring-up no longer costs the lock lamps:
   * the mock answers 0x1E just before it answers 0xF4. */
  mock_reset();
  ps2_lines_clear();
  m_stray_before_f4 = 1;
  nd_input_init();
  CHECK(g_ps2_kbd_enable == 1u);
  CHECK(m_led == 0x02u);         /* the lamp sync ran after all */
  CHECK(g_led_pending == 0u);
  g_raw_head = 0;
  g_raw_tail = 0;

  /* 4. A 0xF4 whose ACK really was lost: nothing in the boot asks again, so the
   * poll pass retries it, and the lamp sync bring-up skipped happens then. */
  g_caps = 0;
  g_num = 1;
  mock_reset();
  ps2_lines_clear();
  m_drop_kbd_ack = PS2_TRIES;    /* every bring-up attempt loses its ACK */
  nd_input_init();
  CHECK(g_ps2_kbd_enable == 2u);
  CHECK(m_led == 0xFFu);         /* no lamp write was attempted */
  CHECK(g_led_pending == 0u);
  CHECK(g_kbd_arm_wait == 0u);   /* the first retry is immediate */
  m_drop_kbd_ack = 0;
  nd_input_poll();
  CHECK(g_ps2_kbd_enable == 1u);
  CHECK(g_led_pending == 1u);
  nd_input_poll();               /* the skipped sync, one pass later */
  CHECK(m_led == 0x02u && g_led_pending == 0u && g_led_mask == 0x02u);

  /* 5. A device that never answers is retried at a backing-off rate instead of
   * on every pass - each attempt costs PS2_TRIES full timeouts. */
  mock_reset();
  ps2_lines_clear();
  m_drop_kbd_ack = 1000;
  nd_input_init();
  CHECK(g_ps2_kbd_enable == 2u);
  {
    UINT32 f4;

    nd_input_poll();
    CHECK(g_ps2_kbd_enable == 2u);
    CHECK(g_kbd_arm_wait == ND_KBD_ARM_RETRY_POLLS);
    f4 = m_f4;
    nd_input_poll();
    nd_input_poll();
    CHECK(m_f4 == f4);           /* not one attempt per pass */

    /* 6. While the device waits for a 0xED parameter no 0xF4 may go out: it
     * would be latched as the lamp mask. */
    g_kbd_param_pending = 1u;
    g_kbd_arm_wait = 0u;
    nd_input_poll();
    CHECK(m_f4 == f4);
    g_kbd_param_pending = 0u;
  }
  /* And the guard is not a one-way door: with the debt gone the retry resumes
   * and lands as soon as the device answers. */
  m_drop_kbd_ack = 0;
  g_kbd_arm_wait = 0u;
  g_num = 1;
  g_caps = 0;
  nd_input_poll();
  CHECK(g_ps2_kbd_enable == 1u);
  nd_input_poll();
  CHECK(g_led_mask == 0x02u);
  g_caps = 0;
  g_num = 1;
}

static void test_input_arbitration(void) {
  nd_event_t event;
  UINT32 moves;
  UINT32 keys;
  UINT32 base_moves;
  UINT32 base_keys;

  memset(&display, 0, sizeof(display));
  g_head = 0;
  g_tail = 0;
  g_mx = 100;
  g_my = 100;
  g_buttons = 0;
  nd_input_arbitration_stats(&base_moves, &base_keys);

  /* One source: every sample is still delivered as before. */
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 5, -2, 0, 0);
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 3, 1, 0, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.dx == 5 && event.x == 105 && event.y == 98);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.dx == 3 && event.x == 108 && event.y == 99);
  CHECK(!nd_input_pop(&event));
  nd_input_arbitration_stats(&moves, &keys);
  CHECK(moves == base_moves && keys == base_keys);

  /* Two sources in one frame: newest timestamp wins, one move is emitted. */
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 10, 0, 0, 0);
  nd_input_feed_mouse_src(ND_INPUT_SRC_USB, 7, 0, 0, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.dx == 7 && event.x == 115);
  CHECK(!nd_input_pop(&event));
  nd_input_arbitration_stats(&moves, &keys);
  CHECK(moves == base_moves + 1u);

  /* Absolute pointers are never arbitrated away: the absolute source
   * already placed the cursor, so its own queued moves are skipped instead
   * of being committed twice. A different relative source in the same frame
   * still contributes its own motion - c9a3d0e made that deliberate after a
   * real laptop where a touchpad report silenced the USB mouse for a frame. */
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, -9, 0, 0, 0);
  nd_input_feed_mouse_src(ND_INPUT_SRC_VMWARE, 20, 0, 0, 1);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.dx == 20 && event.x == 135);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.dx == -9 && event.x == 126);
  CHECK(!nd_input_pop(&event));
  nd_input_arbitration_stats(&moves, &keys);
  /* Nothing was suppressed here: the absolute source is skipped because it
   * already placed the cursor, and the relative source is a different
   * device, so the counter stays where the two-source frame left it. */
  CHECK(moves == base_moves + 1u);

  /* Two keyboards reporting the same key in one frame: one keystroke. */
  nd_arb_frame_begin();
  nd_input_feed_key(ND_INPUT_SRC_PS2_KBD, 'a', 0);
  nd_input_feed_key(ND_INPUT_SRC_USB, 'a', 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
  CHECK(!nd_input_pop(&event));
  nd_input_arbitration_stats(&moves, &keys);
  CHECK(keys == base_keys + 1u);

  /* A press that arrives together with motion has to be stamped with the
   * position that motion produced. The edge used to be committed before the
   * sample, so the click carried the coordinates of one packet ago - on a
   * 127 px packet that is a click on the next window. */
  g_mx = 200;
  g_my = 150;
  g_buttons = 0;
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 6, 4, 1, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.x == 206 && event.y == 154);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_DOWN &&
        event.x == 206 && event.y == 154);
  CHECK(!nd_input_pop(&event));
  /* The same for a release, and with a movement sample already queued for
   * this frame: the queued one is folded into the edge's position instead of
   * being applied a second time afterwards. */
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, -1, 1, 1, 0);
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, -2, 1, 0, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.x == 205 && event.y == 155);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.x == 203 && event.y == 156);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_UP &&
        event.x == 203 && event.y == 156);
  CHECK(!nd_input_pop(&event));
  CHECK(g_buttons == 0u);
}

static void test_serial(void) {
  port_head = 2;
  port_tail = 0;
  port_data[0] = 'R';
  port_data[1] = 'X';
  serial_ier = 5u;
  serial_irq(NULL);
  CHECK(serial_getc() == 'R' && serial_getc() == 'X' && serial_getc() == -1);
  tx_count = 0;
  g_irq_enabled = 1;
  g_tx_head = 2;
  g_tx_tail = 0;
  g_tx[0] = 'T';
  g_tx[1] = 'X';
  serial_ier = 7u;
  serial_irq(NULL);
  CHECK(tx_count == 2u && tx_data[0] == 'T' && tx_data[1] == 'X');
  CHECK(serial_ier == 5u);
  test_if = 0x200u;
  serial_putc('!');
  CHECK(tx_count == 3u && tx_data[2] == '!' && test_if == 0x200u);
  g_tx[g_tx_head] = 'A';
  g_tx_head = (g_tx_head + 1u) % SERIAL_QUEUE;
  test_if = 0;
  serial_putc('B');
  CHECK(tx_count == 5u && tx_data[3] == 'A' && tx_data[4] == 'B');
}

static void test_e1000(void) {
  static UINT32 regs[0x6000u / 4u];
  static e1000_desc_t rx[RX_COUNT];
  static UINT8 frame[BUF_SIZE];
  UINT8 out[BUF_SIZE];
  UINT32 length = 0;
  netdev_t dev;
  e1000_t *card = &g_card;

  memset(card, 0, sizeof(*card));
  memset(&dev, 0, sizeof(dev));
  dev.priv = card;
  card->base = (UINT8 *)regs;
  card->rx = rx;
  card->rx_buf[0] = frame;
  memcpy(frame, "irq-frame", 9);
  rx[0].status = 3;
  rx[0].len = 9;
  regs[E1000_ICR / 4u] = 1u << 7;
  e1000_irq(card);
  CHECK(card->irq_rx == 1u && card->irq_count == 1u && rx[0].status == 0u);
  CHECK(e1000_poll(&dev, out, sizeof(out), &length) == 1);
  CHECK(length == 9u && memcmp(out, "irq-frame", 9) == 0);
  CHECK(e1000_poll(&dev, out, sizeof(out), &length) == 0);
  rx[1].status = 3u;
  rx[2].len = BUF_SIZE + 1u;
  e1000_irq(card);
  CHECK(card->rx_dropped == 1u && rx[2].status == 0u);
  card->queue_head = RX_QUEUE - 1u;
  card->queue_tail = 0;
  rx[2].status = 3u;
  rx[2].len = 9u;
  e1000_irq(card);
  CHECK(card->rx_dropped == 2u && rx[2].status == 0u);
}

static void test_probe_failures(void) {
  UINT32 calls = 0;

  allocated = released = 0;
  fail_after = TX_COUNT + RX_COUNT + 2u;
  g_ready = 0;
  CHECK(net_e1000_probe() == -1);
  CHECK(allocated == 0u);
  g_ready = 1;
  fail_after = 3u;
  CHECK(net_e1000_probe() == -1);
  CHECK(allocated == 3u && released == 3u && g_card.base == NULL);
  allocated = released = 0;
  fail_after = TX_COUNT + RX_COUNT + 2u;
  CHECK(irq_register(20u, 0u, counted, &calls, "conflict") >= 0);
  CHECK(net_e1000_probe() == -1);
  CHECK(allocated == TX_COUNT + RX_COUNT + 2u && released == allocated);
  CHECK(irq_unregister(20u, counted, &calls) == 0);
}

static void test_input_config(void) {
  nd_event_t event;
  INT32 ox = 0;
  INT32 oy = 0;

  /* Pure transform: defaults are identity, speed scales, acceleration boosts
   * large moves, fractional pixels carry across samples. */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_get()->speed == 100u && nd_inputcfg_get()->accel == 0u &&
        nd_inputcfg_get()->repeat_delay_ms == 500u &&
        nd_inputcfg_get()->swap_buttons == 0u);
  nd_inputcfg_move(5, -3, &ox, &oy);
  CHECK(ox == 5 && oy == -3);
  CHECK(nd_inputcfg_set_speed(200u) == ND_INPUTCFG_OK);
  nd_inputcfg_move(5, -3, &ox, &oy);
  CHECK(ox == 10 && oy == -6);
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_speed(50u) == ND_INPUTCFG_OK);
  nd_inputcfg_move(1, 0, &ox, &oy);
  CHECK(ox == 0);
  nd_inputcfg_move(1, 0, &ox, &oy);
  CHECK(ox == 1);
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_accel(100u) == ND_INPUTCFG_OK);
  nd_inputcfg_move(16, 16, &ox, &oy);
  CHECK(ox == 32 && oy == 32);
  CHECK(nd_inputcfg_set_speed(5u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_set_repeat_delay(99u) == ND_INPUTCFG_EINVAL);
  CHECK(nd_inputcfg_set(ND_INPUTCFG_ID_SWAP_BUTTONS, 2u) == ND_INPUTCFG_EINVAL);

  /* Pipeline: pointer speed is applied to relative samples. */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_speed(200u) == ND_INPUTCFG_OK);
  g_head = 0;
  g_tail = 0;
  g_mx = 100;
  g_my = 100;
  g_buttons = 0;
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 5, -3, 0, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.dx == 10 && event.dy == -6 && event.x == 110 && event.y == 94);
  CHECK(!nd_input_pop(&event));

  /* Pipeline: acceleration doubles a 32 px diagonal move at 100%. */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_accel(100u) == ND_INPUTCFG_OK);
  g_head = 0;
  g_tail = 0;
  g_mx = 100;
  g_my = 100;
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 16, 16, 0, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_MOVE &&
        event.dx == 32 && event.dy == 32 && event.x == 132 && event.y == 132);
  CHECK(!nd_input_pop(&event));

  /* Pipeline: swapping buttons reports the physical left button as the
   * logical right button on press and release, and survives the round trip. */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_swap_buttons(1) == ND_INPUTCFG_OK);
  CHECK(nd_inputcfg_map_buttons(0x01u) == 0x02u);
  CHECK(nd_inputcfg_map_buttons(0x02u) == 0x01u);
  CHECK(nd_inputcfg_map_buttons(0x05u) == 0x06u);
  g_head = 0;
  g_tail = 0;
  g_buttons = 0;
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 0, 0, 0x01u, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_DOWN &&
        event.button == 0x02u && g_buttons == 0x02u);
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 0, 0, 0x00u, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_UP &&
        event.button == 0x02u && g_buttons == 0u);
  nd_inputcfg_reset();
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 0, 0, 0x02u, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_DOWN &&
        event.button == 0x02u);
  nd_arb_frame_begin();
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 0, 0, 0x00u, 0);
  nd_arb_frame_end();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_MOUSE_UP);

  /* Software key repeat honours the configured delay, repeats every 40 ms,
   * and stops on release. */
  nd_inputcfg_reset();
  CHECK(nd_inputcfg_set_repeat_delay(200u) == ND_INPUTCFG_OK);
  g_head = 0;
  g_tail = 0;
  g_rep_active = 0;
  test_ticks = 1000u;
  nd_input_feed_key(ND_INPUT_SRC_PS2_KBD, 'A', ND_MOD_SHIFT);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY &&
        event.key == 'A' && event.mods == ND_MOD_SHIFT);
  test_ticks = 1019u;
  nd_input_repeat_tick();
  CHECK(!nd_input_pop(&event));
  test_ticks = 1020u;
  nd_input_repeat_tick();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY &&
        event.key == 'A' && event.mods == ND_MOD_SHIFT);
  test_ticks = 1024u;
  nd_input_repeat_tick();
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'A');
  CHECK(!nd_input_pop(&event));
  nd_input_feed_key_up(ND_INPUT_SRC_PS2_KBD, 'a');
  test_ticks = 2000u;
  nd_input_repeat_tick();
  CHECK(!nd_input_pop(&event));

  /* PS/2 typematic duplicates are ignored so the software delay wins; the
   * break byte stops repeat and a fresh make works again. */
  nd_inputcfg_reset();
  g_head = 0;
  g_tail = 0;
  g_rep_active = 0;
  g_ps2_make_held = 0;
  test_ticks = 3000u;
  kbd_byte(0x1Eu);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
  kbd_byte(0x1Eu);
  CHECK(!nd_input_pop(&event));
  kbd_byte(0x9Eu);
  test_ticks = 3100u;
  nd_input_repeat_tick();
  CHECK(!nd_input_pop(&event));
  kbd_byte(0x1Eu);
  CHECK(nd_input_pop(&event) && event.type == ND_EV_KEY && event.key == 'a');
}

int main(void) {
  test_irq();
  test_accounting();
  test_ps2();
  test_ps2_bringup();
  test_ps2_leds();
  test_ps2_led_parameter();
  test_ps2_kbd_answers();
  test_input_arbitration();
  test_input_config();
  test_serial();
  test_e1000();
  test_probe_failures();
  printf("IRQ/PS2/COM1/E1000: %u checks PASS\n", checks);
  return 0;
}
