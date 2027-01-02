/**
 * Novus OS - PS/2 keyboard and mouse IRQ input.
 *
 * IRQ1/12 capture raw bytes; the existing tick consumer decodes the queue.
 * nd_input_init() programs the 8042 and the aux device once (controller
 * self test, port tests, mouse reset, sample rate, resolution, scaling,
 * data reporting) and prints every acknowledgement on the serial console:
 * on cloned 8042s a missing 0xFA is only visible there.
 *
 * Absolute mouse position is kept here rather than in the widget layer:
 * the WM in M6 will need the same value, and clamping it to the screen is
 * a property of the pointer, not of a widget.
 */

#include "kernel.h"
#include "cpu.h"
#include "bsod.h"
#include "nd.h"
#include "nd_input.h"
#include "nd_inputcfg.h"
#include "irq.h"
#include "sched.h"
#include "serial.h"
#include "novus/usb.h"
#include "i2c_hid.h"

#define PS2_DATA   0x60
#define PS2_STATUS 0x64
#define PS2_CMD    0x64

#define PS2_ST_OUT_FULL 0x01
#define PS2_ST_IN_FULL  0x02
#define PS2_ST_AUX      0x20
/* Parity and timeout errors: the byte in the output buffer is corrupt and
 * must never reach the keyboard or mouse decoder. */
#define PS2_ST_ERR      0xC0

/* Controller commands. */
#define PS2_CMD_READ_CFG   0x20
#define PS2_CMD_WRITE_CFG  0x60
#define PS2_CMD_DISABLE_K  0xAD
#define PS2_CMD_ENABLE_K   0xAE
#define PS2_CMD_DISABLE_M  0xA7
#define PS2_CMD_ENABLE_M   0xA8
#define PS2_CMD_NEXT_MOUSE 0xD4
#define PS2_CMD_SELF_TEST  0xAA
#define PS2_CMD_TEST_AUX   0xA9
#define PS2_SELF_TEST_PASS 0x55
#define PS2_AUX_TEST_PASS  0x00

/* Device (aux port) commands. */
#define PS2_DEV_RESET     0xFF
#define PS2_DEV_SET_RATE  0xF3
#define PS2_DEV_GET_ID    0xF2
#define PS2_DEV_SET_RES   0xE8
/* PS/2 Set Scaling: 0xE6 = 1:1, 0xE7 = 2:1. Sending 0xE7 here doubled
 * every delta on devices that obey the command, which is the jump this
 * comment was trying to prevent. */
#define PS2_DEV_SCALE_1_1 0xE6
#define PS2_DEV_ENABLE    0xF4
/* Lock lamps: 0xED takes one parameter byte, low three bits, and the keyboard
 * answers both bytes with 0xFA. */
#define PS2_DEV_SET_LEDS  0xED
#define PS2_LED_SCROLL    0x01u
#define PS2_LED_NUM       0x02u
#define PS2_LED_CAPS      0x04u
/* "no mask commanded yet": a real mask never has bit 7, so the first compare
 * below always differs and the boot state is sent once. */
#define PS2_LED_UNKNOWN   0xFFu
#define ND_LED_TRIES_MAX  3u
/* Polls between two tries at a 0xED parameter the device is already waiting
 * for. The retry never stops - see kbd_led_flush() - so it has to be cheap:
 * about a second apart at the desktop's 10 ms pass. */
#define ND_LED_PARAM_RETRY_POLLS 100u
/* Polls before the first retry of a 0xF4 that bring-up never got an answer to,
 * doubling up to ND_KBD_ARM_RETRY_MAX while it keeps failing. 0xF4 is
 * idempotent, so retrying costs one keyboard conversation; not retrying costs
 * the whole session's lock lamps (see kbd_led_flush). The first retry is a
 * slow ten seconds - a device that answers nothing at bring-up is usually not
 * there at all - and the cap is ten minutes, so a board with an 8042 and no
 * PS/2 keyboard pays a handful of timeouts an hour. */
#define ND_KBD_ARM_RETRY_POLLS 1000u
#define ND_KBD_ARM_RETRY_MAX   60000u

/* What the AUX port turned out to be. The packet width is the part that
 * matters downstream: an IntelliMouse-class device sends a fourth byte with
 * the wheel in its low nibble, everything else sends three. */
#define PS2_PAD_UNKNOWN   0u
#define PS2_PAD_PLAIN     1u
#define PS2_PAD_IMPS      2u   /* IntelliMouse: 4 bytes, wheel */
#define PS2_PAD_SYNAPTICS 3u
#define PS2_PAD_ELANTECH  4u
#define PS2_PAD_ALPS      5u

#define PS2_ACK    0xFA
#define PS2_RESEND 0xFE

/* Reply budgets, counted in status-port polls. Command ACKs take a few
 * microseconds; a 0xFF reset may hold the bus for up to 500 ms on 1990s
 * hardware, so the BAT byte gets a much larger budget. */
#define PS2_TMO_CMD 40000u
#define PS2_TMO_BAT 500000u
#define PS2_TRIES   3u

#define ND_EVENT_QUEUE 64
#define ND_SCAN_LIMIT  64
#define ND_RAW_QUEUE 256u

/* A 3-byte packet leaves the mouse back to back (< 1 ms at 100 Hz). The
 * remaining bytes of a packet split across a poll boundary are therefore
 * already waiting in the ring by the next pass; a partial packet that
 * survives two passes lost bytes somewhere on the way. */
#define PS2_PKT_STALLS 1u

static struct {
  UINT8 data;
  UINT8 aux;
  UINT8 gap; /* a byte was lost right before this one */
} g_raw[ND_RAW_QUEUE];
static UINT32 g_raw_head;
static UINT32 g_raw_tail;
static UINT32 g_raw_dropped;
static UINT8 g_raw_gap;
static UINT8 g_irq_logged;

/* The IRQ handler only transfers controller bytes plus the AUX-source bit
 * into this ring; key mapping and packet assembly happen later in poll
 * context. One ring slot stays unused to distinguish full from empty.
 * A dropped byte (ring full, parity error, controller timeout) leaves a
 * `gap` mark on the next stored slot so the decoder can resynchronise the
 * mouse packet state instead of decoding a shifted byte stream. */
/* One controller byte into the raw ring. It is a function of its own because
 * the keyboard probe below can have to take a mouse byte out of the shared
 * output buffer while it waits for an answer: that byte belongs to the pointer
 * and goes here instead of being thrown away. */
static void ps2_ring_store(UINT8 data, UINT8 aux) {
  UINT32 next = (g_raw_head + 1u) % ND_RAW_QUEUE;

  if (next == g_raw_tail) {
    g_raw_dropped++;
    g_raw_gap = 1u;
    return;
  }
  g_raw[g_raw_head].data = data;
  g_raw[g_raw_head].aux = aux;
  g_raw[g_raw_head].gap = g_raw_gap;
  g_raw_gap = 0u;
  g_raw_head = next;
}

/* Which entry point drained the controller: the real IRQ handler or the
 * poll-time fallback that exists for machines whose aux line never reaches
 * the IOAPIC. The two used to share one code path with no marker, so "a
 * keyboard byte arrived" and "IRQ1 is actually being delivered" were
 * indistinguishable on the wire - and on a wedged session that difference is
 * the whole question. Bytes are counted where they are taken, not where they
 * are decoded, so a full ring cannot hide a live interrupt. */
static UINT32 g_stat_hw_kbd;
static UINT32 g_stat_hw_aux;
static UINT32 g_stat_poll_kbd;
static UINT32 g_stat_poll_aux;

static void ps2_drain(int from_poll) {
  UINT32 guard = ND_SCAN_LIMIT;

  while (guard-- != 0u) {
    UINT8 status = io_in8(PS2_STATUS);
    UINT8 data;
    UINT8 aux;

    if ((status & PS2_ST_OUT_FULL) == 0u) {
      break;
    }
    data = io_in8(PS2_DATA);
    if ((status & PS2_ST_ERR) != 0u) {
      g_raw_dropped++;
      g_raw_gap = 1u;
      continue;
    }
    aux = (UINT8)(status & PS2_ST_AUX);
    ps2_ring_store(data, aux);
    if (from_poll != 0) {
      if (aux != 0u) {
        g_stat_poll_aux++;
      } else {
        g_stat_poll_kbd++;
      }
    } else {
      if (aux != 0u) {
        g_stat_hw_aux++;
      } else {
        g_stat_hw_kbd++;
      }
    }
  }
}

static void ps2_irq(void *ctx) {
  (void)ctx;
  ps2_drain(0);
}

static nd_event_t g_queue[ND_EVENT_QUEUE];
static UINT32     g_head;
static UINT32     g_tail;

static INT32 g_mx;
static INT32 g_my;
static UINT8 g_buttons;
static int g_absolute_mouse;

/* Software key repeat. PS/2 typematic make bytes and USB HID key presses both
 * end up in nd_input_feed_key(); releases call nd_input_feed_key_up(); the
 * repeat tick at the end of nd_input_poll() re-emits the held key once the
 * configured delay has elapsed, then every 40 ms. This gives every keyboard
 * (including USB boot keyboards, which never repeated before) one cadence
 * controlled by the input settings. */
static int    g_rep_active;
static UINT32 g_rep_key;
static UINT32 g_rep_src;
static UINT32 g_rep_mods;
static UINT32 g_rep_next_tick;
/* Last PS/2 make that produced a repeatable key, used to drop hardware
 * typematic duplicates and to stop repeat on the matching break byte. */
static int    g_ps2_make_held;
static UINT8  g_ps2_make_code;
static UINT8  g_ps2_make_ext;

/* ---- same-frame arbitration -------------------------------------------
 * Several devices can feed the one cursor in a single nd_input_poll(): the
 * raw PS/2 ring, the VMware absolute pointer, each USB HID device and the
 * I2C-HID touchpad. Their bytes arrive in different IRQ streams, so "the
 * mouse moved twice" is often one physical motion reported twice.
 *
 * Relative samples are parked here until the frame ends. The source whose
 * last sample carries the newest timestamp is committed; the other sources'
 * samples are dropped and counted. Absolute pointers are exempt: they carry
 * a position, are applied immediately (the next source in the frame can read
 * the updated cursor), and suppress relative samples instead of being
 * suppressed by them. Nothing is carried into the next frame, so a desktop
 * with two genuine mice still gets both of their movements on later frames.
 */
#define ND_MOVE_SAMPLES 8u
#define ND_KEY_SAMPLES  16u

typedef struct {
  INT32 dx, dy;
} nd_move_sample_t;

typedef struct {
  nd_move_sample_t move[ND_MOVE_SAMPLES];
  UINT32 count;
  UINT32 stamp; /* last event timestamp, monotonic for the boot */
} nd_src_moves_t;

static nd_src_moves_t g_src_moves[ND_INPUT_SRC_COUNT];
static UINT32 g_arb_stamp;
static int g_absolute_frame;
static UINT32 g_absolute_src = 0xFFFFFFFFu;
static struct {
  UINT32 key;
  UINT8  src;
} g_frame_keys[ND_KEY_SAMPLES];
static UINT32 g_frame_key_count;
static UINT32 g_frame_dropped_moves;
static UINT32 g_frame_dropped_keys;
static UINT32 g_arb_moves; /* cumulative suppressed MOUSE_MOVE events */
static UINT32 g_arb_keys;  /* cumulative suppressed KEY events */

/* ---- permanent low-noise diagnostics -----------------------------------
 * The input path has four stages that can each silently swallow a byte:
 * the IRQ ring -> the decoders -> the arbitration frame -> the event queue.
 * One summary line per stage, emitted only while something is moving, makes
 * a regression point at the stage instead of requiring a rebuild. The first
 * ND_DIAG_BURST occurrences are always logged (a cold boot produces few),
 * then every ND_DIAG_PERIODth so an idle desktop stays quiet.
 */
#define ND_DIAG_BURST  4u
#define ND_DIAG_PERIOD 300u

static UINT32 g_diag_polls;
static UINT32 g_stat_aux;
static UINT32 g_stat_kbd;
/* What the bring-up found, kept so the one diagnostic the splash shows last
 * can say it without a serial port: 0 = unknown, 1 = pass/yes, 2 = fail,
 * 3 = no reply. */
static UINT8  g_ps2_ctl;      /* an 8042 answered at 0x64 */
static UINT8  g_ps2_aux;      /* 0xA9 aux port test */
static UINT8  g_ps2_reset;    /* 0xFF mouse reset acknowledged */
static UINT8  g_ps2_devid;    /* device id read after the reset, 0xFF unknown */
static UINT8  g_ps2_cfg;      /* controller config byte actually written */
static UINT8  g_ps2_irq;      /* IRQ1/IRQ12 handlers registered */
static UINT8  g_ps2_enable;   /* 0xF4 enable-reporting was acknowledged */
/* What the AUX port turned out to be (PS2_PAD_*) and how long its packets
 * are. The width changes the decode: an IntelliMouse-class device always
 * sends four bytes, the fourth carrying the wheel. */
static UINT8  g_ps2_pad;
static UINT8  g_mouse_pkt_len = 3u; /* the standard three-byte packet until
                                       * the AUX device reports otherwise: a byte
                                       * can arrive before nd_input_init() runs,
                                       * and a width of zero decoded every byte
                                       * as a complete one-byte packet */
/* B-45: 0 = not tried yet, 1 = the device acknowledged 0xF4, 2 = it never did
 * (dropped command, silence, or an unexpected reply). Distinct from
 * `g_ps2_irq` and from `g_stat_kbd`: "the interface is enabled and no byte
 * ever arrived" is the shape a scanning-disabled keyboard has, and it needs
 * its own bit. */
static UINT8  g_ps2_kbd_enable;
/* Keyboard watchdog. A keyboard that acknowledged 0xF4 can still fall silent
 * later (firmware re-runs its own POST, a hot-plug event closes the port, a
 * dropped re-arm at resume), and the only symptom is that no byte ever
 * arrives again. After this many poll passes without a byte the keyboard is
 * probed with the 0xEE echo; silence triggers a re-arm, at most
 * ND_KBD_REPAIR_MAX times per boot so a machine with no keyboard at all does
 * not spend the session retrying. */
#define ND_KBD_SILENT_POLLS 600u
/* Long enough that only a real pause qualifies: a user reading the screen
 * rather than typing does not produce a line per keystroke. */
#define ND_KBD_WAKE_POLLS   200u
#define ND_KBD_REPAIR_MAX   3u
/* A re-arm only re-opens the controller's keyboard port and sets the device's
 * scanning bit, and it is the only repair the watchdog used to have. Two
 * states survive it: a keyboard whose own state machine is wedged (it ignores
 * both 0xEE and 0xF4) and a controller left with the keyboard interrupt bit
 * cleared by a firmware POST. Both used to end the session with a dead
 * keyboard and a "leaving it alone" line, which is the report this ladder
 * answers: one device reset, then one controller re-init, then give up. */
#define ND_KBD_RESET_MAX    1u
#define ND_KBD_REINIT_MAX   1u
/* The ladder is budgeted per boot, but a budget is not a schedule. With the
 * 10 ms timer tick the 600-poll window above is six seconds, so the whole
 * ladder used to burn through inside the first minute - a firmware POST that
 * still owned the controller then cost a keyboard for the rest of the
 * session, and after the "gave up" line not even the 0xEE probe ran again.
 * Rungs are now spaced by wall time, the first one waits out the boot, and an
 * exhausted ladder keeps one slow re-arm going so a wedge that clears later
 * (a re-run POST, a hot-plug event, an EC re-opening the port) recovers
 * without a reboot. */
#define ND_KBD_GRACE_TICKS   1500u  /* 15 s after input init before rung #1 */
#define ND_KBD_RUNG_GAP_TICKS 1500u /* 15 s of silence between two rungs */
#define ND_KBD_SLOW_TICKS   18000u  /* 3 min between slow re-arms */
/* Bit 0 of the 8042 configuration byte: keyboard interrupt enable. */
#define PS2_CFG_KBD_IRQ     0x01
/* Bit 2: the system flag, set on every booted machine. */
#define PS2_CFG_SYS_FLAG    0x04
/* Bit 3: "ignore keyboard clock". 0 on every controller this driver meets, and
 * the one bit that tells a make code apart from a configuration byte. */
#define PS2_CFG_IGNORE_KBD_CLK 0x08
/* Bits 4/5: disable the keyboard/aux clock line. Setting either leaves the
 * device silent without a single error, which is what a config byte written
 * back unexamined can do. */
#define PS2_CFG_KBD_CLK_OFF 0x10
#define PS2_CFG_AUX_CLK_OFF 0x20
/* Bit 6: translate set 2 scancodes to set 1. The decoder in this file reads set
 * 1, so a cleared translation bit garbles every key. */
#define PS2_CFG_TRANSLATE   0x40
/* What this driver is willing to write: ports open, translation on, no bit 7. */
#define PS2_CFG_SAFE_MASK   0xC7u
/* What the 0xEE probe said. */
#define ND_KBD_DEAD         1   /* answered nothing: re-arm or escalate */
#define ND_KBD_ALIVE        2   /* echoed 0xEE, or spoke at all */
#define ND_KBD_CANNOT_ASK   3   /* 0xEE never left: the controller is stuck */
static UINT32 g_kbd_silent;   /* poll passes since the last keyboard byte */
static UINT32 g_kbd_repairs;  /* re-arms performed after bring-up */
static UINT32 g_kbd_resets;   /* device resets (0xFF) since bring-up */
static UINT32 g_kbd_reinits;  /* controller config rewrites since bring-up */
static UINT32 g_kbd_slow_retries; /* slow re-arms after the ladder ran out */
static UINT8  g_kbd_gaveup;   /* the deep ladder is spent; slow re-arms remain */
static UINT8  g_kbd_ladder_used; /* a rung ran since the last proof of life */
static UINT64 g_kbd_next_retry; /* sched tick before which no rung may run */
/* Keystrokes rescued out of the output buffer by ps2_flush_keep(): a repair
 * rung can run while the user is typing, and the old flush threw those make
 * codes away with the stale replies. */
static UINT32 g_kbd_flush_kept;
/* Controller input buffer: total timeouts plus the current run of them. A
 * run is the only shape that matters - one full buffer between a command and
 * its ACK is normal, a buffer that never empties is a wedged controller and
 * used to be completely silent. */
static UINT32 g_in_busy;
static UINT32 g_in_busy_total;
/* nd_input_init() runs once for the boot menu and once for the desktop, and
 * resets every counter above. Counting the runs is what tells a session where
 * kbd= really was zero from one where the counters were merely reset under a
 * second bring-up. */
static UINT32 g_init_runs;
static UINT32 g_diag_frames;  /* arbitration frames that carried movement */
static UINT32 g_diag_pkt_ok;  /* complete PS/2 mouse packets decoded */
static UINT32 g_diag_pkt_bad; /* resyncs: bytes that could not form a packet */
static UINT32 g_diag_pop;     /* events handed to the consumer */
static UINT32 g_diag_pop_types[8];

static int nd_diag_show(UINT32 n) {
  return n <= ND_DIAG_BURST || (n % ND_DIAG_PERIOD) == 0u;
}

static void ps2_dec(UINT32 v);

static const char *nd_diag_src_name(UINT32 src) {
  switch (src) {
  case ND_INPUT_SRC_OTHER:     return "other";
  case ND_INPUT_SRC_PS2_MOUSE: return "ps2-mouse";
  case ND_INPUT_SRC_PS2_KBD:   return "ps2-kbd";
  case ND_INPUT_SRC_VMWARE:    return "vmware";
  case ND_INPUT_SRC_TOUCHPAD:  return "touchpad";
  default:
    return (src >= ND_INPUT_SRC_USB && src < ND_INPUT_SRC_USB + 16u)
               ? "usb"
               : "other";
  }
}

typedef struct {
  UINT32 a, b, c, d;
} vm_mouse_regs_t;

static vm_mouse_regs_t vm_mouse_call(UINT32 command, UINT32 value) {
  vm_mouse_regs_t r = {0x564D5868u, value, command, 0x5658u};
  UINT32 si = 0, di = 0;
  __asm__ volatile("inl %%dx, %%eax"
      : "+a"(r.a), "+b"(r.b), "+c"(r.c), "+d"(r.d), "+S"(si), "+D"(di)
      : : "memory");
  return r;
}

static void vm_mouse_init(int ps2_present) {
  UINT32 c;
  vm_mouse_regs_t r;
  g_absolute_mouse = 0;
  /* Two pointer sources fight each other: the backdoor pointer reports an
   * absolute position while the PS/2 mouse reports a relative one, and the
   * cursor ends up wherever the older report put it - in a virtual machine
   * that is the top-left corner, and the click lands nowhere. The PS/2
   * mouse is the primary device; the backdoor pointer is the fallback for
   * a guest that has none. */
  if (ps2_present) {
    kputs("[ND] PS/2 mouse present: backdoor pointer left off\n");
    return;
  }
  cpuid(1, 0, 0, 0, &c, 0);
  if ((c & (1u << 31)) == 0) return;
  r = vm_mouse_call(10, ~0x564D5868u);
  if (r.b != 0x564D5868u || r.a == 0xFFFFFFFFu) return;
  (void)vm_mouse_call(41, 0x45414552u);
  r = vm_mouse_call(40, 0);
  if ((r.a >> 16) != 0 || (r.a & 0xFFFFu) != 1) return;
  r = vm_mouse_call(39, 1);
  if (r.a != 0x3442554Au) {
    (void)vm_mouse_call(41, 0xF5);
    kputs("[ND] WARN unsupported absolute pointer version; using PS/2\n");
    return;
  }
  (void)vm_mouse_call(41, 0x53424152u);
  g_absolute_mouse = 1;
  kputs("[ND] absolute pointer ready (VMware mouse protocol)\n");
}

static UINT8 g_mouse_packet[4];
static UINT8 g_mouse_bytes;
/* Poll passes during which the open packet made no progress; a packet that
 * survives PS2_PKT_STALLS + 1 passes lost bytes. */
static UINT8 g_mouse_stall;
static UINT32 g_mouse_resync;
static UINT8 g_extended;
/* Pause/Break is the one key that is not a scan code: the keyboard sends the
 * six bytes E1 1D 45 E1 9D C5 for a single press (the same sequence in set 1
 * and set 2 - the 8042's translation does not touch it). Skipping only the
 * leading 0xE1 left the five behind it to be decoded as if the user had typed
 * them: 0x1D latched Ctrl, 0x45 toggled NumLock - so pressing Pause flipped
 * the numeric pad between digits and navigation and lit or killed its lamp
 * while nothing had been pressed on the pad - and the trailing 9D/C5 released
 * both again. Each byte is matched as it arrives; a mismatch drops the state
 * and that byte is decoded normally, so a lost byte cannot eat a keystroke. */
static const UINT8 g_pause_seq[5] = {0x1D, 0x45, 0xE1, 0x9D, 0xC5};
static UINT8 g_pause_at; /* 0 = idle, else how many of the five arrived */

static int g_shift;
static int g_caps;
/* NumLock. The 8042 cannot be asked for this bit - the lock lives in the
 * keyboard, not the controller - so the driver owns it and starts from the
 * state firmware leaves on almost every PC: lighting the pad as digits. 0x45
 * flips it from then on. Without it the numeric pad had no meaning at all:
 * set 1 sends 0x47..0x53 for the pad without the 0xE0 prefix the arrow
 * cluster uses, and g_keymap has no entry there, so every key on a desk
 * keyboard's pad was silently dropped. */
static int g_num;
/* What the keyboard's lamps say, and whether a lock changed since the last
 * successful 0xED. The lamps are the only externally visible trace of the two
 * locks: nothing in the 8042 can be read back, so a mask that is never written
 * leaves the keyboard showing whatever firmware chose while the decoder
 * uppercases (or types digits) from a different state - on a machine whose
 * firmware boots with NumLock off, the pad types digits under a dark lamp and
 * the first CapsLock press lights a lamp that does not match the next letter. */
static UINT8  g_led_mask = PS2_LED_UNKNOWN;
static UINT8  g_led_pending;
static UINT32 g_led_sets;   /* 0xED pairs the keyboard acknowledged */
static UINT32 g_led_fails;  /* pairs that never landed */
static UINT8  g_led_gaveup; /* the keyboard does not take 0xED; stop asking */
/* The keyboard took 0xED and is waiting for the mask byte. 0xED is a command
 * with a parameter, and until that parameter arrives the device eats the next
 * byte it receives - whatever it is - as the mask. Sending 0xED again from the
 * retry loop is the trap: the device takes the command byte as the mask, lights
 * 0xED and stops waiting, so the real mask never lands (lamps show garbage) and
 * the driver still sees its ACK. If the parameter cannot be written at all the
 * device keeps waiting, and from then on every scan code is swallowed as a
 * parameter byte: the keyboard is alive, answers commands, and never reports a
 * key again. That is a keyboard that "stops working until reboot" while the
 * mouse - a different device behind a different port - keeps working. */
static UINT8  g_kbd_param_pending;
/* Polls to wait before another try at that parameter. A failure here is worth
 * retrying forever, but not on every pass: a controller whose input buffer is
 * full charges ps2_wait_in()'s whole spin budget for each attempt. */
static UINT32 g_led_param_wait;
static UINT8  g_led_param_logged;
/* A 0xF4 the device never answered. Bring-up records that as
 * g_ps2_kbd_enable == 2 and nothing else in the boot asks again, so this is the
 * poll-side retry (kbd_led_flush) - and, with it, the only path that can turn
 * the lock lamps back on after a lost ACK. */
static UINT32 g_kbd_arm_wait;
static UINT32 g_kbd_arm_interval;
static UINT8  g_kbd_arm_logged;
static int g_ctrl;
static int g_alt;

/* Unicode codepoint entry: Ctrl+Shift+U, then 1..6 hex digits, then Enter or
 * Space. This is the escape hatch that reaches codepoints no keyboard layout
 * can type (arrow symbols, Cyrillic, CJK outside the IME dictionary, ...). */
static int    g_uni_mode;
static UINT32 g_uni_cp;
static UINT8  g_uni_digits;

/* ---- queue ------------------------------------------------------------ */

/* Remove the oldest queued mouse move, if there is one. A move is the only
 * event the system can afford to lose: a dropped button edge leaves a
 * capture behind and swallows the next click. */
static int nd_queue_drop_move(void) {
  UINT32 i = g_tail;
  UINT32 j;

  while (i != g_head) {
    if (g_queue[i].type == ND_EV_MOUSE_MOVE) {
      /* Walk the ring modulo its size. The old `j + 1 != g_head` form ran
       * past the array whenever the head had wrapped to 0. */
      for (j = i; (j + 1u) % ND_EVENT_QUEUE != g_head;
           j = (j + 1u) % ND_EVENT_QUEUE) {
        g_queue[j] = g_queue[(j + 1u) % ND_EVENT_QUEUE];
      }
      g_head = (g_head + ND_EVENT_QUEUE - 1u) % ND_EVENT_QUEUE;
      return 1;
    }
    i = (i + 1u) % ND_EVENT_QUEUE;
  }
  return 0;
}

void nd_input_push(const nd_event_t *ev) {
  UINT32 next = (g_head + 1u) % ND_EVENT_QUEUE;

  if (next == g_tail) {
    if (ev->type == ND_EV_MOUSE_MOVE) {
      return; /* full: a stale position is the cheapest thing to lose */
    }
    if (!nd_queue_drop_move()) {
      /* Nothing movable in the queue: drop the oldest event rather than
       * the button edge that is arriving now. */
      g_tail = (g_tail + 1u) % ND_EVENT_QUEUE;
    }
    next = (g_head + 1u) % ND_EVENT_QUEUE;
  }
  g_queue[g_head] = *ev;
  g_head = next;
}

int nd_input_pop(nd_event_t *out) {
  if (g_tail == g_head) {
    return 0;
  }
  *out = g_queue[g_tail];
  g_tail = (g_tail + 1u) % ND_EVENT_QUEUE;
  /* (c) What the consumer actually receives. Logging the first few in full
   * separates "the decoder never queued anything" from "the router never
   * popped it"; the periodic summary keeps a long run observable. */
  g_diag_pop++;
  if (out->type < (UINT8)(sizeof(g_diag_pop_types) /
                          sizeof(g_diag_pop_types[0]))) {
    g_diag_pop_types[out->type]++;
  }
  if (g_diag_pop <= ND_DIAG_BURST * 2u) {
    kputs("[NDQ] pop#");
    ps2_dec(g_diag_pop);
    kputs(" type=");
    ps2_dec(out->type);
    kputs(" key=");
    ps2_dec(out->key);
    kputs(" at ");
    ps2_dec((UINT32)(UINT16)out->x);
    kputs(",");
    ps2_dec((UINT32)(UINT16)out->y);
    kputs(" btn=");
    ps2_dec(out->button);
    kputs("\n");
  } else if ((g_diag_pop % 256u) == 0u) {
    kputs("[NDQ] popped total=");
    ps2_dec(g_diag_pop);
    kputs(" move=");
    ps2_dec(g_diag_pop_types[ND_EV_MOUSE_MOVE]);
    kputs(" down=");
    ps2_dec(g_diag_pop_types[ND_EV_MOUSE_DOWN]);
    kputs(" up=");
    ps2_dec(g_diag_pop_types[ND_EV_MOUSE_UP]);
    kputs(" key=");
    ps2_dec(g_diag_pop_types[ND_EV_KEY]);
    kputs(" wheel=");
    ps2_dec(g_diag_pop_types[ND_EV_WHEEL]);
    kputs("\n");
  }
  return 1;
}

void nd_input_mouse(INT32 *x, INT32 *y, UINT8 *buttons) {
  if (x != 0) {
    *x = g_mx;
  }
  if (y != 0) {
    *y = g_my;
  }
  if (buttons != 0) {
    *buttons = g_buttons;
  }
}

static void nd_flush_src_moves(UINT8 src);

/* Every wheel producer used to build the event with memset(0) and fill in
 * only the notch, so `ev.x`/`ev.y` were (0,0). The WM aims a notch by hit
 * testing that position, which meant every notch in the system landed on the
 * desktop's top-left corner: no client window ever saw one, and a list or a
 * page could only be scrolled from the keyboard. Stamp the event with the
 * cursor position instead, after committing any motion still buffered for the
 * same source (the wheel packet usually arrives with its own dx/dy, and the
 * notch must belong to the position that packet just produced).
 *
 * Negative notches are towards the user (down), matching ND_EV_WHEEL. */
void nd_input_feed_wheel(UINT8 src, INT32 notches) {
  nd_event_t ev;

  if (notches == 0) {
    return;
  }
  if (src >= ND_INPUT_SRC_COUNT) {
    src = ND_INPUT_SRC_OTHER;
  }
  nd_flush_src_moves(src);
  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_WHEEL;
  ev.x = (INT16)g_mx;
  ev.y = (INT16)g_my;
  ev.dy = (INT16)((notches > 32767) ? 32767
                : (notches < -32768) ? -32768 : notches);
  nd_input_push(&ev);
}

/* ---- 8042 helpers ----------------------------------------------------- */

/* "0xNN": the bring-up log prints raw controller bytes, and the 16-digit
 * kputs_hex() spelling of a single ACK is unreadable there. */
static void ps2_hex8(UINT8 v) {
  static const char digits[] = "0123456789ABCDEF";
  char buf[5];

  buf[0] = '0';
  buf[1] = 'x';
  buf[2] = digits[(v >> 4) & 0x0Fu];
  buf[3] = digits[v & 0x0Fu];
  buf[4] = '\0';
  kputs(buf);
}

static void ps2_log(const char *what, const char *verdict, UINT8 value,
                    int with_value) {
  kputs("[PS2] ");
  kputs(what);
  kputs(": ");
  kputs(verdict);
  if (with_value != 0) {
    kputs(" ");
    ps2_hex8(value);
  }
  kputs("\n");
}

/* Plain decimal for the counters in these logs; kputs_hex() spells them in
 * 16 digits, which buries a two-digit count. */
static void ps2_dec(UINT32 v) {
  char buf[12];
  UINT32 digits = 0;
  UINT32 i;

  if (v == 0u) {
    kputs("0");
    return;
  }
  while (v != 0u && digits < 10u) {
    buf[digits++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  for (i = 0; i < digits / 2u; i++) {
    char t = buf[i];

    buf[i] = buf[digits - 1u - i];
    buf[digits - 1u - i] = t;
  }
  buf[digits] = '\0';
  kputs(buf);
}

/* Wait for the controller's input buffer to empty, so a command or data byte
 * can be written. A full buffer is not an error by itself - the 8042 holds a
 * byte for a moment while it clocks it out to a device - but a buffer that
 * never empties is a controller with a byte it cannot deliver, and from then
 * on every command times out. That state used to leave no trace at all: the
 * callers logged "dropped" per attempt and the watchdog kept retrying into
 * silence. The run length is counted and the third consecutive timeout prints
 * one line, so a wedged port is visible on the wire instead of being inferred
 * from a keyboard that never works again. */
static int ps2_wait_in(void) {
  UINT32 spins;

  for (spins = 0; spins < 100000u; spins++) {
    if ((io_in8(PS2_STATUS) & PS2_ST_IN_FULL) == 0u) {
      g_in_busy = 0u;
      return 1;
    }
  }
  g_in_busy++;
  g_in_busy_total++;
  if (g_in_busy == 3u) {
    kputs("[PS2] controller input buffer stuck: three writes in a row timed "
          "out (a device byte is not being clocked out)\n");
  } else if (g_in_busy > 3u && (g_in_busy & 63u) == 0u) {
    kputs("[PS2] controller input buffer still stuck after ");
    ps2_dec(g_in_busy);
    kputs(" write attempts\n");
  }
  return 0;
}

/* Read one byte from the output buffer. Status bits 6/7 flag a parity or
 * timeout error: the byte is consumed but never decoded. With `aux_only`,
 * keyboard bytes are consumed and dropped as well - the keyboard is parked
 * while the mouse is programmed, so any byte it sends there is stale. */
static int ps2_read_byte(UINT8 *out, UINT8 aux_only, UINT32 spins) {
  UINT32 i;

  for (i = 0; i < spins; i++) {
    UINT8 status = io_in8(PS2_STATUS);

    if ((status & PS2_ST_OUT_FULL) == 0u) {
      io_wait();
      continue;
    }
    if ((status & PS2_ST_ERR) != 0u) {
      (void)io_in8(PS2_DATA);
      continue;
    }
    if (aux_only != 0u && (status & PS2_ST_AUX) == 0u) {
      (void)io_in8(PS2_DATA);
      continue;
    }
    *out = io_in8(PS2_DATA);
    return 1;
  }
  return 0;
}

/* There is deliberately no "read one byte from the keyboard side" helper any
 * more. It returned whichever non-aux byte arrived first, which is right for a
 * probe that only asks "did the device speak" and wrong for every command that
 * has an answer of its own: a make or break code already in the output buffer
 * then *is* the answer (see ps2_kbd_reply / ps2_kbd_is_reply). Every caller of
 * that helper - the 0xF4 arm, the 0xFF reset, the 0xEE probe - now goes through
 * ps2_kbd_reply, which keeps the keystroke and waits for a real reply. */

/* Read the controller's configuration byte.
 *
 * 0x20 is answered by the 8042 itself, but the answer comes through the same
 * one-byte output buffer the devices use, and every other byte in that buffer
 * is not a config byte. Rung three of the keyboard ladder is the worst moment
 * to forget it: it runs right behind a 0xFF reset and a failed 0xF4, so a 0xFA,
 * the slow BAT 0xAA or a make code can be waiting when the read goes out.
 *
 * Two rules tell the answer apart. Every device reply (0xFA, 0xFE, 0xEE, 0xAA,
 * 0xFC) has bit 7 set and a config byte never does, so those are stale bytes of
 * commands already given up on and are dropped. A make code with bit 3 set is a
 * real keystroke that happened to be in front of the answer: it goes back to
 * the raw ring. Bit 3 of the config byte itself ("ignore keyboard clock") is
 * also 0 on every controller that matters, which is what makes a make code
 * distinguishable at all. */
static int ps2_read_cfg(UINT8 *out, UINT32 spins) {
  UINT32 i;

  for (i = 0; i < spins; i++) {
    UINT8 status = io_in8(PS2_STATUS);
    UINT8 b;

    if ((status & PS2_ST_OUT_FULL) == 0u) {
      io_wait();
      continue;
    }
    b = io_in8(PS2_DATA);
    if ((status & PS2_ST_ERR) != 0u) {
      continue;
    }
    if ((status & PS2_ST_AUX) != 0u) {
      ps2_ring_store(b, PS2_ST_AUX);
      continue;
    }
    if ((b & 0x80u) != 0u) {
      continue; /* a device reply: stale by the time it is read */
    }
    if ((b & PS2_CFG_IGNORE_KBD_CLK) != 0u) {
      ps2_ring_store(b, 0u); /* a make code, not the configuration */
      continue;
    }
    *out = b;
    return 1;
  }
  return 0;
}

/* Both writers used to be void: when the command buffer stayed full for the
 * whole wait they returned without writing and without a trace. 0xAD/0xAE/
 * 0xF4 are the bytes that decide whether the keyboard reports at all, so a
 * silently dropped one leaves a dead keyboard and a log that says nothing.
 * They now report whether the byte actually went out. */
static int ps2_cmd(UINT8 cmd) {
  if (!ps2_wait_in()) {
    return 0;
  }
  io_out8(PS2_CMD, cmd);
  io_wait(); /* the 8042 needs a settling delay between bytes */
  return 1;
}

static int ps2_write(UINT8 data) {
  if (!ps2_wait_in()) {
    return 0;
  }
  io_out8(PS2_DATA, data);
  io_wait();
  return 1;
}

/* Empty the controller's output buffer. Two jobs share this loop and they want
 * opposite things from a byte that is already there:
 *
 * - bring-up: everything waiting was produced before the driver owned the
 *   ports, so all of it goes (keep_keys == 0);
 * - after a repair rung: the user may have typed while the watchdog worked,
 *   and a make code thrown away here is a keystroke that never appears - a
 *   successful repair then still reads as "the keyboard is half dead"
 *   (keep_keys != 0).
 *
 * Device replies answer commands already given up on and are dropped either
 * way; 0xE0/0xE1 are extended-key prefixes and count as keystrokes. A pointer
 * byte dropped in keep mode marks a gap so the mouse decoder resynchronises
 * instead of taking the rest of a half packet for a header.
 *
 * "Reply" is not "any byte with bit 7 set". A set-2 *break* code sets it too
 * (make | 0x80), and the two collide on real values: 0xAA is both "BAT passed"
 * and the left Shift release, 0x9D is the Ctrl release. Dropping them here ate
 * the release of whatever the user was holding when a repair rung ran, so the
 * decoder kept g_shift/g_ctrl set and every later keystroke arrived shifted -
 * the keyboard read as "half dead" right after it had been repaired. Only the
 * values no set-2 break code can take are dropped: 0xFA/0xFE/0xFF/0xEE (the
 * matching make codes 0x7A/0x7E/0x7F/0x6E are not in set 2). */
static void ps2_flush_keep(int keep_keys) {
  UINT32 guard = 64;

  while (guard-- > 0) {
    UINT8 status = io_in8(PS2_STATUS);
    UINT8 b;

    if ((status & PS2_ST_OUT_FULL) == 0u) {
      break;
    }
    b = io_in8(PS2_DATA);
    if (keep_keys == 0) {
      continue;
    }
    if ((status & PS2_ST_AUX) != 0u) {
      g_raw_gap = 1u; /* the pointer's packet lost a byte here */
      continue;
    }
    if (b == 0xFAu || b == 0xFEu || b == 0xFFu || b == 0xEEu) {
      continue; /* a reply, not a key: no set-2 break code can be these */
    }
    ps2_ring_store(b, 0u);
    g_kbd_flush_kept++;
  }
}

static void ps2_flush(void) { ps2_flush_keep(0); }

/* Open the controller's keyboard port (0xAE). Every byte addressed to the
 * keyboard *device* has to go out through an open port: with the port closed
 * (0xAD, a firmware POST, an 0xAE that was itself dropped) a 0x60 write is
 * not clocked anywhere, the byte simply stays in the controller's input
 * buffer, and from then on every command - including the 0x60 write that
 * would clear the keyboard clock gate - times out. That is a keyboard that is
 * gone until the next reboot, and rung two of the ladder used to walk into it
 * by writing 0xFF to a port it had not opened.
 *
 * 0xAE is idempotent, so the repair path opens the port before every device
 * byte instead of trusting a state bit that a firmware POST can invalidate
 * behind the driver's back. Returns 0 when the command byte could not be
 * written, which is also the signal that says "do not write the data byte". */
static int ps2_kbd_open(void) {
  if (!ps2_cmd(PS2_CMD_ENABLE_K)) {
    return 0;
  }
  io_wait();
  return 1;
}

/* Bytes a keyboard (or the controller in front of it) sends as the *answer* to
 * a command, as opposed to the key stream: 0xFA ack, 0xFE resend, 0xAA BAT
 * passed, 0xEE echo, 0xFB/0xFC/0xFD/0xFF the error responses. Everything else
 * - make codes, break codes, the 0xE0/0xE1 prefixes - belongs to the keys.
 *
 * The distinction cannot be made with bit 7: a break code (0x9E, 0x8A, ...) has
 * it set too, so "any byte with bit 7 set" hands a key *release* to a command
 * that is waiting for its answer, the command is judged refused, and the
 * release is gone with it. */
static int ps2_kbd_is_reply(UINT8 b) {
  return b == PS2_ACK || b == PS2_RESEND || b == 0xAAu || b == 0xEEu ||
         b == 0xFBu || b == 0xFCu || b == 0xFDu || b == 0xFFu;
}

/* Defined below; ps2_kbd_arm needs it and its comment belongs with its body. */
static int ps2_kbd_reply(UINT8 *out, UINT32 spins);

/* Open the keyboard: 0xAE opens the controller's keyboard port, 0xF4 turns
 * scanning on inside the device. Both are one-shot bytes and either one can
 * be lost - the 8042 input buffer may still be full (command dropped), or a
 * device that came out of reset at 0xF5 answers nothing at all. A single lost
 * ACK used to leave a keyboard that reports nothing for the rest of the boot
 * while every other 8042 command still ACKs, which reads exactly like "the
 * keyboard stopped working until a reboot". Retry the pair and report every
 * attempt that does not land. Returns 1 when the device acknowledged 0xF4. */
static int ps2_kbd_arm(const char *why) {
  UINT32 attempt;
  UINT8  ack = 0u;

  for (attempt = 0; attempt < PS2_TRIES; attempt++) {
    UINT32 quiet;

    if (!ps2_kbd_open()) {
      ps2_log(why, "0xAE dropped (input buffer busy)", 0u, 0);
      continue;
    }
    if (!ps2_write(PS2_DEV_ENABLE)) {
      ps2_log(why, "0xF4 dropped (input buffer busy)", 0u, 0);
      continue;
    }
    /* The answer is 0xFA, and it arrives *behind* whatever the user was typing
     * when the byte went out. ps2_read_kbd() returns any byte at all, so a make
     * code in front of the ACK used to be read as the answer, the arm was
     * declared refused, and g_ps2_kbd_enable stayed at 2 for the rest of the
     * boot: the bring-up lamp sync below is skipped and kbd_led_flush() exits on
     * its first line, so the lock lamps never match the decoder again. The
     * keystroke was eaten too. ps2_kbd_reply() puts the keystroke back in the
     * raw ring and waits for a real reply. A stale BAT or echo in front of the
     * answer is not an answer either: skip those and keep waiting. */
    ack = 0u;
    for (quiet = 0; quiet < 4u; quiet++) {
      if (ps2_kbd_reply(&ack, PS2_TMO_CMD) == 0) {
        ack = 0u;
        break;
      }
      if (ack != 0xAAu && ack != 0xEEu) {
        break;
      }
    }
    if (ack == 0u) {
      ps2_log(why, "no reply", 0u, 0);
      continue;
    }
    if (ack == PS2_ACK) {
      ps2_log(why, attempt == 0u ? "ACK" : "ACK after retry", ack, 1);
      return 1;
    }
    ps2_log(why, ack == PS2_RESEND ? "resend requested" : "unexpected", ack, 1);
    if (ack != PS2_RESEND) {
      return 0;
    }
  }
  return 0;
}

/* Read one *device reply* from the keyboard side, keeping keystrokes.
 *
 * Reading the output buffer as it comes hands back whatever arrived first,
 * which is right for a probe that only wants to know whether the device spoke.
 * A command that has a parameter byte and two answers cannot afford that: a
 * make code that happened to be in front of the 0xFA would be taken for the
 * answer, the command would be given up on, and the keystroke would be gone.
 * Everything that is not a reply (see ps2_kbd_is_reply: make codes, break
 * codes, the 0xE0/0xE1 prefixes) goes back into the raw ring. */
static int ps2_kbd_reply(UINT8 *out, UINT32 spins) {
  UINT32 i;

  for (i = 0; i < spins; i++) {
    UINT8 status = io_in8(PS2_STATUS);
    UINT8 b;

    if ((status & PS2_ST_OUT_FULL) == 0u) {
      io_wait();
      continue;
    }
    if ((status & PS2_ST_ERR) != 0u) {
      (void)io_in8(PS2_DATA);
      continue;
    }
    if ((status & PS2_ST_AUX) != 0u) {
      ps2_ring_store(io_in8(PS2_DATA), PS2_ST_AUX);
      continue;
    }
    b = io_in8(PS2_DATA);
    if (ps2_kbd_is_reply(b)) {
      *out = b;
      return 1;
    }
    ps2_ring_store(b, 0u); /* a keystroke ahead of the answer */
  }
  return 0;
}

/* The mask the decoder's two locks add up to. */
static UINT8 nd_led_mask(void) {
  return (UINT8)((g_caps != 0 ? PS2_LED_CAPS : 0u) |
                 (g_num != 0 ? PS2_LED_NUM : 0u));
}

/* Set the lock lamps: 0xED, then the mask, each answered with 0xFA.
 *
 * open_port == 0 skips the 0xAE, for the call right behind ps2_kbd_arm() that
 * has just opened the port; everywhere else the port is opened first because a
 * device byte written through a closed port wedges the controller (see
 * ps2_kbd_open).
 *
 * The two-byte command is driven as a state machine, not as one retry loop: once
 * 0xED has been acknowledged the only byte the device will listen to is the
 * mask, so a retry that starts over with 0xED hands the device the wrong
 * parameter (see g_kbd_param_pending). A parameter that cannot be written on
 * this pass stays pending and the next poll pass delivers it, rather than
 * pretending the lamps were set. */
static int ps2_kbd_leds(UINT8 mask, const char *why, int open_port) {
  UINT32 attempt;
  UINT8  reply = 0u;

  for (attempt = 0; attempt < PS2_TRIES; attempt++) {
    if (open_port != 0 && !ps2_kbd_open()) {
      ps2_log(why, "0xAE dropped (input buffer busy)", 0u, 0);
      continue;
    }
    if (!g_kbd_param_pending) {
      if (!ps2_write(PS2_DEV_SET_LEDS)) {
        ps2_log(why, "0xED dropped (input buffer busy)", 0u, 0);
        continue;
      }
      if (!ps2_kbd_reply(&reply, PS2_TMO_CMD)) {
        /* The command may well have arrived; only its ACK was lost. Assume it
         * did and go on with the mask: sending 0xED a second time is exactly
         * how the device ends up latching 0xED as its lamp mask. */
        ps2_log(why, "no ack to 0xED; delivering the mask anyway", 0u, 0);
        g_kbd_param_pending = 1u;
      } else if (reply == PS2_RESEND) {
        continue;
      } else if (reply != PS2_ACK) {
        ps2_log(why, "0xED refused", reply, 1);
        g_led_fails++;
        return 0;
      } else {
        g_kbd_param_pending = 1u;
      }
    }
    if (!ps2_write(mask)) {
      ps2_log(why, "led byte dropped (input buffer busy); kept for next pass",
              0u, 0);
      g_led_fails++;
      return 0;
    }
    if (!ps2_kbd_reply(&reply, PS2_TMO_CMD)) {
      ps2_log(why, "no ack to the led byte; kept for next pass", 0u, 0);
      g_led_fails++;
      return 0;
    }
    if (reply == PS2_RESEND) {
      continue; /* same state on the device: it still wants the mask */
    }
    if (reply != PS2_ACK) {
      ps2_log(why, "led byte refused", reply, 1);
      g_led_fails++;
      return 0;
    }
    g_kbd_param_pending = 0u;
    g_led_mask = mask;
    g_led_sets++;
    ps2_log(why, "lamps set", mask, 1);
    return 1;
  }
  g_led_fails++;
  return 0;
}

/* Push a pending lamp change. Called from the poll pass rather than from
 * key_down(): that runs inside the IRQ1 handler, and the two 0xFA answers have
 * to be read out of the same one-byte output buffer the handler is draining.
 * A keyboard that never took 0xED is asked ND_LED_TRIES_MAX times and then
 * left alone, so one refusal cannot turn every poll pass into a timeout. */
static void kbd_led_flush(void) {
  UINT8 mask;
  UINT64 flags;
  int   ok;

  /* Nothing is listening on the device side until 0xF4 was acknowledged; the
   * byte would sit in the controller's input buffer and wedge every later
   * command. The request stays pending across a re-arm. */
  if (g_ps2_kbd_enable != 1u) {
    /* 0xF4 was sent and never answered, so the device side is unknown: it may
     * be scanning already (the ACK was lost) or sitting at 0xF5. Nothing else
     * in the boot asks again - the ladder only fires after ND_KBD_SILENT_POLLS
     * *empty* passes, and a keyboard that is scanning keeps resetting that
     * counter whether or not its lamps work - so this is the only path that
     * can ever turn the lamps back on. That matters because with enable stuck
     * at 2 the bring-up lamp sync below is skipped and every later 0xED write
     * is refused here, leaving a dark NumLock over a pad that types digits and
     * a CapsLock lamp that disagrees with the next letter.
     *
     * 0xF4 is idempotent, so retrying is harmless, but the rate backs off to
     * ten minutes: a board with an 8042 and no PS/2 keyboard is the common
     * case here, and each attempt costs PS2_TRIES timeouts.
     *
     * A 0xED parameter the device is still waiting for must not be handed this
     * byte - it would take 0xF4 as the lamp mask - so the two debts never
     * overlap. */
    if (g_ps2_kbd_enable != 2u || g_ps2_ctl != 1u ||
        g_kbd_param_pending != 0u) {
      return;
    }
    /* While the repair ladder is working it owns the device: its rungs are
     * spaced by tick counts and its re-arms are what a silent keyboard needs,
     * so a second 0xAE/0xF4 conversation from here would interleave with the
     * rung that is in the middle of its own retries. This path exists for the
     * case the ladder never sees at all - a keyboard that is scanning, so the
     * silence window never opens, whose 0xF4 at bring-up lost its ACK. */
    if (g_kbd_ladder_used != 0u) {
      return;
    }
    if (g_kbd_arm_wait != 0u) {
      g_kbd_arm_wait--;
      return;
    }
    flags = irq_save();
    ok = ps2_kbd_arm("keyboard enable (0xF4 unacknowledged)");
    irq_restore(flags);
    if (ok == 0) {
      if (g_kbd_arm_interval == 0u) {
        g_kbd_arm_interval = ND_KBD_ARM_RETRY_POLLS;
      } else if (g_kbd_arm_interval < ND_KBD_ARM_RETRY_MAX) {
        g_kbd_arm_interval *= 2u;
        if (g_kbd_arm_interval > ND_KBD_ARM_RETRY_MAX) {
          g_kbd_arm_interval = ND_KBD_ARM_RETRY_MAX;
        }
      }
      g_kbd_arm_wait = g_kbd_arm_interval;
      if (g_kbd_arm_logged == 0u) {
        g_kbd_arm_logged = 1u;
        kputs("[PS2] 0xF4 was never acknowledged: lock lamps stay dark until "
              "it lands; retrying the enable from the poll pass\n");
      }
      return;
    }
    g_ps2_kbd_enable = 1u;
    g_kbd_arm_interval = 0u;
    g_kbd_arm_wait = 0u;
    g_kbd_arm_logged = 0u;
    g_led_fails = 0u;
    g_led_gaveup = 0u;
    /* The lamp sync bring-up skipped, on the next pass. */
    g_led_pending = 1u;
    return;
  }
  /* A parameter the device is already waiting for outranks both the "nothing
   * to do" and the "gave up" exits below. 0xED is a command with one byte
   * behind it, and until that byte arrives the keyboard stays in command state
   * and reads every scan code it sends as that parameter - keys stop arriving
   * while the pointer keeps working, which is the report this path exists for.
   * The command budget is about not re-sending a *command* into a port that
   * refuses bytes; the parameter is the one write that has to keep being
   * tried, because no later command can undo it. It is retried at a slow rate
   * rather than on every pass: each attempt on a stuck controller spends
   * ps2_wait_in()'s whole spin budget. */
  if (g_kbd_param_pending != 0u) {
    if (g_led_param_wait != 0u) {
      g_led_param_wait--;
      return;
    }
    mask = nd_led_mask();
    flags = irq_save();
    (void)ps2_kbd_leds(mask, "keyboard leds (0xED parameter)", 1);
    irq_restore(flags);
    if (g_kbd_param_pending != 0u) {
      g_led_param_wait = ND_LED_PARAM_RETRY_POLLS;
      if (g_led_param_logged == 0u) {
        g_led_param_logged = 1u;
        kputs("[PS2] keyboard is waiting for the 0xED parameter: scan codes "
              "are swallowed until it lands, retrying every ");
        ps2_dec(ND_LED_PARAM_RETRY_POLLS);
        kputs(" polls\n");
      }
      return;
    }
    /* It landed, so the keyboard is out of command state and the next lamp
     * change is a fresh conversation: hand the command budget back. The lamps
     * now show `mask`, so the request is only still pending if a lock changed
     * while the byte was in flight. */
    g_led_fails = 0u;
    g_led_param_wait = 0u;
    g_led_param_logged = 0u;
    g_led_pending = (UINT8)(mask == nd_led_mask() ? 0u : 1u);
    return;
  }
  if (g_led_pending == 0u || g_led_gaveup != 0u) {
    return;
  }
  mask = nd_led_mask();
  /* "The lamps already show this mask" only means nothing has to be sent when
   * the device is not in the middle of the command. A device that took 0xED and
   * never got its parameter is still waiting for one byte, and that byte is the
   * only thing that lets it report keys again. */
  if (mask == g_led_mask && !g_kbd_param_pending) {
    g_led_pending = 0u;
    return;
  }
  flags = irq_save();
  (void)ps2_kbd_leds(mask, "keyboard leds", 1);
  irq_restore(flags);
  if (g_led_mask == mask && !g_kbd_param_pending) {
    g_led_pending = 0u;
    return;
  }
  if (g_led_fails >= ND_LED_TRIES_MAX) {
    if (g_kbd_param_pending != 0u) {
      /* Not a give-up: this command reached the device and never got its byte,
       * so the keyboard is waiting for that byte and swallows every scan code
       * until it arrives. Hand it to the parameter path above, which retries
       * slowly and never stops. */
      g_led_pending = 1u;
      g_led_param_wait = ND_LED_PARAM_RETRY_POLLS;
      return;
    }
    g_led_pending = 0u;
    g_led_gaveup = 1u;
    kputs("[PS2] keyboard leds: giving up after ");
    ps2_dec(g_led_fails);
    kputs(" failed sets\n");
  }
}

/* B-45 echo probe: a keyboard that answers 0xEE is alive and simply has
 * nothing to report, which is what an idle desktop looks like. Silence means
 * the device stopped scanning (or the port was closed under it) and only a
 * re-arm brings it back. Runs with interrupts parked so a live IRQ1 handler
 * cannot steal the reply out of the output buffer. A late 0xEE that reaches
 * the decoder instead is harmless: set 1 has no make code for it.
 *
 * "Could not ask" is its own answer. The old code returned "alive" when the
 * 0xEE byte never left the controller, so a wedged controller - input buffer
 * full for the rest of the boot - made every later probe look like a healthy
 * idle keyboard and the watchdog never fired again. */
static int ps2_kbd_alive(void) {
  UINT8 reply = 0u;

  /* The echo is a device byte like any other: sending it through a closed
   * port is exactly how the controller's input buffer gets wedged, and this
   * probe runs on every silence window - the one place where that would
   * happen before any repair rung could have tried to help. */
  if (!ps2_kbd_open()) {
    return ND_KBD_CANNOT_ASK;
  }
  if (!ps2_write(0xEEu)) {
    return ND_KBD_CANNOT_ASK;
  }
  if (ps2_kbd_reply(&reply, PS2_TMO_CMD) == 0) {
    return ND_KBD_DEAD;
  }
  if (reply == 0xEEu) {
    return ND_KBD_ALIVE;
  }
  if (reply != PS2_ACK) {
    return ND_KBD_ALIVE; /* the device spoke, even if not with the echo */
  }
  if (ps2_kbd_reply(&reply, PS2_TMO_CMD) == 0) {
    return ND_KBD_ALIVE; /* ACKed but the echo was lost: alive */
  }
  return ND_KBD_ALIVE;
}

/* Ladder rung two: the device's own reset. 0xFF answers 0xFA and then 0xAA
 * when the self-test passes; a device that ignores it is gone, but the re-arm
 * that follows is what actually proves movement.
 *
 * The port is opened first. 0xFF is a device byte and the controller only
 * clocks it out while the keyboard port is open; behind a closed port it
 * occupies the input buffer and the controller then refuses every later
 * command, including the re-init that would have reopened the port. The old
 * order - 0xFF straight to 0x60 - turned "the ladder is about to rescue a
 * silent keyboard" into "no keyboard until reboot". */
static int ps2_kbd_reset(void) {
  UINT32 attempt;
  UINT8  reply = 0u;

  if (!ps2_kbd_open()) {
    ps2_log("keyboard reset", "0xAE dropped; 0xFF not sent", 0u, 0);
    return 0;
  }
  for (attempt = 0; attempt < PS2_TRIES; attempt++) {
    if (!ps2_write(PS2_DEV_RESET)) {
      ps2_log("keyboard reset", "0xFF dropped (input buffer busy)", 0u, 0);
      return 0;
    }
    if (ps2_kbd_reply(&reply, PS2_TMO_CMD) == 0) {
      ps2_log("keyboard reset", "no ack", 0u, 0);
      return 0;
    }
    if (reply == PS2_RESEND) {
      continue; /* 0xFE: the device wants the command again */
    }
    if (reply != PS2_ACK) {
      ps2_log("keyboard reset", "unexpected reply", reply, 1);
      return 0;
    }
    /* The BAT result can be slow on old hardware, and losing it is not proof
     * of anything: the re-arm afterwards is the real test. */
    if (ps2_kbd_reply(&reply, PS2_TMO_BAT) != 0) {
      ps2_log("keyboard reset",
              reply == 0xAAu ? "self-test passed" : "self-test failed",
              reply, 1);
      return reply == 0xAAu;
    }
    ps2_log("keyboard reset", "self-test reply lost", 0u, 0);
    return 1;
  }
  return 0;
}

/* Ladder rung three: the controller. 0xAE re-opens the keyboard port and bit 0
 * of the configuration byte is the keyboard interrupt enable - the two pieces
 * of state a firmware POST can leave cleared, which leaves a keyboard that
 * answers commands but never raises IRQ1. The mouse keeps its own port, so
 * nothing here disturbs the pointer.
 *
 * The byte that goes back is never the byte that was read. 0x1E/0x1F (make
 * codes) and 0xFA/0xFB (device replies) are all values this register must not
 * take: bit 4 gates the keyboard clock. Writing one back turned a keyboard
 * whose re-arm failed into one that could not be rescued at all until reboot,
 * with the pointer - USB on the machine that reported it - still alive. The
 * read below refuses those bytes and this write forces the bits the driver
 * needs, so a misread can only ever cost the two interrupt bits. */
static int ps2_kbd_reinit(void) {
  UINT8 cfg = 0u;
  UINT8 want;

  if (!ps2_kbd_open()) {
    ps2_log("keyboard reinit", "0xAE dropped (input buffer busy)", 0u, 0);
    return 0;
  }
  if (!ps2_cmd(PS2_CMD_READ_CFG)) {
    ps2_log("keyboard reinit", "0x20 dropped (input buffer busy)", 0u, 0);
    return 0;
  }
  if (ps2_read_cfg(&cfg, PS2_TMO_CMD) == 0) {
    ps2_log("keyboard reinit", "config byte unreadable", 0u, 0);
    return 0;
  }
  want = (UINT8)((cfg | PS2_CFG_KBD_IRQ | PS2_CFG_TRANSLATE) &
                 PS2_CFG_SAFE_MASK);
  if (cfg == want) {
    ps2_log("keyboard reinit", "config already correct", cfg, 1);
    return 1;
  }
  if (!ps2_cmd(PS2_CMD_WRITE_CFG)) {
    ps2_log("keyboard reinit", "0x60 dropped (input buffer busy)", 0u, 0);
    return 0;
  }
  if (!ps2_write(want)) {
    ps2_log("keyboard reinit", "config write dropped", 0u, 0);
    return 0;
  }
  io_wait();
  ps2_log("keyboard reinit", "config repaired", want, 1);
  return 1;
}

/* One byte through the 8042 gate to the mouse, plus its acknowledgement.
 * 0xFE asks for a resend and restarts the byte; 0xFC, any other value or
 * silence fails it. Every outcome is printed: on cloned 8042s the serial
 * log is the only place a missing 0xFA shows up. */
static UINT8 ps2_mouse_byte(const char *what, UINT8 value, UINT32 spins) {
  UINT32 attempt;
  UINT8 reply = 0;

  for (attempt = 0; attempt < PS2_TRIES; attempt++) {
    ps2_cmd(PS2_CMD_NEXT_MOUSE);
    ps2_write(value);
    if (ps2_read_byte(&reply, 1u, spins) == 0) {
      ps2_log(what, "no reply", 0u, 0);
      return 0u;
    }
    if (reply == PS2_ACK) {
      ps2_log(what, "ACK", reply, 1);
      return reply;
    }
    ps2_log(what, reply == PS2_RESEND ? "resend requested" : "unexpected",
            reply, 1);
    if (reply != PS2_RESEND) {
      return reply;
    }
  }
  return reply;
}

/* ---- pointer identification ---------------------------------------------
 *
 * A laptop's built-in pad answers to the plain mouse reset exactly like a
 * 3-byte mouse, so on a machine with no external mouse the cursor moves but
 * the wheel byte and every multi-finger gesture are missing. The three
 * identification sequences below are the classic ones: they cost a handful
 * of ACKs at boot and leave the device in its plain reporting mode unless the
 * sequence is followed through, except for IntelliMouse, where the 4-byte
 * format is the point. */

/* One command byte with no logging: these sequences send dozens of bytes
 * whose individual ACKs are noise. */
static UINT8 ps2_mouse_quiet(UINT8 value) {
  UINT32 attempt;
  UINT8  reply = 0;

  for (attempt = 0; attempt < PS2_TRIES; attempt++) {
    ps2_cmd(PS2_CMD_NEXT_MOUSE);
    ps2_write(value);
    if (ps2_read_byte(&reply, 1u, PS2_TMO_CMD) == 0) {
      return 0u;
    }
    if (reply == PS2_ACK) {
      return reply;
    }
    if (reply != PS2_RESEND) {
      return reply;
    }
  }
  return reply;
}

/* 0xF2 followed by the id byte. 0xFF on silence. */
static UINT8 ps2_mouse_id_read(void) {
  UINT8 id = 0xFFu;

  if (ps2_mouse_quiet(PS2_DEV_GET_ID) != PS2_ACK) {
    return 0xFFu;
  }
  if (ps2_read_byte(&id, 1u, PS2_TMO_CMD) == 0) {
    return 0xFFu;
  }
  return id;
}

/* Reset, consume BAT (0xAA) and the id that follows it. Returns 0xFF when
 * the device does not complete the sequence, which is also the answer for a
 * port with no device behind it. */
static UINT8 ps2_mouse_reset_id(void) {
  UINT8 b = 0u;

  if (ps2_mouse_quiet(PS2_DEV_RESET) != PS2_ACK) {
    return 0xFFu;
  }
  if (ps2_read_byte(&b, 1u, PS2_TMO_BAT) == 0 || b != 0xAAu) {
    return 0xFFu;
  }
  if (ps2_read_byte(&b, 1u, PS2_TMO_CMD) == 0) {
    return 0xFFu;
  }
  return b;
}

/* Send SET_RATE for each rate in turn, then ask for the id. */
static UINT8 ps2_mouse_id_after(const UINT8 *rates, UINT32 n) {
  UINT32 i;

  for (i = 0; i < n; i++) {
    if (ps2_mouse_quiet(PS2_DEV_SET_RATE) != PS2_ACK) {
      return 0xFFu;
    }
    if (ps2_mouse_quiet(rates[i]) != PS2_ACK) {
      return 0xFFu;
    }
  }
  return ps2_mouse_id_read();
}

static void ps2_log_pointer(UINT8 kind, UINT8 id) {
  const char *name = "plain mouse";

  if (kind == PS2_PAD_SYNAPTICS) {
    name = "Synaptics touchpad";
  } else if (kind == PS2_PAD_ELANTECH) {
    name = "Elantech touchpad";
  } else if (kind == PS2_PAD_ALPS) {
    name = "ALPS touchpad";
  } else if (kind == PS2_PAD_IMPS) {
    name = "IntelliMouse (wheel)";
  }
  kputs("[PS2] pointer: ");
  kputs(name);
  kputs(" id=");
  kputs_hex(id);
  kputs(", packets=");
  ps2_dec((UINT32)((kind == PS2_PAD_IMPS) ? 4u : 3u));
  kputs(" bytes\n");
}

static UINT8 ps2_mouse_identify(void) {
  static const UINT8 synaptics_rates[4] = { 0xC8u, 0xC8u, 0xC8u, 0xC8u };
  static const UINT8 elantech_rates[3] = { 0x0Au, 0x0Au, 0x0Au };
  static const UINT8 imps_rates[3] = { 200u, 100u, 80u };
  UINT8 id;

  /* Synaptics and ALPS both answer this one: four 200 Hz writes, then the id
   * reads 0x47 for Synaptics and 0x73 for ALPS. */
  id = ps2_mouse_id_after(synaptics_rates, 4u);
  if (id == 0x47u) {
    ps2_log_pointer(PS2_PAD_SYNAPTICS, id);
    return PS2_PAD_SYNAPTICS;
  }
  if (id == 0x73u) {
    ps2_log_pointer(PS2_PAD_ALPS, id);
    return PS2_PAD_ALPS;
  }

  /* Elantech answers three 10 Hz writes with an id of 0x03 or 0x04. It keeps
   * reporting 3-byte packets, so only the log line changes. */
  if (ps2_mouse_reset_id() != 0xFFu) {
    id = ps2_mouse_id_after(elantech_rates, 3u);
    if (id == 0x03u || id == 0x04u) {
      ps2_log_pointer(PS2_PAD_ELANTECH, id);
      return PS2_PAD_ELANTECH;
    }
  }

  /* IntelliMouse: 200, 100, 80 Hz, then 0x03 (wheel) or 0x04 (wheel and two
   * extra buttons). From here on the device sends a fourth byte, which the
   * decoder below reads as the wheel. */
  if (ps2_mouse_reset_id() != 0xFFu) {
    id = ps2_mouse_id_after(imps_rates, 3u);
    if (id == 0x03u || id == 0x04u) {
      ps2_log_pointer(PS2_PAD_IMPS, id);
      return PS2_PAD_IMPS;
    }
  }

  id = ps2_mouse_reset_id();
  ps2_log_pointer(PS2_PAD_PLAIN, id);
  return PS2_PAD_PLAIN;
}

void nd_input_init(void) {
  UINT8 cfg = 0;
  int cfg_valid = 0;
  int mouse_ok = 0;
  INT32 w = 1024;
  INT32 h = 768;

  g_head = 0;
  g_tail = 0;
  g_raw_head = 0;
  g_raw_tail = 0;
  g_raw_dropped = 0;
  g_raw_gap = 0;
  g_irq_logged = 0;
  g_mouse_bytes = 0;
  g_mouse_stall = 0;
  g_mouse_resync = 0;
  g_extended = 0;
  g_pause_at = 0u;
  g_shift = 0;
  g_caps = 0;
  /* Firmware lights NumLock on a typical PC and there is no register that says
   * which way it left the lock, so the pad starts out typing digits. Pressing
   * NumLock (0x45) moves it to the navigation labels and back. */
  g_num = 1;
  /* The lamps start out unknown: the mask below is sent once the keyboard has
   * taken 0xF4, so the hardware matches the state above instead of keeping
   * whatever the firmware left lit. */
  g_led_mask = PS2_LED_UNKNOWN;
  g_led_pending = 0u;
  g_led_sets = 0u;
  g_led_fails = 0u;
  g_led_gaveup = 0u;
  g_kbd_param_pending = 0u;
  g_led_param_wait = 0u;
  g_led_param_logged = 0u;
  g_ctrl = 0;
  g_buttons = 0;
  {
    UINT32 i;

    for (i = 0; i < ND_INPUT_SRC_COUNT; i++) {
      g_src_moves[i].count = 0u;
      g_src_moves[i].stamp = 0u;
    }
  }
  g_arb_stamp = 0u;
  g_rep_active = 0;
  g_rep_key = 0u;
  g_rep_src = 0u;
  g_rep_mods = 0u;
  g_rep_next_tick = 0u;
  g_ps2_make_held = 0;
  g_ps2_make_code = 0u;
  g_ps2_make_ext = 0u;
  nd_inputcfg_move_clear();
  g_absolute_frame = 0;
  g_absolute_src = 0xFFFFFFFFu;
  g_frame_key_count = 0u;
  g_frame_dropped_moves = 0u;
  g_frame_dropped_keys = 0u;
  g_arb_moves = 0u;
  g_arb_keys = 0u;
  g_diag_polls = 0u;
  g_diag_frames = 0u;
  g_diag_pkt_ok = 0u;
  g_diag_pkt_bad = 0u;
  g_ps2_ctl = 0u;
  g_ps2_aux = 0u;
  g_ps2_reset = 0u;
  g_ps2_devid = 0xFFu;
  g_ps2_pad = PS2_PAD_UNKNOWN;
  g_mouse_pkt_len = 3u;
  g_ps2_cfg = 0xFFu;
  g_ps2_irq = 0u;
  g_ps2_enable = 0u;
  g_ps2_kbd_enable = 0u;
  g_kbd_silent = 0u;
  g_kbd_repairs = 0u;
  g_kbd_resets = 0u;
  g_kbd_reinits = 0u;
  g_kbd_gaveup = 0u;
  g_kbd_ladder_used = 0u;
  g_kbd_slow_retries = 0u;
  g_kbd_flush_kept = 0u;
  g_kbd_arm_wait = 0u;
  g_kbd_arm_interval = 0u;
  g_kbd_arm_logged = 0u;
  g_in_busy = 0u;
  g_in_busy_total = 0u;
  /* No rung may run until the boot has settled; see nd_kbd_watchdog(). */
  g_kbd_next_retry = sched_ticks() + ND_KBD_GRACE_TICKS;
  /* The counters above are per bring-up, and this function legitimately runs
   * twice a boot (boot menu, then the desktop). Without a fingerprint, the
   * second run makes [NDX] kbd=0 read as "not one byte ever arrived" when it
   * only means "counting restarted here". */
  g_init_runs++;
  kputs("[NDI] init#");
  ps2_dec(g_init_runs);
  kputs(" ticks=");
  ps2_dec((UINT32)sched_ticks());
  kputs("\n");
  g_diag_pop = 0u;
  {
    UINT32 i;

    for (i = 0; i < (UINT32)(sizeof(g_diag_pop_types) /
                             sizeof(g_diag_pop_types[0])); i++) {
      g_diag_pop_types[i] = 0u;
    }
  }

  {
    nd_surface_t *cv = nd_canvas();
    const nd_display_t *d = nd_display();

    if (cv != 0 && cv->w > 0 && cv->h > 0) {
      w = cv->w;
      h = cv->h;
    } else if (d != 0 && d->available) {
      w = (INT32)d->width;
      h = (INT32)d->height;
    }
  }
  /* Same spot the software pointer starts at, so the first mouse packet
   * does not teleport the arrow. */
  g_mx = w / 2;
  g_my = h / 3;

  /* A floating bus reads back 0xFF - output full, input full, parity and
   * timeout errors at once - and means there is no 8042 at all. Skip the
   * whole sequence instead of burning time on timeouts; USB HID and the
   * absolute pointer are unaffected. */
  if (io_in8(PS2_STATUS) == 0xFFu) {
    g_ps2_ctl = 2u;
    kputs("[PS2] no 8042 controller; PS/2 input skipped\n");
  } else {
    UINT8 b = 0;
    int aux_test = 0;

    g_ps2_ctl = 1u;
    /* This function runs again for the desktop after the boot menu already
     * armed IRQ1/12. With the lines live, the handler would pull an ACK out
     * of the output buffer into the ring and the read below would time out,
     * so the whole sequence runs with interrupts parked and restores the
     * previous state once the handlers are registered and config is written. */
    UINT64 ps2_flags = irq_save();

    /* Park both devices: report bytes would otherwise race the command
     * replies read below. */
    ps2_cmd(PS2_CMD_DISABLE_K);
    ps2_cmd(PS2_CMD_DISABLE_M);
    ps2_flush();

    /* Controller self test. 0xAA reloads the config byte on most chipsets,
     * which is why the config is read after it and not before. The controller
     * answers this itself, so the short reply budget is enough. */
    ps2_cmd(PS2_CMD_SELF_TEST);
    if (ps2_read_byte(&b, 0u, PS2_TMO_CMD) == 0) {
      ps2_log("controller self-test", "no reply", 0u, 0);
    } else {
      ps2_log("controller self-test",
              b == PS2_SELF_TEST_PASS ? "pass" : "FAIL", b, 1);
    }

    /* Aux clock first, then the port test: a clone that fails 0xA9 can still
     * carry a working mouse, so the test only annotates the log. */
    ps2_cmd(PS2_CMD_ENABLE_M);
    ps2_cmd(PS2_CMD_TEST_AUX);
    if (ps2_read_byte(&b, 0u, PS2_TMO_CMD) == 0) {
      g_ps2_aux = 3u;
      ps2_log("aux port test", "no reply", 0u, 0);
    } else {
      aux_test = (b == PS2_AUX_TEST_PASS) ? 1 : 0;
      g_ps2_aux = (UINT8)(aux_test != 0 ? 1u : 2u);
      ps2_log("aux port test", aux_test != 0 ? "pass" : "FAIL", b, 1);
    }

    /* Keyboard translation on, both interrupt lines parked until the
     * handlers are registered below, and both clock lines enabled (bits 4/5
     * clear): firmware that powered up with a clock gated would otherwise
     * never see a 0xD4 byte reach the mouse. */
    ps2_cmd(PS2_CMD_READ_CFG);
    if (ps2_read_byte(&cfg, 0u, PS2_TMO_CMD) == 0) {
      ps2_log("config read", "no reply", 0u, 0);
    } else {
      UINT8 raw = cfg;

      /* Canonical 0x44: both clocks ON (bits 3/4/5 clear), translation on,
       * the system flag bit 2 set - firmware that left the aux clock gated is
       * exactly why an HP touchpad acknowledged every command and then never
       * sent a single report. */
      cfg = (UINT8)((cfg | 0x44u) & 0xC7u);
      cfg_valid = 1;
      g_ps2_cfg = cfg;
      ps2_log("config read", "value", raw, 1);
      ps2_cmd(PS2_CMD_WRITE_CFG);
      ps2_write(cfg);
      ps2_log("config write", "value", cfg, 1);
    }

    /* Known state before any parameter is touched: 0xFF answers 0xFA, then
     * BAT (0xAA) and the device id (0x00 = plain 3-byte mouse). */
    if (ps2_mouse_byte("mouse reset (0xFF)", PS2_DEV_RESET, PS2_TMO_CMD) !=
        PS2_ACK) {
      g_ps2_reset = 2u;
      if (aux_test == 0) {
        kputs("[PS2] aux port did not answer; mouse programming skipped\n");
      } else {
        kputs("[PS2] WARN mouse reset not acknowledged\n");
      }
    } else {
      mouse_ok = 1;
      g_ps2_reset = 1u;
      if (ps2_read_byte(&b, 1u, PS2_TMO_BAT) == 0) {
        ps2_log("mouse self-test", "no reply (still probing)", 0u, 0);
      } else if (b == 0xAAu) {
        ps2_log("mouse self-test", "pass", b, 1);
        if (ps2_read_byte(&b, 1u, PS2_TMO_CMD) != 0) {
          g_ps2_devid = b;
          ps2_log("mouse device id", b == 0x00u ? "plain 3-byte" : "id", b, 1);
        }
      } else {
        /* No BAT byte: this device went straight to the id. */
        g_ps2_devid = b;
        ps2_log("mouse device id", "id", b, 1);
      }
    }

    if (mouse_ok != 0) {
      /* What is actually on the AUX port decides the packet width. This runs
       * before the sample-rate block so a device that was left in a vendor
       * mode by the identification sequence gets its reporting rate set
       * again afterwards. */
      g_ps2_pad = ps2_mouse_identify();
      g_mouse_pkt_len = (UINT8)((g_ps2_pad == PS2_PAD_IMPS) ? 4u : 3u);
      /* 100 reports/s. That is the streaming default, but firmware on old
       * boards leaves the device at 40 Hz, which reads as a sluggish pointer. */
      if (ps2_mouse_byte("set sample rate (0xF3)", PS2_DEV_SET_RATE,
                         PS2_TMO_CMD) == PS2_ACK) {
        (void)ps2_mouse_byte("sample rate 100 Hz", 100u, PS2_TMO_CMD);
      }
      /* 3 counts/mm, the resolution 8042-era mice were built around. */
      if (ps2_mouse_byte("set resolution (0xE8)", PS2_DEV_SET_RES,
                         PS2_TMO_CMD) == PS2_ACK) {
        (void)ps2_mouse_byte("resolution 3/mm", 0x03u, PS2_TMO_CMD);
      }
      /* 1:1 scaling: 2:1 doubles every delta and is a classic source of
       * "the pointer jumps" on machines whose firmware left it enabled. */
      (void)ps2_mouse_byte("scaling 1:1 (0xE7)", PS2_DEV_SCALE_1_1,
                           PS2_TMO_CMD);
      /* Streaming on. This is the last byte that returns an ACK; packets
       * begin with the next movement. */
      if (ps2_mouse_byte("enable reporting (0xF4)", PS2_DEV_ENABLE,
                         PS2_TMO_CMD) == PS2_ACK) {
        g_ps2_enable = 1u;
      }
    }

    /* B-45: enabling the 8042's keyboard *interface* (0xAE) says nothing to
     * the keyboard itself. A device that firmware left at 0xF5 keeps scanning
     * off and never sends a byte - on the board that reported
     * "aux_bytes=0 kbd_bytes=0 pkts=0" that is indistinguishable from a
     * keyboard that is not there, because every 8042 command still ACKs.
     * Linux's atkbd sends 0xF4 for exactly this reason after its own
     * self-test. Both bytes are retried inside ps2_kbd_arm(). */
    g_ps2_kbd_enable = (UINT8)(ps2_kbd_arm("keyboard enable (0xAE/0xF4)") != 0
                                   ? 1u
                                   : 2u);
    ps2_flush(); /* drop reports queued while the interrupt lines were off */

    /* Line the lamps up with the decoder's locks before the first key: the
     * firmware's NumLock state cannot be read back anywhere, so the state
     * assumed in nd_input_init() is written out rather than guessed at. The
     * port is open from the arm above, so this needs no 0xAE. A refusal is
     * retried from the poll path, which spends the budget and then stops. */
    if (g_ps2_kbd_enable == 1u) {
      if (ps2_kbd_leds(nd_led_mask(), "keyboard leds", 0) != 0) {
        g_led_pending = 0u;
      } else {
        g_led_pending = 1u;
      }
    }

    /* One IRQ line failing must not take the other with it: on boards whose
     * ACPI marks IRQ12 level-triggered the aux registration is refused, and
     * the old code then unregistered the keyboard's IRQ1 as well, killing a
     * working keyboard to punish a mouse. */
    if (cfg_valid != 0) {
      int kbd_irq = irq_register(1u, 0u, ps2_irq, NULL, "ps2-keyboard");
      int aux_irq = irq_register(12u, 0u, ps2_irq, NULL, "ps2-mouse");

      if (aux_irq < 0) {
        (void)irq_unregister(12u, ps2_irq, NULL);
        kputs("[PS2] WARN mouse IRQ12 unavailable; keyboard IRQ1 kept\n");
        /* bit0 keyboard IRQ, bit2 system flag, bit6 translation; bit1 (mouse
         * IRQ) stays clear because nothing is behind it. */
        cfg = (UINT8)((cfg | 0x45u) & 0xC7u);
      } else {
        cfg = (UINT8)((cfg | 0x47u) & 0xC7u);
      }
      if (kbd_irq >= 0) {
        if (!ps2_cmd(PS2_CMD_WRITE_CFG) || !ps2_write(cfg)) {
          ps2_log("IRQ enable", "config write dropped", 0u, 0);
        }
        ps2_log("IRQ enable", "config", cfg, 1);
        g_ps2_irq = (UINT8)(aux_irq >= 0 ? 1u : 2u);
        kputs("[PS2] keyboard IRQ1 enabled");
        kputs(aux_irq >= 0 ? " + mouse IRQ12\n" : ", mouse IRQ12 missing\n");
      } else {
        (void)irq_unregister(12u, ps2_irq, NULL);
        kputs("[PS2] WARN keyboard IRQ1 unavailable: polling only\n");
      }
    } else {
      (void)irq_unregister(1u, ps2_irq, NULL);
      (void)irq_unregister(12u, ps2_irq, NULL);
      kputs("[PS2] WARN config byte unreadable: PS/2 IRQ not enabled\n");
    }
    irq_restore(ps2_flags);
  }
  nd_input_selftest_ps2();
  /* The argument is "a PS/2 mouse answered", not "it failed to". The caller
   * used to pass `mouse_ok == 0`, so a perfectly working PS/2 mouse had the
   * VMware backdoor pointer switched on next to it. Under QEMU that pointer
   * has no host position to report and keeps answering (0,0), which pinned
   * the cursor in the top-left corner: the desktop looked alive, the pointer
   * never moved, and every click landed on whatever is drawn at (0,0). */
  vm_mouse_init(mouse_ok != 0);
}

/* ---- scancode set 1 --------------------------------------------------- */

/* Unshifted and shifted ASCII for the printable keys of set 1. */
static const char g_keymap[128] = {
    [0x02] = '1', [0x03] = '2', [0x04] = '3', [0x05] = '4', [0x06] = '5',
    [0x07] = '6', [0x08] = '7', [0x09] = '8', [0x0A] = '9', [0x0B] = '0',
    [0x0C] = '-', [0x0D] = '=', [0x10] = 'q', [0x11] = 'w', [0x12] = 'e',
    [0x13] = 'r', [0x14] = 't', [0x15] = 'y', [0x16] = 'u', [0x17] = 'i',
    [0x18] = 'o', [0x19] = 'p', [0x1A] = '[', [0x1B] = ']', [0x1E] = 'a',
    [0x1F] = 's', [0x20] = 'd', [0x21] = 'f', [0x22] = 'g', [0x23] = 'h',
    [0x24] = 'j', [0x25] = 'k', [0x26] = 'l', [0x27] = ';', [0x28] = '\'',
    [0x29] = '`', [0x2B] = '\\', [0x2C] = 'z', [0x2D] = 'x', [0x2E] = 'c',
    [0x2F] = 'v', [0x30] = 'b', [0x31] = 'n', [0x32] = 'm', [0x33] = ',',
    [0x34] = '.', [0x35] = '/', [0x37] = '*', [0x39] = ' ',
};

static const char g_keymap_shift[128] = {
    [0x02] = '!', [0x03] = '@', [0x04] = '#', [0x05] = '$', [0x06] = '%',
    [0x07] = '^', [0x08] = '&', [0x09] = '*', [0x0A] = '(', [0x0B] = ')',
    [0x0C] = '_', [0x0D] = '+', [0x10] = 'Q', [0x11] = 'W', [0x12] = 'E',
    [0x13] = 'R', [0x14] = 'T', [0x15] = 'Y', [0x16] = 'U', [0x17] = 'I',
    [0x18] = 'O', [0x19] = 'P', [0x1A] = '{', [0x1B] = '}', [0x1E] = 'A',
    [0x1F] = 'S', [0x20] = 'D', [0x21] = 'F', [0x22] = 'G', [0x23] = 'H',
    [0x24] = 'J', [0x25] = 'K', [0x26] = 'L', [0x27] = ':', [0x28] = '"',
    [0x29] = '~', [0x2B] = '|', [0x2C] = 'Z', [0x2D] = 'X', [0x2E] = 'C',
    [0x2F] = 'V', [0x30] = 'B', [0x31] = 'N', [0x32] = 'M', [0x33] = '<',
    [0x34] = '>', [0x35] = '?', [0x37] = '*', [0x39] = ' ',
};

/* Keys the decoder has produced, and swallowed bytes it has already
 * reported. A byte that arrives but produces no key is invisible from every
 * other counter (the controller delivered, the queue stayed empty); see
 * kbd_byte(). */
static UINT32 g_diag_key_pushes;
/* Tick at which the last key event was produced. The WM stamps its own side
 * of the keystroke ladder from here, so "the key reached the decoder" and "the
 * key reached the glass" stop being the same claim. */
static UINT32 g_key_push_tick;
static UINT32 g_kbd_swallow_log;

/* 两条独立的证据都能说明键盘是活的：0xEE 探测被回答，或者解码器真的产出了一个
 * 键。阶梯预算的本意只是「没有键盘的机器不要整场会话反复重试」，而一台能应答、
 * 能打字的键盘不是那种机器，所以预算按「一次卡死」而不是「一次开机」计。
 *
 * 只在探测里归还预算是不够的，这也是现场「用久了键盘彻底不来」的根因：真实按键
 * 恢复键盘时，静默计数在同一遍轮询里先被清零，看门狗因此再也不会走到 0xEE 探测，
 * `g_kbd_ladder_used` 就一直挂着 1。后果有两条：每次卡死都永久吃掉一级阶梯（三次
 * 之后深阶梯耗尽，只剩 18000 tick 的慢速重挂，从屏幕看就是「键盘再也不会回来，
 * 只能重启」）；同时 poll 路径里那条「0xF4 没被确认就重发」的修复被 `ladder_used`
 * 挡住，掩盖灯整场不再亮。
 *
 * 重置 `g_kbd_next_retry`：那个长间隔是「阶梯已耗尽」的判决，不是对一台刚说过话
 * 的键盘的速率限制；下一段静默窗口结束后应当能立刻重新爬阶梯。 */
static void kbd_budget_refund(const char *why) {
  if (g_kbd_ladder_used == 0u && g_kbd_gaveup == 0u) {
    return;
  }
  g_kbd_ladder_used = 0u;
  g_kbd_gaveup = 0u;
  g_kbd_repairs = 0u;
  g_kbd_resets = 0u;
  g_kbd_reinits = 0u;
  g_kbd_next_retry = 0u;
  kputs("[PS2] keyboard ");
  kputs(why);
  kputs("; repair budget restored\n");
}

static void push_key(UINT32 key) {
  UINT8 mods = (UINT8)((g_shift ? ND_MOD_SHIFT : 0u) |
                       (g_ctrl ? ND_MOD_CTRL : 0u) |
                       (g_alt ? ND_MOD_ALT : 0u));

  g_diag_key_pushes++;
  g_key_push_tick = (UINT32)sched_ticks();
  /* 一个解码出来的键就是键盘活着且正在送字节的硬证据，和 0xEE 的回答等价；
   * 只在探测里归还预算会让真实按键恢复后的会话继续背着已花掉的阶梯。
   * 阶梯没动过时这次调用立即返回，所以每个键都不会多打一行日志。 */
  kbd_budget_refund("delivered a key");
  nd_input_feed_key(ND_INPUT_SRC_PS2_KBD, key, mods);
}

/* Read by the WM's keystroke ladder; defined here so the static stays private. */
UINT32 nd_input_key_tick(void) { return g_key_push_tick; }

static void key_down(UINT8 code) {
  char ch;

  /* Unicode codepoint entry owns the keyboard while it is active. */
  if (g_uni_mode != 0) {
    UINT32 v = 0;

    if (code == 0x01) { /* Esc cancels */
      g_uni_mode = 0;
      g_uni_digits = 0;
      return;
    }
    if (code == 0x0E) { /* Backspace drops the last hex digit */
      if (g_uni_digits > 0u) {
        g_uni_digits--;
        g_uni_cp >>= 4;
      }
      return;
    }
    if (code == 0x1C || code == 0x39) { /* Enter or Space commits */
      if (g_uni_digits > 0u && g_uni_cp <= 0x10FFFFu &&
          !(g_uni_cp >= 0xD800u && g_uni_cp <= 0xDFFFu)) {
        push_key(g_uni_cp);
      }
      g_uni_mode = 0;
      g_uni_digits = 0;
      return;
    }
    ch = g_keymap[code];
    if (ch >= '0' && ch <= '9') {
      v = (UINT32)(ch - '0');
    } else if (ch >= 'a' && ch <= 'f') {
      v = (UINT32)(ch - 'a' + 10);
    } else if (ch >= 'A' && ch <= 'F') {
      v = (UINT32)(ch - 'A' + 10);
    } else {
      return;
    }
    if (g_uni_digits < 6u) {
      g_uni_cp = (g_uni_cp << 4) | v;
      g_uni_digits++;
    }
    return;
  }
  if (g_ctrl != 0 && g_shift != 0 && code == 0x16) { /* Ctrl+Shift+U */
    g_uni_mode = 1;
    g_uni_cp = 0;
    g_uni_digits = 0;
    return;
  }

  switch (code) {
  case 0x2A:
  case 0x36:
    g_shift = 1;
    return;
  case 0x1D:
    g_ctrl = 1;
    return;
  case 0x38:
    g_alt = 1;
    return;
  case 0x3A:
    g_caps = !g_caps;
    /* The lamp follows the lock, and only a command can move it: the 8042
     * exposes no LED register, the keyboard owns its own lamps. Deferred to
     * the poll pass, see kbd_led_flush(). */
    g_led_pending = 1u;
    return;
  case 0x45:
    g_num = !g_num;
    g_led_pending = 1u;
    return;
  case 0x46:
    /* Scroll Lock: nothing in this system scrolls to a lock, but the make
     * code must not fall through to a keymap lookup that finds nothing and
     * then logs the byte as swallowed. */
    return;
  case 0x01:
    push_key(ND_KEY_ESC);
    return;
  case 0x0E:
    push_key(ND_KEY_BACK);
    return;
  case 0x0F:
    push_key(ND_KEY_TAB);
    return;
  case 0x1C:
    push_key(ND_KEY_ENTER);
    return;
  /* The function row: make codes 0x3B..0x44 are F1..F10, and F11/F12 sit at
   * 0x57/0x58 on the numeric pad's tail. Only F5 used to be here; the rest
   * fell through to the "unmapped make code" branch and were swallowed, so
   * nothing above the browser's F5 could ever be bound - Alt+F4 among them. */
  case 0x3B: push_key(ND_KEY_F1);  return;
  case 0x3C: push_key(ND_KEY_F2);  return;
  case 0x3D: push_key(ND_KEY_F3);  return;
  case 0x3E: push_key(ND_KEY_F4);  return;
  case 0x3F: push_key(ND_KEY_F5);  return;
  case 0x40: push_key(ND_KEY_F6);  return;
  case 0x41: push_key(ND_KEY_F7);  return;
  case 0x42: push_key(ND_KEY_F8);  return;
  case 0x43: push_key(ND_KEY_F9);  return;
  case 0x44: push_key(ND_KEY_F10); return;
  case 0x57: push_key(ND_KEY_F11); return;
  case 0x58: push_key(ND_KEY_F12); return;
  default:
    break;
  }

  if (g_extended != 0) {
    switch (code) {
    case 0x48:
      push_key(ND_KEY_UP);
      break;
    case 0x50:
      push_key(ND_KEY_DOWN);
      break;
    case 0x4B:
      push_key(ND_KEY_LEFT);
      break;
    case 0x4D:
      push_key(ND_KEY_RIGHT);
      break;
    case 0x53:
      push_key(ND_KEY_DELETE);
      break;
    case 0x47:
      push_key(ND_KEY_HOME);
      break;
    case 0x4F:
      push_key(ND_KEY_END);
      break;
    case 0x49:
      push_key(ND_KEY_PGUP);
      break;
    case 0x51:
      push_key(ND_KEY_PGDN);
      break;
    case 0x1C:
      push_key(ND_KEY_ENTER);
      break;
    default:
      break;
    }
    return;
  }

  /* Numeric keypad. Set 1 sends 0x47..0x53 for the pad *without* the 0xE0
   * prefix, which is what makes it distinguishable from the arrow cluster that
   * reuses the same bytes extended. Every one of these codes used to reach the
   * g_keymap lookup below, find nothing there, and be dropped: a desk keyboard
   * with NumLock lit typed no digits at all from the pad, and with it unlit the
   * labelled Home/End/PgUp/PgDn/arrows were dead too. NumLock picks which set
   * of labels is in force, the way the key says. */
  if (code >= 0x47u && code <= 0x53u) {
    static const char pad_digits[13] = {
        '7', '8', '9', '-', '4', '5', '6', '+', '1', '2', '3', '0', '.',
    };

    if (g_num != 0) {
      push_key((UINT32)(UINT8)pad_digits[code - 0x47u]);
      return;
    }
    switch (code) {
    case 0x47: push_key(ND_KEY_HOME);   break; /* KP7 */
    case 0x48: push_key(ND_KEY_UP);     break; /* KP8 */
    case 0x49: push_key(ND_KEY_PGUP);   break; /* KP9 */
    case 0x4B: push_key(ND_KEY_LEFT);   break; /* KP4 */
    case 0x4D: push_key(ND_KEY_RIGHT);  break; /* KP6 */
    case 0x4F: push_key(ND_KEY_END);    break; /* KP1 */
    case 0x50: push_key(ND_KEY_DOWN);   break; /* KP2 */
    case 0x51: push_key(ND_KEY_PGDN);   break; /* KP3 */
    case 0x53: push_key(ND_KEY_DELETE); break; /* KP. */
    default:
      /* KP5, KP- and KP+ have no second label; the one Insert would need is
       * not a key this system has. */
      break;
    }
    return;
  }

  ch = g_shift ? g_keymap_shift[code] : g_keymap[code];
  if (ch == 0) {
    return;
  }
  if (g_caps != 0 && ch >= 'a' && ch <= 'z') {
    ch = (char)(ch - 'a' + 'A');
  } else if (g_caps != 0 && ch >= 'A' && ch <= 'Z') {
    ch = (char)(ch - 'A' + 'a');
  }
  push_key((UINT32)(UINT8)ch);
}

static void key_up(UINT8 code) {
  if (code == 0x2A || code == 0x36) {
    g_shift = 0;
  } else if (code == 0x1D) {
    g_ctrl = 0;
  } else if (code == 0x38) {
    g_alt = 0;
  } else if (code == 0xE0) {
    g_extended = 0;
  }
}

static void kbd_byte(UINT8 b) {
  UINT32 before = g_diag_key_pushes;
  UINT8  was_extended = g_extended;
  int    typematic = 0;

  if (b == 0xE0) {
    g_extended = 1;
    return;
  }
  /* The five bytes that follow the E1 belong to the same Pause keystroke; see
   * g_pause_seq. Matching them one by one means a truncated sequence (a byte
   * lost on the wire) leaves the decoder at the next real keystroke instead of
   * swallowing it. */
  if (g_pause_at != 0u) {
    if (b == g_pause_seq[g_pause_at - 1u]) {
      g_pause_at++;
      if (g_pause_at > sizeof(g_pause_seq)) {
        g_pause_at = 0u;
      }
      return;
    }
    g_pause_at = 0u;
  }
  if (b == 0xE1) {
    g_pause_at = 1u;
    g_extended = 0u;
    return;
  }
  /* Global stop-screen hotkeys see raw scancodes: Shift/Alt/Ctrl never
   * become key events in key_down(), so they must be observed here. */
  if ((b & 0x80u) != 0u) {
    UINT8 sc = (UINT8)(b & 0x7Fu);

    bsod_key_hook(sc, 0);
    key_up(sc);
    if (g_ps2_make_held && sc == g_ps2_make_code &&
        was_extended == g_ps2_make_ext) {
      g_ps2_make_held = 0;
      nd_input_feed_key_up(ND_INPUT_SRC_PS2_KBD, 0u);
    }
    /* A break byte closes whatever key the 0xE0 prefix introduced, so the
     * prefix state ends here as well. Only the make path used to clear it:
     * the release of an arrow/Home/End/Delete key (E0 48 then E0 C8) left
     * `g_extended` set, the next ordinary keystroke took the extended
     * branch, matched none of the arrow codes and was dropped - every
     * arrow press silently ate the character typed after it. */
    if (was_extended != 0u) {
      g_extended = 0;
    }
  } else {
    int modifier = (b == 0x2A || b == 0x36 || b == 0x1D || b == 0x38);

    bsod_key_hook(b, 1);
    /* Hardware typematic repeats send the same make code again while the key
     * is still down. Ignore those bytes: the software repeat tick applies
     * the user's configured repeat delay uniformly, including on USB HID
     * keyboards that never send typematic reports at all. */
    if (!(g_ps2_make_held && b == g_ps2_make_code &&
          was_extended == g_ps2_make_ext)) {
      if (!modifier) {
        g_ps2_make_held = 1;
        g_ps2_make_code = b;
        g_ps2_make_ext = was_extended;
      }
      key_down(b);
    } else {
      typematic = 1;
    }
    g_extended = 0;
  }
  /* A byte the decoder swallowed is the one case a "dead keyboard" report
   * cannot be answered from the outside: the controller is delivering, the
   * queue never sees a key, and neither counter moves. Report a printable
   * make code that produced nothing (modifier and unmapped codes are
   * legitimately silent) with the state that ate it, for the first few only -
   * a whole keyboard of these would bury the console. */
  if (!typematic && g_diag_key_pushes == before && (b & 0x80u) == 0u &&
      (g_keymap[b] != 0 || g_keymap_shift[b] != 0) &&
      g_kbd_swallow_log < 24u) {
    g_kbd_swallow_log++;
    kputs("[KBD] byte ");
    kputs_hex((UINT64)b);
    kputs(" made no key ext=");
    ps2_dec((UINT32)was_extended);
    kputs(" shift=");
    ps2_dec((UINT32)g_shift);
    kputs(" ctrl=");
    ps2_dec((UINT32)g_ctrl);
    kputs(" alt=");
    ps2_dec((UINT32)g_alt);
    kputs(" caps=");
    ps2_dec((UINT32)g_caps);
    kputs(" uni=");
    ps2_dec((UINT32)g_uni_mode);
    kputs("\n");
  }
}

/* A packet is exactly three bytes with bit 3 set on the first. A partial
 * packet that cannot complete means bytes were lost on the way, so drop it
 * and wait for a real start byte instead of slicing the stream blindly:
 * a shifted stream turns the next packet's start byte into a data byte and
 * movement into garbage. */
static void mouse_resync(const char *why) {
  g_mouse_bytes = 0;
  g_mouse_stall = 0;
  g_mouse_resync++;
  g_diag_pkt_bad++;
  if (g_mouse_resync == 1u) {
    kputs("[PS2] mouse: packet resync (");
    kputs(why);
    kputs("), bytes dropped by the ring: ");
    ps2_dec(g_raw_dropped);
    kputs("\n");
  }
}

static void mouse_byte(UINT8 b) {
  /* Decode PS/2 packets even when an absolute pointer is also present.
   * Dropping them here used to lose the pointer completely on machines that
   * expose the VMware backdoor port (QEMU's vmport, enabled by default on
   * pc/q35): the absolute device reports nothing for a PS/2-only setup, so
   * neither source moved the cursor. Coexistence is the arbiter's job - a
   * frame with an absolute report discards relative samples, a frame without
   * one commits them. */
  if (g_mouse_bytes == 0u && (b & 0x08u) == 0u) {
    mouse_resync("stray byte"); /* out of sync: wait for a packet start */
    return;
  }
  g_mouse_stall = 0u; /* progress: this packet is not stalled */
  g_mouse_packet[g_mouse_bytes++] = b;
  if (g_mouse_bytes < g_mouse_pkt_len) {
    return;
  }
  g_mouse_bytes = 0;
  g_diag_pkt_ok++;
  {
    UINT8  flags = g_mouse_packet[0];
    UINT8  buttons = (UINT8)(flags & 0x07u);
    INT32  dx = (INT32)g_mouse_packet[1];
    INT32  dy = (INT32)g_mouse_packet[2];

    if ((flags & 0x10u) != 0u) {
      dx -= 256; /* sign bit lives in the flags byte */
    }
    if ((flags & 0x20u) != 0u) {
      dy -= 256;
    }
    /* Overflow bits say the real motion exceeded the 8-bit field: the count
     * is lost, the button state is not, so report buttons without movement
     * rather than feeding a bogus delta. */
    if ((flags & 0xC0u) != 0u) {
      dx = 0;
      dy = 0;
    }
    /* PS/2 counts Y upward; the shared feed counts it downward. */
    /* A delta this large is never a hand movement: it is either an overflow
     * the flags did not mark or a packet that started mid-stream. Log the
     * three bytes so a desync can be recognised instead of guessed at. */
    if (dx > 60 || dx < -60 || dy > 60 || dy < -60) {
      kputs("[NDJ] jump ");
      ps2_dec((UINT32)(INT32)dx);
      kputs(",");
      ps2_dec((UINT32)(INT32)dy);
      kputs(" raw=");
      kputs_hex((UINT64)g_mouse_packet[0]);
      kputs(" ");
      kputs_hex((UINT64)g_mouse_packet[1]);
      kputs(" ");
      kputs_hex((UINT64)g_mouse_packet[2]);
      kputs(" len=");
      ps2_dec(g_mouse_pkt_len);
      kputs("\n");
    }
    nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, dx, -dy, buttons, 0);
    if (g_mouse_pkt_len == 4u) {
      /* The wheel lives in the low nibble of the fourth byte, in two's
       * complement: 0x01 is one notch away from the user. */
      INT32 z = (INT32)(g_mouse_packet[3] & 0x0Fu);

      if ((z & 0x08) != 0) {
        z -= 16;
      }
      if (z != 0) {
        nd_input_feed_wheel(ND_INPUT_SRC_PS2_MOUSE, z);
      }
    }
  }
}

static void vm_mouse_poll(void) {
  UINT32 guard = 32;
  nd_surface_t *cv = nd_canvas();
  const nd_display_t *d = nd_display();
  INT32 w = (cv && cv->w > 0) ? cv->w
                              : (d && d->available ? (INT32)d->width : 1024);
  INT32 h = (cv && cv->h > 0) ? cv->h
                              : (d && d->available ? (INT32)d->height : 768);
  /* Do not fight the relative device in the same frame. A stale absolute
   * report (in a VM that is often the top-left corner) would otherwise
   * cancel the PS/2 movement just collected. The gate is per frame, not
   * sticky: when the PS/2 mouse goes quiet the absolute pointer works
   * again, and the arbiter still de-duplicates the two sources. */
  if (g_src_moves[ND_INPUT_SRC_PS2_MOUSE].count != 0u) {
    return;
  }
  while (g_absolute_mouse && guard-- != 0) {
    vm_mouse_regs_t r = vm_mouse_call(40, 0);
    UINT8 buttons;
    INT32 x, y;
    if ((r.a >> 16) != 0) {
      (void)vm_mouse_call(41, 0xF5);
      g_absolute_mouse = 0;
      g_mouse_bytes = 0;
      kputs("[ND] WARN absolute pointer queue error; using PS/2\n");
      return;
    }
    if ((r.a & 0xFFFFu) < 4) return;
    r = vm_mouse_call(39, 4);
    buttons = (UINT8)(((r.a & 0x20u) ? 1u : 0u) |
                      ((r.a & 0x10u) ? 2u : 0u) |
                      ((r.a & 0x08u) ? 4u : 0u));
    if ((r.a & 0x10000u) != 0) {
      /* VMware's relative-fallback report: a delta, not a position. */
      nd_input_feed_mouse_src(ND_INPUT_SRC_VMWARE, (INT32)r.b, -(INT32)r.c,
                              buttons, 0);
      continue;
    }
    x = (INT32)(((UINT64)(r.b & 0xFFFFu) * (w - 1) + 32767) / 65535);
    y = (INT32)(((UINT64)(r.c & 0xFFFFu) * (h - 1) + 32767) / 65535);
    /* A virtual machine with no focused window keeps answering (0,0).
     * Accepting that as a real position teleports the pointer to the
     * corner the moment the relative mouse goes quiet. Once the pointer
     * is already near the corner, (0,0) is a legitimate position again.
     *
     * The button mask must not enter this decision. A click is exactly when
     * the virtual machine answers (0,0) again - QEMU has no host pointer to
     * report, so the button event carries the corner - and gating the check
     * on "no button held" let every press teleport the cursor to (0,0). A
     * shell that acts on the release (dock icons, buttons, checkboxes) then
     * saw the release arrive half a screen away from the press and did
     * nothing, which reads as "clicking the dock icon does nothing". */
    if (x == 0 && y == 0 && (g_mx > 8 || g_my > 8)) {
      /* The position is not real, the buttons still are. In this setup the
       * virtual machine answers (0,0) for every pointer report - there is no
       * host pointer - and QEMU's PS/2 device here delivers no button bytes
       * of its own, so this report is the only carrier of the press and the
       * release. Dropping it whole is what made the dock icons dead; taking
       * its position is what teleported the pointer to the corner on every
       * click. Forward the edges, discard the position. */
      nd_input_feed_mouse_src(ND_INPUT_SRC_VMWARE, 0, 0, buttons, 1);
      continue;
    }
    nd_input_feed_mouse_src(ND_INPUT_SRC_VMWARE, x - g_mx, y - g_my, buttons,
                            1);
  }
}

/* Commit one movement sample. This is the old feed body unchanged, so a
 * frame with a single active source produces exactly the same events. */
static void nd_commit_move(INT32 dx, INT32 dy) {
  INT32 w = 1024;
  INT32 h = 768;
  nd_surface_t *cv = nd_canvas();
  const nd_display_t *d = nd_display();
  nd_event_t ev;

  if (cv != 0 && cv->w > 0 && cv->h > 0) {
    w = cv->w;
    h = cv->h;
  } else if (d != 0 && d->available) {
    w = (INT32)d->width;
    h = (INT32)d->height;
  }
  g_mx += dx;
  g_my += dy; /* dy positive = down */
  if (g_mx < 0) {
    g_mx = 0;
  }
  if (g_my < 0) {
    g_my = 0;
  }
  if (g_mx > w - 1) {
    g_mx = w - 1;
  }
  if (g_my > h - 1) {
    g_my = h - 1;
  }

  memset(&ev, 0, sizeof(ev));
  ev.x = (INT16)g_mx;
  ev.y = (INT16)g_my;
  ev.dx = (INT16)dx;
  ev.dy = (INT16)dy;
  if (dx != 0 || dy != 0) {
    ev.type = ND_EV_MOUSE_MOVE;
    nd_input_push(&ev);
  }
}

/* Fold every movement sample queued for one source into a single commit. A
 * button edge that arrives in the same packet (or later in the same frame)
 * needs the pointer to be at the position that packet produced before the edge
 * is stamped, otherwise the click is delivered where the arrow was one packet
 * ago. Called only by the edge path below; the plain path still lets the
 * arbiter decide at frame end. */
static void nd_flush_src_moves(UINT8 src) {
  nd_src_moves_t *s = &g_src_moves[src];
  UINT32 i;
  INT32  dx = 0;
  INT32  dy = 0;

  for (i = 0; i < s->count; i++) {
    dx += s->move[i].dx;
    dy += s->move[i].dy;
  }
  s->count = 0u;
  if (dx != 0 || dy != 0) {
    INT32 sx = dx;
    INT32 sy = dy;

    nd_inputcfg_move(dx, dy, &sx, &sy);
    if (sx != 0 || sy != 0) {
      nd_commit_move(sx, sy);
    }
  }
}

/* Button edges stay immediate: g_buttons is shared by every source, so a
 * second source reporting the same buttons adds no second edge. */
static void nd_commit_buttons(UINT8 buttons) {
  if ((buttons ^ g_buttons) != 0u) {
    UINT8 changed = (UINT8)(buttons ^ g_buttons);
    UINT8 i;

    for (i = 0; i < 3u; i++) {
      UINT8 mask = (UINT8)(1u << i);
      nd_event_t ev;

      if ((changed & mask) == 0u) {
        continue;
      }
      memset(&ev, 0, sizeof(ev));
      ev.x = (INT16)g_mx;
      ev.y = (INT16)g_my;
      ev.type = ((buttons & mask) != 0u) ? ND_EV_MOUSE_DOWN : ND_EV_MOUSE_UP;
      ev.button = mask;
      nd_input_push(&ev);
    }
    g_buttons = buttons;
  }
}

static UINT32 nd_arb_stamp(void) {
  g_arb_stamp++;
  if (g_arb_stamp == 0u) {
    g_arb_stamp = 1u;
  }
  return g_arb_stamp;
}

void nd_input_feed_mouse_src(UINT8 src, INT32 dx, INT32 dy, UINT8 buttons,
                             int absolute) {
  nd_src_moves_t *s;
  nd_move_sample_t *mv;

  if (src >= ND_INPUT_SRC_COUNT) {
    src = ND_INPUT_SRC_OTHER;
  }
  /* Input settings sit at the hardware boundary: every source reports raw
   * buttons, and the logical mask compared against g_buttons has left/right
   * swapped when the user asked for it. */
  buttons = nd_inputcfg_map_buttons(buttons);
  /* A button edge is an event with a position, and that position must be the
   * one this packet (and the packets before it in this frame) produced. It
   * used to be stamped before the movement was applied, so a press that came
   * with motion carried the coordinates the arrow had one packet ago - up to
   * 127 px on a fast PS/2 device, which is enough to miss the button the user
   * pointed at, and on a drag it put the press on the previous window. Motion
   * is committed here instead of at frame end for exactly this case; the
   * plain path below is unchanged. */
  if ((buttons ^ g_buttons) != 0u) {
    nd_flush_src_moves(src);
    if (dx != 0 || dy != 0) {
      if (absolute != 0) {
        g_absolute_frame = 1;
        g_absolute_src = src;
        nd_commit_move(dx, dy);
      } else {
        INT32 sx = dx;
        INT32 sy = dy;

        nd_inputcfg_move(dx, dy, &sx, &sy);
        if (sx != 0 || sy != 0) {
          nd_commit_move(sx, sy);
        }
      }
    }
    nd_commit_buttons(buttons);
    return;
  }
  s = &g_src_moves[src];
  if (dx == 0 && dy == 0) {
    return;
  }
  if (absolute != 0) {
    /* A position, not a duplicate delta: apply now so sources polled later
     * in this same frame read the real cursor coordinates. */
    s->count = 0u;
    g_absolute_frame = 1;
    g_absolute_src = src;
    nd_commit_move(dx, dy);
    return;
  }
  s->stamp = nd_arb_stamp();
  if (s->count < ND_MOVE_SAMPLES) {
    mv = &s->move[s->count++];
    mv->dx = dx;
    mv->dy = dy;
  } else {
    /* A source outrunning the table folds into the last slot: arbitration
     * bookkeeping must never lose real movement. */
    mv = &s->move[ND_MOVE_SAMPLES - 1u];
    mv->dx += dx;
    mv->dy += dy;
  }
}

void nd_input_feed_mouse(INT32 dx, INT32 dy, UINT8 buttons) {
  nd_input_feed_mouse_src(ND_INPUT_SRC_OTHER, dx, dy, buttons, 0);
}

void nd_input_feed_key(UINT8 src, UINT32 key, UINT8 mods) {
  nd_event_t ev;
  UINT32 i;

  if (src >= ND_INPUT_SRC_COUNT) {
    src = ND_INPUT_SRC_OTHER;
  }
  for (i = 0; i < g_frame_key_count; i++) {
    if (g_frame_keys[i].key != key || g_frame_keys[i].src == src) {
      continue; /* one keyboard repeating a key is not a duplicate source */
    }
    g_frame_dropped_keys++;
    return;
  }
  if (g_frame_key_count < ND_KEY_SAMPLES) {
    g_frame_keys[g_frame_key_count].key = key;
    g_frame_keys[g_frame_key_count].src = src;
    g_frame_key_count++;
  }

  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_KEY;
  ev.key = key;
  ev.x = (INT16)g_mx;
  ev.y = (INT16)g_my;
  ev.mods = mods;
  nd_input_push(&ev);

  /* This press owns the repeat timer until it is released or another key is
   * pressed. Repeats are generated later by nd_input_repeat_tick(). */
  g_rep_active = 1;
  g_rep_key = key;
  g_rep_src = src;
  g_rep_mods = (UINT32)mods;
  g_rep_next_tick = (UINT32)sched_ticks() + nd_inputcfg_repeat_ticks();
}

static int nd_same_key(UINT32 a, UINT32 b) {
  if (a == b) {
    return 1;
  }
  if (a >= 'A' && a <= 'Z') a = a - 'A' + 'a';
  if (b >= 'A' && b <= 'Z') b = b - 'A' + 'a';
  return a == b;
}

void nd_input_feed_key_up(UINT8 src, UINT32 key) {
  if (!g_rep_active) {
    return;
  }
  if (src < ND_INPUT_SRC_COUNT && src != g_rep_src) {
    return;
  }
  if (key != 0u && !nd_same_key(key, g_rep_key)) {
    return;
  }
  g_rep_active = 0;
}

/* Called once per nd_input_poll(), after the hardware sources have been
 * drained. A repeat bypasses nd_input_feed_key() so it never resets its own
 * timer and never collides with the one-event-per-key frame de-duplication. */
static void nd_input_repeat_tick(void) {
  UINT32 now;
  nd_event_t ev;

  if (!g_rep_active) {
    return;
  }
  now = (UINT32)sched_ticks();
  if ((INT32)(now - g_rep_next_tick) < 0) {
    return;
  }
  memset(&ev, 0, sizeof(ev));
  ev.type = ND_EV_KEY;
  ev.key = g_rep_key;
  ev.x = (INT16)g_mx;
  ev.y = (INT16)g_my;
  ev.mods = (UINT8)g_rep_mods;
  nd_input_push(&ev);
  g_rep_next_tick = now + nd_inputcfg_repeat_interval_ticks();
}

/* A frame is one nd_input_poll() call: all in-tree sources feed from there. */
static void nd_arb_frame_begin(void) {
  UINT32 i;

  for (i = 0; i < ND_INPUT_SRC_COUNT; i++) {
    g_src_moves[i].count = 0u;
  }
  g_frame_key_count = 0u;
  g_frame_dropped_moves = 0u;
  g_frame_dropped_keys = 0u;
  g_absolute_frame = 0;
  g_absolute_src = 0xFFFFFFFFu;
}

static void nd_arb_frame_end(void) {
  UINT32 i;
  UINT32 winner = ND_INPUT_SRC_COUNT;
  UINT32 best = 0u;
  UINT32 commits = 0u;
  UINT32 dropped = 0u;
  nd_src_moves_t *s;

  for (i = 0; i < ND_INPUT_SRC_COUNT; i++) {
    s = &g_src_moves[i];
    if (s->count == 0u) {
      continue;
    }
    /* The absolute device already placed the cursor. Skip only that source:
     * a touchpad report must not silence the USB mouse for the whole frame. */
    if (g_absolute_frame != 0 && i == g_absolute_src) {
      continue;
    }
    if (winner == ND_INPUT_SRC_COUNT) {
      winner = i;
      best = s->stamp;
    } else if (s->stamp > best) {
      g_frame_dropped_moves += g_src_moves[winner].count;
      winner = i;
      best = s->stamp;
    } else {
      g_frame_dropped_moves += s->count;
    }
  }

  if (winner != ND_INPUT_SRC_COUNT) {
    s = &g_src_moves[winner];
    commits = s->count;
    for (i = 0; i < s->count; i++) {
      INT32 sx = s->move[i].dx;
      INT32 sy = s->move[i].dy;

      nd_inputcfg_move(s->move[i].dx, s->move[i].dy, &sx, &sy);
      if (sx != 0 || sy != 0) {
        nd_commit_move(sx, sy);
      }
    }
  }
  for (i = 0; i < ND_INPUT_SRC_COUNT; i++) {
    g_src_moves[i].count = 0u;
  }

  g_arb_moves += g_frame_dropped_moves;
  g_arb_keys += g_frame_dropped_keys;
  /* (b) One line per frame that actually carried movement or lost some.
   * Idle frames stay silent, so this is safe to leave enabled forever. */
  dropped = g_frame_dropped_moves;
  if (commits != 0u || dropped != 0u) {
    g_diag_frames++;
    if (nd_diag_show(g_diag_frames)) {
      kputs("[NDN] frame#");
      ps2_dec(g_diag_frames);
      kputs(" winner=");
      kputs(winner != ND_INPUT_SRC_COUNT ? nd_diag_src_name(winner) : "none");
      kputs(" commits=");
      ps2_dec(commits);
      kputs(" dropped=");
      ps2_dec(dropped);
      kputs(" abs=");
      ps2_dec((UINT32)g_absolute_frame);
      kputs(" total_dropped=");
      ps2_dec(g_arb_moves);
      kputs("\n");
    }
  }
}

void nd_input_arbitration_stats(UINT32 *moves, UINT32 *keys) {
  if (moves != 0) {
    *moves = g_arb_moves;
  }
  if (keys != 0) {
    *keys = g_arb_keys;
  }
}

/* One line that says whether any byte reached the decoder at all. A pointer
 * that will not move is either a source that never delivered (aux=0) or a
 * decoder that received and discarded (aux>0, pkts=0), and those are two
 * completely different bugs. */
void nd_input_report(void) {
  UINT32 mice = 0u;
  UINT32 reports = 0u;

  kputs("[INP] ps2 ctl=");
  ps2_dec(g_ps2_ctl);
  kputs(" aux=");
  ps2_dec(g_ps2_aux);
  kputs(" reset=");
  ps2_dec(g_ps2_reset);
  kputs(" id=");
  kputs_hex((UINT64)g_ps2_devid);
  kputs(" cfg=");
  kputs_hex((UINT64)g_ps2_cfg);
  kputs(" irq=");
  ps2_dec(g_ps2_irq);
  kputs("\n");
  kputs("[INP] ps2 aux_bytes=");
  ps2_dec(g_stat_aux);
  kputs(" kbd_bytes=");
  ps2_dec(g_stat_kbd);
  kputs(" kbd_hw=");
  ps2_dec(g_stat_hw_kbd);
  kputs(" kbd_pl=");
  ps2_dec(g_stat_poll_kbd);
  kputs(" kbd_en=");
  ps2_dec(g_ps2_kbd_enable);
  kputs(" kbd_fix=");
  ps2_dec(g_kbd_repairs);
  kputs(" pkts=");
  ps2_dec(g_diag_pkt_ok);
  kputs(" bad=");
  ps2_dec(g_diag_pkt_bad);
  kputs(" moves=");
  ps2_dec(g_arb_moves);
  kputs("\n");
  usb_hid_stats(&mice, &reports);
  kputs("[INP] usb mice=");
  ps2_dec(mice);
  kputs(" reports=");
  ps2_dec(reports);
  kputs(" i2c=");
  ps2_dec((UINT32)(i2c_hid_state() < 0 ? 3u : (UINT32)i2c_hid_state()));
  kputs("\n");
}

/* One line that answers "why is the pointer stuck": where the last position
 * is, what the button mask says, how many bytes the controller handed over,
 * how many of them the ring still holds (tail != head means the drain is not
 * running), and how many events the router popped. A pointer that freezes
 * after a click is indistinguishable from a pointer that never moved until
 * these counters are on the wire.
 *
 * The tuple still suppresses repeats, but a heartbeat now prints the same
 * line every ND_TRACE_HEARTBEAT_TICKS even when nothing moved. Without it a
 * session where the keyboard has gone quiet and a session where the whole
 * shell has stopped ticking look identical on the wire - which is exactly the
 * ambiguity the long-session keyboard reports ran into. `t=` is the sched
 * tick, `src=` splits controller bytes by entry point (hardware IRQ vs
 * poll-time fallback), `irq1=`/`irq12=` are the dispatcher's own counts, and
 * `kb=` carries the watchdog's silence window and what it has spent. */
#define ND_TRACE_HEARTBEAT_TICKS 3000u /* 30 s at 10 ms per tick */

void nd_input_trace(void) {
  static UINT32 last[12];
  static int shown;
  static UINT32 last_emit;
  UINT32 now[12];
  UINT32 i;
  UINT32 tick = (UINT32)sched_ticks();
  irq_info_t irq1;
  irq_info_t irq12;

  now[0] = (UINT32)g_mx;
  now[1] = (UINT32)g_my;
  now[2] = g_buttons;
  now[3] = g_raw_tail;
  now[4] = g_raw_head;
  now[5] = g_raw_dropped;
  now[6] = g_stat_aux;
  now[7] = g_stat_kbd;
  now[8] = g_diag_pkt_ok;
  now[9] = g_diag_pkt_bad;
  now[10] = g_diag_pop;
  now[11] = (UINT32)g_absolute_mouse;
  if (shown != 0) {
    int same = 1;
    for (i = 0u; i < 12u; i++) {
      if (now[i] != last[i]) {
        same = 0;
        break;
      }
    }
    if (same != 0 && (tick - last_emit) < ND_TRACE_HEARTBEAT_TICKS) {
      return;
    }
  }
  for (i = 0u; i < 12u; i++) {
    last[i] = now[i];
  }
  shown = 1;
  last_emit = tick;
  kputs("[NDX] t=");
  ps2_dec(tick);
  kputs(" at ");
  ps2_dec((UINT32)g_mx);
  kputs(",");
  ps2_dec((UINT32)g_my);
  kputs(" btn=");
  ps2_dec(g_buttons);
  kputs(" raw=");
  ps2_dec(g_raw_tail);
  kputs("/");
  ps2_dec(g_raw_head);
  kputs(" dropped=");
  ps2_dec(g_raw_dropped);
  kputs(" aux=");
  ps2_dec(g_stat_aux);
  kputs(" kbd=");
  ps2_dec(g_stat_kbd);
  kputs(" hw=");
  ps2_dec(g_stat_hw_kbd);
  kputs("/");
  ps2_dec(g_stat_hw_aux);
  kputs(" pl=");
  ps2_dec(g_stat_poll_kbd);
  kputs("/");
  ps2_dec(g_stat_poll_aux);
  if (irq_query(1u, &irq1) == 0) {
    kputs(" irq1=");
    ps2_dec((UINT32)irq1.count);
    kputs("/");
    ps2_dec((UINT32)irq1.unhandled);
  }
  if (irq_query(12u, &irq12) == 0) {
    kputs(" irq12=");
    ps2_dec((UINT32)irq12.count);
    kputs("/");
    ps2_dec((UINT32)irq12.unhandled);
  }
  kputs(" pkt=");
  ps2_dec(g_diag_pkt_ok);
  kputs(" bad=");
  ps2_dec(g_diag_pkt_bad);
  kputs(" pop=");
  ps2_dec(g_diag_pop);
  kputs(" abs=");
  ps2_dec((UINT32)g_absolute_mouse);
  kputs(" kb=");
  ps2_dec(g_kbd_silent);
  kputs("/");
  ps2_dec(g_kbd_repairs);
  kputs("/");
  ps2_dec(g_kbd_resets);
  kputs("/");
  ps2_dec(g_kbd_reinits);
  kputs("/");
  ps2_dec((UINT32)g_kbd_gaveup);
  kputs(" ken=");
  ps2_dec(g_ps2_kbd_enable);
  kputs(" flk=");
  ps2_dec(g_kbd_flush_kept); /* keystrokes rescued from a repair's flush */
  kputs(" ib=");
  ps2_dec(g_in_busy); /* current run of write timeouts on the input buffer */
  kputs("/");
  ps2_dec(g_in_busy_total);
  kputs("\n");
}

int nd_input_pointer_missing(void) {
  UINT32 mice = 0u;

  usb_hid_stats(&mice, 0);
  return (g_ps2_reset != 1u && mice == 0u) ? 1 : 0;
}

/* Bring back a keyboard that stopped reporting. Runs once every
 * ND_KBD_SILENT_POLLS passes with no byte at all: an idle keyboard still
 * answers 0xEE, so the echo separates "nobody is typing" from "the device is
 * not scanning" without re-arming on every quiet desktop. The probe is only
 * sent when no *keyboard* byte is waiting, so it cannot swallow a scan code
 * that is already there; a waiting mouse byte is not evidence either way and
 * is parked in the ring while the probe reads the keyboard's answer.
 *
 * The ladder is re-arm, device reset, controller re-init - cheapest first -
 * and each rung reports itself, so a machine that loses its keyboard can be
 * read off the log instead of needing a reboot to find out.
 *
 * Two rules keep the ladder from being spent before it can help. No rung runs
 * before ND_KBD_GRACE_TICKS have passed since input init, so a firmware POST
 * that still owns the controller cannot consume the budget in the first
 * minute of boot; and two rungs are at least ND_KBD_RUNG_GAP_TICKS apart, so
 * the last rung gets time to work before the next one tramples it. Once the
 * deep ladder is spent the watchdog keeps asking with one slow re-arm every
 * ND_KBD_SLOW_TICKS rather than walking away for the rest of the boot - a
 * port an embedded controller re-opens half an hour later then recovers by
 * itself. A keyboard that answers 0xEE again after a rung hands the budget
 * back, so the next wedge in the same session gets the whole ladder. */
/* The ladder only ever speaks when something is wrong, and it speaks in
 * exactly the long sessions where the boot's serial budget is long gone - the
 * state where the sink admits whole lines through the trickle at a crawl. A
 * repair nobody can see on the wire is the situation this ladder exists to
 * end, so its lines take the B-34 urgent path (bounded per boot by the sink
 * itself) instead of queueing behind a trickle. */
static void nd_kbd_watchdog_body(void);

static void nd_kbd_watchdog(void) {
  int marked = serial_urgent_begin();

  nd_kbd_watchdog_body();
  if (marked != 0) {
    serial_urgent_end();
  }
}

static void nd_kbd_watchdog_body(void) {
  UINT64 flags;
  UINT64 now;
  int    state;
  UINT8  status;

  if (g_ps2_ctl != 1u) {
    return;
  }
  if (g_kbd_silent < ND_KBD_SILENT_POLLS) {
    return;
  }
  flags = irq_save();
  status = io_in8(PS2_STATUS);
  /* Only a *keyboard* byte waiting proves the keyboard is alive. The pointer
   * shares the output buffer, and clearing the aux bit's absence here used to
   * hand a dead keyboard a free pass: with a hand on the mouse one mouse byte
   * is nearly always waiting, the window restarted before the probe could run,
   * and the ladder never climbed. */
  if ((status & PS2_ST_OUT_FULL) != 0u && (status & PS2_ST_ERR) == 0u &&
      (status & PS2_ST_AUX) == 0u) {
    g_kbd_silent = 0u;
    irq_restore(flags);
    return;
  }
  g_kbd_silent = 0u;
  now = sched_ticks();
  if (now < g_kbd_next_retry) {
    irq_restore(flags);
    return; /* still in the post-init grace or in the gap between two rungs */
  }
  state = ps2_kbd_alive();
  if (state == ND_KBD_ALIVE) {
    kbd_budget_refund("answered again");
    irq_restore(flags);
    return;
  }
  g_kbd_ladder_used = 1u;
  /* A stuck input buffer means the question never reached the device, so the
   * keyboard is unproven rather than dead: skip straight to the controller,
   * which is the half that is actually wedged. */
  if (state == ND_KBD_DEAD && g_kbd_repairs < ND_KBD_REPAIR_MAX) {
    g_kbd_repairs++;
    g_kbd_next_retry = now + ND_KBD_RUNG_GAP_TICKS;
    kputs("[PS2] keyboard silent (0xEE unanswered), re-arm #");
    ps2_dec(g_kbd_repairs);
    kputs("\n");
    g_ps2_kbd_enable = (UINT8)(ps2_kbd_arm("keyboard re-arm") != 0 ? 1u : 2u);
    ps2_flush_keep(1); /* keep anything typed while the rung ran */
    irq_restore(flags);
    return;
  }
  if (state == ND_KBD_DEAD && g_kbd_resets < ND_KBD_RESET_MAX) {
    g_kbd_resets++;
    g_kbd_next_retry = now + ND_KBD_RUNG_GAP_TICKS;
    kputs("[PS2] keyboard still silent after ");
    ps2_dec(g_kbd_repairs);
    kputs(" re-arms, resetting the device\n");
    (void)ps2_kbd_reset();
    g_ps2_kbd_enable =
        (UINT8)(ps2_kbd_arm("re-arm after device reset") != 0 ? 1u : 2u);
    ps2_flush_keep(1);
    irq_restore(flags);
    return;
  }
  if (g_kbd_reinits < ND_KBD_REINIT_MAX) {
    g_kbd_reinits++;
    g_kbd_next_retry = now + ND_KBD_RUNG_GAP_TICKS;
    kputs("[PS2] keyboard silent after re-arms and a reset, re-initialising "
          "the controller\n");
    (void)ps2_kbd_reinit();
    g_ps2_kbd_enable =
        (UINT8)(ps2_kbd_arm("re-arm after controller re-init") != 0 ? 1u : 2u);
    ps2_flush_keep(1);
    irq_restore(flags);
    return;
  }
  if (g_kbd_gaveup == 0u) {
    g_kbd_gaveup = 1u;
    /* The last rung was a controller re-init; give it the slow interval to
     * work before touching the port again. */
    g_kbd_next_retry = now + ND_KBD_SLOW_TICKS;
    kputs("[PS2] keyboard: deep ladder spent (");
    ps2_dec(g_kbd_repairs);
    kputs(" re-arms, ");
    ps2_dec(g_kbd_resets);
    kputs(" resets, ");
    ps2_dec(g_kbd_reinits);
    kputs(" controller re-inits); slow re-arm every ");
    ps2_dec(ND_KBD_SLOW_TICKS / 100u);
    kputs(" s from now on\n");
    irq_restore(flags);
    return;
  }
  g_kbd_slow_retries++;
  kputs("[PS2] keyboard still silent, slow re-arm #");
  ps2_dec(g_kbd_slow_retries);
  kputs("\n");
  g_ps2_kbd_enable = (UINT8)(ps2_kbd_arm("slow re-arm") != 0 ? 1u : 2u);
  ps2_flush_keep(1);
  g_kbd_next_retry = now + ND_KBD_SLOW_TICKS;
  irq_restore(flags);
}

/* Copy and release each raw slot with interrupts briefly masked, then
 * restore them before decoding or publishing higher-level events. This keeps
 * the IRQ producer's critical path independent of keyboard/mouse handling. */
void nd_input_poll(void) {
  UINT32 guard = ND_SCAN_LIMIT;
  UINT32 drained = 0u;
  UINT32 kbd_bytes = 0u;
  UINT32 aux_bytes = 0u;
  UINT32 pkt_before = g_diag_pkt_ok;
  UINT32 bad_before = g_diag_pkt_bad;

  nd_arb_frame_begin();
  /* Drain the controller here as well as in the IRQ handler. On a laptop
   * whose touchpad sits behind the embedded controller, bytes can arrive
   * without IRQ12 ever being raised (the line is shared with the EC and
   * nothing routes it to the IOAPIC), which left the pointer frozen while
   * the keyboard - IRQ1 - kept working. This is the same drain the handler
   * does, serialised against it by masking interrupts. */
  {
    UINT64 poll_flags = irq_save();
    ps2_drain(1);
    irq_restore(poll_flags);
  }
  while (guard-- > 0) {
    UINT64 saved = irq_save();
    UINT8 data;
    UINT8 aux;
    UINT8 gap;

    if (g_raw_tail == g_raw_head) {
      irq_restore(saved);
      break;
    }
    data = g_raw[g_raw_tail].data;
    aux = g_raw[g_raw_tail].aux;
    gap = g_raw[g_raw_tail].gap;
    g_raw_tail = (g_raw_tail + 1u) % ND_RAW_QUEUE;
    drained++;
    irq_restore(saved);
    if (gap != 0u) {
      /* A byte vanished before this one (ring full, parity or controller
       * timeout), so both byte runs are broken at this point. */
      if (g_mouse_bytes != 0u) {
        mouse_resync("byte gap");
      }
      g_extended = 0;
    }
    if ((g_irq_logged & (aux ? 2u : 1u)) == 0u) {
      g_irq_logged |= aux ? 2u : 1u;
      kputs(aux ? "[ND] mouse byte from IRQ queue\n"
                 : "[ND] keyboard byte from IRQ queue\n");
    }
    if (aux != 0u) {
      aux_bytes++;
      g_stat_aux++;
      mouse_byte(data);
    } else {
      kbd_bytes++;
      g_stat_kbd++;
      kbd_byte(data);
    }
  }
  /* A lock key pressed in the IRQ handler only left a flag: the lamps are set
   * here, outside interrupt context, because the command's two answers share
   * the output buffer with the keystroke stream. */
  kbd_led_flush();
  /* A packet with no progress across two passes lost bytes before the rest
   * of it could arrive: the bytes of one packet are sent back to back, so
   * they would have been in the ring by the next pass. Drop the partial
   * packet rather than let the next packet's start byte land in a data
   * slot. */
  if (g_mouse_bytes == 0u) {
    g_mouse_stall = 0u;
  } else if (g_mouse_stall >= PS2_PKT_STALLS) {
    mouse_resync("stalled packet");
  } else {
    g_mouse_stall++;
  }
  /* A keyboard byte resets the silence counter; the watchdog then only fires
   * on a keyboard that has genuinely stopped delivering. A keyboard that was
   * quiet for long and then spoke is the one line worth having: "kbd=N" alone
   * cannot show whether the keys in between were lost or never pressed. */
  if (kbd_bytes != 0u) {
    if (g_kbd_silent >= ND_KBD_WAKE_POLLS) {
      /* Same reason as the ladder: this is the line that says the repair (or
       * the user) brought the keyboard back, and it lands long after the boot
       * budget is gone. */
      int marked = serial_urgent_begin();

      kputs("[KBD] first byte after ");
      ps2_dec(g_kbd_silent);
      kputs(" idle polls, kbd=");
      ps2_dec(g_stat_kbd);
      kputs(" push=");
      ps2_dec(g_diag_key_pushes);
      kputs("\n");
      if (marked != 0) {
        serial_urgent_end();
      }
    }
    g_kbd_silent = 0u;
  } else if (g_ps2_ctl == 1u) {
    g_kbd_silent++;
  }
  nd_kbd_watchdog();
  /* (a) Bytes that reached the decoder and what they became. kbd=N without a
   * matching (c) pop line means the decoder is fine and the queue side is
   * not; aux=N with pkts=0 means a packet never completed. */
  if (drained != 0u) {
    g_diag_polls++;
    if (nd_diag_show(g_diag_polls)) {
      kputs("[NDI] poll#");
      ps2_dec(g_diag_polls);
      kputs(" drained=");
      ps2_dec(drained);
      kputs(" kbd=");
      ps2_dec(kbd_bytes);
      kputs(" aux=");
      ps2_dec(aux_bytes);
      kputs(" pkts=");
      ps2_dec(g_diag_pkt_ok - pkt_before);
      kputs(" bad=");
      ps2_dec(g_diag_pkt_bad - bad_before);
      kputs(" abs=");
      ps2_dec((UINT32)g_absolute_mouse);
      kputs(" ring_dropped=");
      ps2_dec(g_raw_dropped);
      kputs("\n");
    }
  }
  vm_mouse_poll();
  /* Commit PS/2 first. USB enumeration or an I2C-HID transfer can take far
   * longer than one tick on real hardware; if that happens the PS/2 pointer
   * must already have moved instead of waiting behind it. */
  nd_arb_frame_end();
  nd_arb_frame_begin();
  usb_hid_poll();    /* collect USB keyboard/mouse reports, if any */
  i2c_hid_poll();    /* the laptop touchpad behind the PCH's I2C block */
  nd_arb_frame_end(); /* one cursor move per source: arbitrate the frame */
  nd_input_repeat_tick();
}
/* Self test for the one thing a mouse-only host cannot prove from outside:
 * an IntelliMouse packet carries wheel notches in the low nibble of its
 * fourth byte. Feeds two synthetic packets straight into the decoder so the
 * handshake has a checked counterpart - QEMU's emulated mouse answers the
 * magic but its monitor cannot inject a wheel notch.
 *
 * The second half is the position the notch is aimed with. A wheel event used
 * to be queued with a zeroed struct, so the WM hit tested (0,0) and delivered
 * every notch to the desktop: no client could be scrolled. Move the cursor
 * first, then require both notches to carry that position. */
void nd_input_selftest_ps2(void) {
  nd_event_t ev;
  UINT8  saved_len = g_mouse_pkt_len;
  UINT8  saved_bytes = g_mouse_bytes;
  UINT8  saved_buttons = g_buttons;
  INT32  notches[4];
  INT16  pos_x[4];
  INT16  pos_y[4];
  UINT32 wheels = 0;
  UINT32 guard = 12u;
  INT32  want_x = 0;
  INT32  want_y = 0;
  UINT32 i;

  /* Put the pointer somewhere recognisable: a notch at (32,24) is a position
   * the old zero stamping cannot fake. */
  nd_input_feed_mouse_src(ND_INPUT_SRC_PS2_MOUSE, 32, 24, g_buttons, 0);
  nd_flush_src_moves(ND_INPUT_SRC_PS2_MOUSE);
  nd_input_mouse(&want_x, &want_y, 0);

  g_mouse_pkt_len = 4u;
  g_mouse_bytes = 0u;
  /* +1 notch, then -1 notch (0x0F is minus one in the 4-bit field). */
  mouse_byte(0x09u); mouse_byte(0x00u); mouse_byte(0x00u); mouse_byte(0x01u);
  mouse_byte(0x09u); mouse_byte(0x00u); mouse_byte(0x00u); mouse_byte(0x0Fu);
  while (guard-- != 0u && nd_input_pop(&ev) != 0) {
    if (ev.type == ND_EV_WHEEL && wheels < 4u) {
      notches[wheels] = (INT32)ev.dy;
      pos_x[wheels] = ev.x;
      pos_y[wheels] = ev.y;
      wheels++;
    }
  }
  g_mouse_pkt_len = saved_len;
  g_mouse_bytes = saved_bytes;
  g_buttons = saved_buttons;
  while (nd_input_pop(&ev) != 0) { /* drop the synthetic clicks */ }
  kputs("[PS2] wheel selftest: ");
  if (wheels == 2u && notches[0] == 1 && notches[1] == -1) {
    kputs("2 notches decoded (+1,-1)");
  } else {
    kputs("FAIL, decoded ");
    ps2_dec(wheels);
    kputs(" notches");
  }
  /* Both notches must sit at the cursor, not at the origin. */
  if (wheels == 0u || want_x == 0 || want_y == 0) {
    kputs(" FAIL, cursor at (");
    ps2_dec((UINT32)want_x);
    kputs(",");
    ps2_dec((UINT32)want_y);
    kputs(")\n");
    return;
  }
  for (i = 0; i < wheels; i++) {
    if ((INT32)pos_x[i] != want_x || (INT32)pos_y[i] != want_y) {
      kputs(" FAIL, notch ");
      ps2_dec(i);
      kputs(" aimed at (");
      ps2_dec((UINT32)(UINT16)pos_x[i]);
      kputs(",");
      ps2_dec((UINT32)(UINT16)pos_y[i]);
      kputs(")\n");
      return;
    }
  }
  kputs(" aimed at (");
  ps2_dec((UINT32)want_x);
  kputs(",");
  ps2_dec((UINT32)want_y);
  kputs(")\n");
}
