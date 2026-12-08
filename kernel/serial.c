/**
 * Novus OS - 16550 UART serial driver (COM1 @ 115200 baud, 8N1).
 */

#include "serial.h"
#include "cpu.h"
#include "irq.h"

#define COM1 0x3F8

#define REG_DATA        0 /* transmit/receive buffer          */
#define REG_INT_ENABLE  1 /* interrupt enable                 */
#define REG_FIFO_CTRL   2 /* FIFO control                     */
#define REG_LINE_CTRL   3 /* line control (DLAB = bit 7)      */
#define REG_MODEM_CTRL  4 /* modem control                    */
#define REG_LINE_STATUS 5 /* line status                      */

#define LSR_THRE 0x20 /* line status: transmit holding reg. empty */
#define SERIAL_QUEUE 1024u

/* B-19: one polling character on this laptop costs 0.76 ms, and that is the
 * whole reason a cold boot took 27 s to the first frame: the log is about
 * 30 KiB of text, so the console was charging roughly 25 s of it. The cost
 * is not the 115200 baud rate - a bit time is 8.7 us - it is the port access
 * itself, which the platform's firmware traps into system management mode.
 * So the port is measured once at init; when a single access costs more than
 * a real UART ever would, the console steps aside and the other sinks (the
 * RAM ring, the NVMe log, the screen) carry the log at full speed. */
static int    g_serial_quiet;
static UINT64 g_io_cost;
static UINT64 g_line_cost; /* B-23: whole-character cost, transmitter wait included */
static UINT64 g_spent;     /* B-25: cycles spent waiting inside the sink */
static UINT64 g_chars;     /* B-30: characters that went through the sink */

#define SERIAL_SLOW_CYCLES 100000ULL /* ~40 us at 2.5 GHz */
/* B-30: the budget in B-25 caps the total, which still lets a machine pay a
 * whole second of boot for text nobody will read. This is the per-character
 * form of the same judgement: averaged over the first five hundred characters,
 * a sink that costs more than 150000 cycles a byte - 60 us at 2.5 GHz, slower
 * than a 17 kbaud line - is not a console being written to, it is a firmware
 * trap being hit, and the boot stops paying for it. A real 16550 is far under
 * this (the wait is under a hundred cycles once the FIFO has room); this
 * emulator measures 13k-35k, an order of magnitude under the line. A first
 * attempt at 20k over 96 characters muted the emulator's console with one
 * burst, which is why the sample here is a whole five hundred characters and
 * the line is high enough that only a trap can reach it: the paying machine
 * on the EliteBook measured 0.76 ms a character, which is 1900000 cycles,
 * twelve times over. */
#define SERIAL_SLOW_AVG 150000ULL  /* cycles per character */
#define SERIAL_SLOW_MIN 512ULL     /* characters before the average is trusted */
/* B-25: total console cost allowed before the sink gives up. 1.5e9 cycles is
 * a sixth of a second at 3 GHz and well over a second at 1 GHz; either way it
 * is far more than a healthy UART needs for the whole boot, and far less than
 * a pathological one spends in the first few hundred lines. */
#define SERIAL_BUDGET_CYCLES 1500000000ULL
/* B-31: the budget above used to mute the sink for the rest of the uptime,
 * which is exactly wrong for the messages that matter: a filesystem refusing
 * a write an hour after boot is the one line somebody wanted, and the wizard
 * that hits it has no console left to say why. After the budget is gone the
 * port still admits a slow trickle - one character every ~2 ms of TSC, a few
 * hundred bytes a second - so a late failure prints its short line over a
 * fraction of a second while a chatty path cannot flood a trapped port. */
#define SERIAL_TRICKLE_GAP 5000000ULL

static UINT64 g_serial_trickle_next; /* B-31: TSC of the next admitted character */
/* B-31: a port that never reports THRE is not slow, it is absent. Silence is
 * the only sane answer there, so the trickle checks this and not the budget. */
static int    g_serial_dead;

/* B-32: the trickle used to admit single characters, and that made every line
 * printed after the budget ran out a skeleton of itself: drop one byte in
 * three of "SCHED ticks=..." and what is left is not a shorter message, it is
 * noise - a boot log that ends in a run of "[" and nothing a reader can use.
 * Dropped escapes are worse than dropped letters: the terminal receives the
 * tail of an SGR sequence as text. So once the budget is gone the sink admits
 * whole lines: a line either goes out complete, or it does not go out at all,
 * and the line that is held back is charged against the same trickle. */
#define SERIAL_TRICKLE_LINE 240u
/* B-33: one pending line was one line too few. The gap above charges a line
 * five million cycles per character, so a sixty-character line occupies the
 * port for a third of a second; a diagnostic path that prints four lines back
 * to back (the HTTP client does exactly that: request, connect, handshake,
 * failure) had its second line overwritten by the third and the fourth before
 * the first was even out. What survived was "the first line and nothing", and
 * the first line is never the one that says why. A short ring keeps the burst
 * whole and lets the trickle work through it in order. Sixteen slots of 240
 * bytes is under 4 KiB of BSS, and a path that outruns even that is a path
 * that would flood the port anyway: those lines are counted, not glued. */
#define SERIAL_TRICKLE_SLOTS 16u
static UINT8  g_tr_ring[SERIAL_TRICKLE_SLOTS][SERIAL_TRICKLE_LINE + 1u];
static UINT16 g_tr_ring_len[SERIAL_TRICKLE_SLOTS];
static UINT32 g_tr_ring_head; /* next slot to fill                          */
static UINT32 g_tr_ring_tail; /* oldest slot still waiting for the port      */
static UINT32 g_tr_lost;      /* lines dropped because the ring was full     */
static UINT8  g_tr_line[SERIAL_TRICKLE_LINE + 1u]; /* line being assembled   */
static UINT32 g_tr_len;
static int    g_tr_drop;    /* this line is being discarded whole            */
static int    g_line_open;  /* a line has started and not yet reached '\n'   */

/* Push one buffered line through the port, oldest first, as fast as the
 * trickle above allows. Returns 1 when at least one line went out. */
static void serial_putc_sync(UINT8 data);
static UINT64 ser_rdtsc(void);

/* Say that lines were lost. The trickle drops a line whole when no slot is
 * free (see serial_trickle_commit), and until now that drop was silent: the
 * log simply skipped from one message to the next, which reads exactly like a
 * code path that never printed anything. One marker per loss burst, written
 * as soon as a slot frees, keeps the evidence honest without adding traffic
 * to the path that is already behind. */
static void serial_lost_marker(void) {
  static const char pre[] = "[SER] dropped ";
  static const char mid[] = " log line(s): trickle ring was full\n";
  UINT32 next, v, digits, i, pos;
  UINT8 num[11];

  if (g_tr_lost == 0u) {
    return;
  }
  next = (g_tr_ring_head + 1u) % SERIAL_TRICKLE_SLOTS;
  if (next == g_tr_ring_tail) {
    return; /* still no room; the count waits for the next free slot */
  }
  v = g_tr_lost;
  g_tr_lost = 0u;
  digits = 0u;
  do {
    num[digits++] = (UINT8)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0u);
  pos = 0u;
  for (i = 0u; pre[i] != '\0'; i++) {
    g_tr_ring[g_tr_ring_head][pos++] = (UINT8)pre[i];
  }
  while (digits != 0u) {
    g_tr_ring[g_tr_ring_head][pos++] = num[--digits];
  }
  for (i = 0u; mid[i] != '\0'; i++) {
    g_tr_ring[g_tr_ring_head][pos++] = (UINT8)mid[i];
  }
  g_tr_ring_len[g_tr_ring_head] = (UINT16)pos;
  g_tr_ring_head = next;
}

/* B-35: the byte the trickle is on inside the oldest slot. This used to be an
 * all-or-nothing line at a time; a caller that only gets a few microseconds of
 * interrupt context can now move a slice of a line instead of nothing. */
static UINT32 g_tr_pos;

static int serial_trickle_pump(UINT32 budget) {
  UINT64 now;
  UINT32 len;
  UINT8 ch;
  UINT64 saved;
  UINT32 sent = 0u;

  while (g_tr_ring_tail != g_tr_ring_head) {
    if (g_serial_dead != 0) {
      return (int)sent; /* the port is gone; nothing here can change that */
    }
    if (budget != 0u && sent >= budget) {
      return (int)sent;
    }
    now = ser_rdtsc();
    if (now < g_serial_trickle_next) {
      return (int)sent;
    }
    len = (UINT32)g_tr_ring_len[g_tr_ring_tail];
    if (g_tr_pos >= len) {
      g_tr_pos = 0u;
      g_tr_ring_tail = (g_tr_ring_tail + 1u) % SERIAL_TRICKLE_SLOTS;
      serial_lost_marker();
      continue;
    }
    ch = g_tr_ring[g_tr_ring_tail][g_tr_pos];
    saved = irq_save();
    serial_putc_sync(ch);
    irq_restore(saved);
    g_tr_pos++;
    sent++;
    /* Charge every character, so a chatty path cannot turn "a few hundred
     * bytes a second" into "a few hundred lines", and a caller that asked for
     * a slice of a line still pays exactly for the slice it got. */
    g_serial_trickle_next = now + SERIAL_TRICKLE_GAP;
    if (g_tr_pos >= len) {
      g_tr_pos = 0u;
      g_tr_ring_tail = (g_tr_ring_tail + 1u) % SERIAL_TRICKLE_SLOTS;
      /* A slot just came free, so a loss marker has room if one is owed. */
      serial_lost_marker();
    }
  }
  return (int)sent;
}

/* A complete line: queue it for the trickle, dropping it whole if the ring is
 * full. Dropping the newest keeps the port's order and the oldest lines, which
 * are the ones that describe the beginning of whatever went wrong. */
static void serial_trickle_commit(void) {
  UINT32 next;

  if (g_tr_drop == 0 && g_tr_len != 0u) {
    g_tr_line[g_tr_len++] = '\n';
    next = (g_tr_ring_head + 1u) % SERIAL_TRICKLE_SLOTS;
    if (next == g_tr_ring_tail) {
      g_tr_lost++;
    } else {
      UINT32 i;
      for (i = 0u; i < g_tr_len; i++) {
        g_tr_ring[g_tr_ring_head][i] = g_tr_line[i];
      }
      g_tr_ring_len[g_tr_ring_head] = (UINT16)g_tr_len;
      g_tr_ring_head = next;
    }
  }
  g_tr_len = 0;
  g_tr_drop = 0;
}

/* B-35: three latches, all of them silent, all of them permanent, and between
 * them they are how "the log just stops" happened on a desktop that was still
 * running. B-25/B-30 flip g_serial_quiet and nothing ever flips it back, which
 * is right for a firmware-trap port and wrong for one that was merely busy for
 * a while: the budget is a *sum*, so a healthy emulator reaches 1.5e9 cycles by
 * printing 75 000 characters at ~20 000 each, and the console then goes dark
 * for the rest of the boot with no note anywhere. B-32's trickle was supposed
 * to be the way out, but its only driver was serial_putc(), while every
 * periodic writer (sched beacons, the WM's key echo, frame timing) is gated on
 * !serial_is_quiet() - so after the latch nothing is printed, nothing calls
 * the pump, and the pending ring sits there forever: measured 70 bytes a
 * minute, and a session whose console looked dead. The third one is
 * g_serial_dead: one missed THRE after a 12 ms wait (a loaded host can do that
 * to an emulated UART) kills the console for good.
 *
 * So: the budget decays while the machine is idle, a muted console is
 * re-probed and comes back, a dead port is retried, and both transitions say
 * so on the wire. The trickle gets a tick driver so it no longer depends on
 * somebody else printing. */

#define SERIAL_MUTE_BUDGET 1u
#define SERIAL_MUTE_AVG    2u
#define SERIAL_DEAD_STRIKES 4u
/* Let the budget fall at one cycle per sixteen of uptime before re-probing:
 * a flood that tripped it recovers in about ten seconds of quiet, and a trap
 * port that is still being written keeps it spent, so it stays muted. */
#define SERIAL_RESTORE_CYCLES 2000000000ULL /* ~1 s at 2 GHz since the mute */
#define SERIAL_DEAD_BACKOFF   2000000000ULL /* ~1 s between probes of a dead port */

static UINT32 g_mute_reason;
static UINT32 g_mute_count;
static UINT32 g_restore_count;
static UINT64 g_mute_tsc;
static UINT64 g_spent_tsc;
static UINT32 g_dead_strikes;
static UINT32 g_dead_revives;
static UINT64 g_dead_next;
static UINT64 g_dead_fails;

/* B-34 (declared here because B-35's restore path gives the allowance back). */
static int    g_urgent;
static UINT32 g_urgent_chars;
#define SERIAL_URGENT_CHARS 2000u

static UINT32 ser_put_num(char *buf, UINT32 pos, UINT64 v) {
  UINT8 d[20];
  UINT32 n = 0u;

  do {
    d[n++] = (UINT8)('0' + (UINT8)(v % 10u));
    v /= 10u;
  } while (v != 0u);
  while (n != 0u) {
    buf[pos++] = (char)d[--n];
  }
  return pos;
}

static UINT32 ser_put_str(char *buf, UINT32 pos, const char *s) {
  while (*s != '\0') {
    buf[pos++] = *s++;
  }
  return pos;
}

/* Best effort straight to the port, bypassing the quiet path and the pending
 * ring. Used to say something about the console itself, which is the one case
 * where the console's own queue must not be in front of the message.
 *
 * B-35: and the status line is not charged either. Measuring it was how the
 * test build produced "[SER] console restored" cut in half by a fresh mute on
 * its own last character: the line that says the console is back must not be
 * the line that turns it off again. The switch also stops a status line from
 * being re-entered by its own mute. */
static int g_status_line;

static void serial_emit_direct(const char *s) {
  UINT64 saved = irq_save();
  int prev = g_status_line;

  g_status_line = 1;
  while (*s != '\0') {
    serial_putc_sync((UINT8)*s++);
  }
  g_status_line = prev;
  irq_restore(saved);
}

/* The clock the budget does not have: cost is refunded per cycle of uptime, so
 * a console that spent its allowance during a boot burst gets it back once the
 * machine goes quiet. Called from the tick and from every charged character;
 * both are cheap when nothing has been charged recently. */
static void serial_budget_decay(UINT64 now) {
  UINT64 idle;
  UINT64 credit;

  if (g_spent == 0u) {
    g_spent_tsc = now;
    return;
  }
  if (g_spent_tsc == 0u || now <= g_spent_tsc) {
    g_spent_tsc = now;
    return;
  }
  idle = now - g_spent_tsc;
  if (idle < (1ULL << 20)) {
    return;
  }
  g_spent_tsc = now;
  credit = idle / 16u;
  g_spent = (g_spent > credit) ? g_spent - credit : 0u;
  if (g_spent == 0u) {
    g_chars = 0u; /* the next window starts from nothing, average included */
  }
}

static UINT32 ser_reason_slot(UINT32 reason) {
  return (reason < 3u) ? reason : 0u;
}

static void serial_mute(UINT32 reason) {
  static const char *names[3] = { "?", "budget", "avg" };
  char buf[160];
  UINT32 p = 0u;

  if (g_serial_quiet != 0) {
    return;
  }
  if (g_line_open != 0) {
    g_tr_drop = 1; /* a partial line is already out; drop its tail */
  }
  g_serial_quiet = 1;
  g_mute_reason = reason;
  g_mute_count++;
  g_mute_tsc = ser_rdtsc();
  p = ser_put_str(buf, p, "[SER] console muted: reason=");
  p = ser_put_str(buf, p, names[ser_reason_slot(reason)]);
  p = ser_put_str(buf, p, " spent=");
  p = ser_put_num(buf, p, g_spent);
  p = ser_put_str(buf, p, " chars=");
  p = ser_put_num(buf, p, g_chars);
  p = ser_put_str(buf, p, " avg=");
  p = ser_put_num(buf, p, g_chars != 0u ? g_spent / g_chars : 0u);
  p = ser_put_str(buf, p, " mute#");
  p = ser_put_num(buf, p, g_mute_count);
  buf[p++] = '\n';
  buf[p] = '\0';
  serial_emit_direct(buf);
}

static void serial_console_restore(void) {
  static const char *names[3] = { "?", "budget", "avg" };
  char buf[128];
  UINT32 p = 0u;

  g_serial_quiet = 0;
  g_urgent_chars = 0; /* the diagnostic allowance comes back with the console */
  g_restore_count++;
  p = ser_put_str(buf, p, "[SER] console restored: was muted for ");
  p = ser_put_str(buf, p, names[ser_reason_slot(g_mute_reason)]);
  p = ser_put_str(buf, p, ", mute#");
  p = ser_put_num(buf, p, g_mute_count);
  p = ser_put_str(buf, p, " restore#");
  p = ser_put_num(buf, p, g_restore_count);
  p = ser_put_str(buf, p, " chars=");
  p = ser_put_num(buf, p, g_chars);
  buf[p++] = '\n';
  buf[p] = '\0';
  serial_emit_direct(buf);
}

static void serial_port_revive(UINT64 now) {
  char buf[128];
  UINT32 p = 0u;
  UINT32 shift = (g_dead_revives < 6u) ? g_dead_revives : 6u;

  g_serial_dead = 0;
  g_dead_strikes = 0;
  /* If this probe fails too, the next one waits twice as long: a machine
   * with no UART behind 0x3F8 must not pay four 12 ms waits every second for
   * the rest of its uptime. */
  g_dead_revives++;
  g_dead_next = now + (SERIAL_DEAD_BACKOFF << shift);
  p = ser_put_str(buf, p, "[SER] port answering again after ");
  p = ser_put_num(buf, p, g_dead_fails);
  p = ser_put_str(buf, p, " failed THRE waits, mutes=");
  p = ser_put_num(buf, p, g_mute_count);
  buf[p++] = '\n';
  buf[p] = '\0';
  serial_emit_direct(buf);
}

/* B-35: driven from the scheduler's tick, so the pending ring drains whether
 * or not anything else in the system feels like printing. Sixteen characters
 * per call bounds the interrupt-context cost; the trickle gap already bounds
 * how fast they may leave. */
void serial_trickle_tick(void) {
  UINT64 now = ser_rdtsc();

  if (g_serial_dead != 0) {
    if (now >= g_dead_next) {
      serial_port_revive(now);
    }
    return;
  }
  serial_budget_decay(now);
  if (g_serial_quiet != 0 && g_spent == 0u &&
      (now - g_mute_tsc) > SERIAL_RESTORE_CYCLES) {
    serial_console_restore();
  }
  (void)serial_trickle_pump(16u);
}

static UINT64 ser_rdtsc(void) {
  UINT32 lo, hi;

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((UINT64)hi << 32) | (UINT64)lo;
}

/* Wait for the transmitter to report itself empty, but never without a way
 * out. A laptop has no 0x3F8 behind it in the first place: the port either
 * answers 0xFF (THRE set, harmless) or answers 0x00, and a UART that is
 * present but held in reset behaves the same way. Waiting on that condition
 * forever used to stop the kernel inside serial_init(), before the
 * framebuffer console exists, so such a machine showed a black screen and
 * nothing else. Thirty million cycles is ~12 ms at 2.5 GHz, about a hundred
 * and forty character times on a 115200 line and fifteen times the 0.76 ms a
 * firmware-trapped access costs on the EliteBook - long enough for any real
 * port to drain, short enough that one wait is all a dead port is paid. */
#define SERIAL_THRE_WAIT 30000000ULL

static int serial_wait_thre(void) {
  UINT64 t0 = ser_rdtsc();

  while (!(io_in8(COM1 + REG_LINE_STATUS) & LSR_THRE)) {
    if (ser_rdtsc() - t0 > SERIAL_THRE_WAIT) {
      return 0;
    }
  }
  return 1;
}

int serial_is_quiet(void) { return g_serial_quiet; }

/* B-34: the urgent mark. Characters written while it is set skip the pending
 * line ring and go straight to the port, bounded by a fixed byte allowance so
 * a diagnostic path cannot re-open the flood the budget was closed against.
 * (Both live further up: B-35's restore path clears the allowance.) */

int serial_urgent_begin(void) {
  if (g_serial_dead || g_urgent_chars >= SERIAL_URGENT_CHARS) {
    return 0;
  }
  g_urgent = 1;
  return 1;
}

void serial_urgent_end(void) { g_urgent = 0; }

UINT64 serial_io_cost(void) { return g_io_cost; }

UINT64 serial_char_cost(void) { return g_line_cost; }

UINT64 serial_spent(void) { return g_spent; }

UINT64 serial_chars(void) { return g_chars; }

UINT64 serial_avg_cost(void) { return g_chars != 0u ? g_spent / g_chars : 0u; }

static UINT8 g_rx[SERIAL_QUEUE];
static UINT8 g_tx[SERIAL_QUEUE];
static UINT32 g_rx_head, g_rx_tail;
static UINT32 g_tx_head, g_tx_tail;
static UINT32 g_rx_dropped;
static int g_irq_enabled;

static void serial_tx_drain(void) {
  UINT32 count = 16u;

  while (count-- != 0u && g_tx_tail != g_tx_head &&
         (io_in8(COM1 + REG_LINE_STATUS) & LSR_THRE) != 0u) {
    io_out8(COM1 + REG_DATA, g_tx[g_tx_tail]);
    g_tx_tail = (g_tx_tail + 1u) % SERIAL_QUEUE;
  }
  io_out8(COM1 + REG_INT_ENABLE, g_tx_tail == g_tx_head ? 0x05u : 0x07u);
}

static void serial_irq(void *ctx) {
  UINT32 guard = 64u;

  (void)ctx;
  while (guard-- != 0u) {
    UINT8 cause = io_in8(COM1 + REG_FIFO_CTRL);
    UINT32 count = 64u;

    if ((cause & 1u) != 0u) {
      break;
    }
    switch (cause & 0x0Eu) {
    case 0x04u:
    case 0x0Cu:
    case 0x06u:
      while (count-- != 0u) {
        UINT8 status = io_in8(COM1 + REG_LINE_STATUS);
        UINT8 data;
        UINT32 next;

        if ((status & 1u) == 0u) {
          break;
        }
        data = io_in8(COM1 + REG_DATA);
        next = (g_rx_head + 1u) % SERIAL_QUEUE;
        if (next == g_rx_tail || (status & 0x1Eu) != 0u) {
          g_rx_dropped++;
        } else {
          g_rx[g_rx_head] = data;
          g_rx_head = next;
        }
      }
      break;
    case 0x02u:
      serial_tx_drain();
      break;
    default:
      (void)io_in8(COM1 + REG_MODEM_CTRL + 2);
      break;
    }
  }
}

void serial_init(void) {
  UINT64 t0;
  UINT64 t1;

  g_irq_enabled = 0;
  g_serial_quiet = 0;
  g_serial_dead = 0;
  g_urgent = 0;
  g_urgent_chars = 0;
  g_serial_trickle_next = 0;
  g_tr_len = 0;
  g_tr_drop = 0;
  g_tr_ring_head = 0;
  g_tr_ring_tail = 0;
  g_tr_lost = 0;
  g_line_open = 0;
  g_tr_pos = 0;
  g_mute_reason = 0;
  g_mute_count = 0;
  g_restore_count = 0;
  g_mute_tsc = 0;
  g_spent_tsc = 0;
  g_spent = 0;
  g_chars = 0;
  g_dead_strikes = 0;
  g_dead_revives = 0;
  g_dead_fails = 0;
  g_dead_next = 0;
  g_io_cost = 0;
  g_rx_head = g_rx_tail = 0;
  g_tx_head = g_tx_tail = 0;
  g_rx_dropped = 0;
  io_out8(COM1 + REG_INT_ENABLE, 0x00); /* disable UART interrupts     */
  io_out8(COM1 + REG_LINE_CTRL, 0x80);  /* enable DLAB                 */
  io_out8(COM1 + REG_DATA, 0x01);       /* divisor low:  1 -> 115200   */
  io_out8(COM1 + REG_DATA + 1, 0x00);   /* divisor high: 0             */
  io_out8(COM1 + REG_LINE_CTRL, 0x03);  /* 8 data bits, no parity, 1 stop */
  io_out8(COM1 + REG_FIFO_CTRL, 0xC7);  /* enable+clear FIFO, 14-byte threshold */
  io_out8(COM1 + REG_MODEM_CTRL, 0x0B); /* DTR | RTS | OUT2            */

  /* B-19: what one port access costs. A real 16550 answers in a couple of
   * microseconds; a firmware-trapped access costs a millisecond, and one of
   * those per character is a boot that spends its time talking to nobody. */
  t0 = ser_rdtsc();
  (void)io_in8(COM1 + REG_LINE_STATUS);
  (void)io_in8(COM1 + REG_LINE_STATUS);
  t1 = ser_rdtsc();
  g_io_cost = (t1 - t0) / 2u;
  /* The write path as well: it is a different port and may be trapped
   * differently. */
  t0 = ser_rdtsc();
  io_out8(COM1 + REG_LINE_STATUS + 2u, 0x00); /* scratch register, harmless */
  t1 = ser_rdtsc();
  if (t1 - t0 > g_io_cost) {
    g_io_cost = t1 - t0;
  }
  if (g_io_cost > SERIAL_SLOW_CYCLES) {
    g_serial_quiet = 1;
  }
  /* B-23: the single-access probe above cannot see the other half of the cost.
   * A UART that is real but slow - or one whose line discipline is not what
   * the divisor says - blocks in the "transmitter empty" wait for a whole
   * character time, and that wait contains no port access to time. Measured on
   * the EliteBook the boot log cost ~0.76 ms per character while every single
   * access measured microseconds, which is exactly this case. Eight NUL bytes
   * through the same wait, for the record: the number goes into the log line
   * either way, and the *decision* is left to the cumulative budget in
   * serial_putc_sync(). A one-shot threshold on this sample is too easy to
   * trip on a machine that is merely busy: an emulator under load measured
   * nine times this machine's idle cost and silenced a console that had
   * nothing wrong with it. */
  {
    UINT64 t2;
    UINT64 t3;
    UINT32 k;

    t2 = ser_rdtsc();
    for (k = 0u; k < 8u; k++) {
      if (!serial_wait_thre()) {
        /* Nothing behind the port is draining it: the console is absent, so
         * stop paying for it instead of spinning through the rest of boot.
         * B-35: absent for this probe is not absent for the uptime - the tick
         * gets to retry it with a backoff, because "the port was busy for
         * 12 ms during a cold boot" and "there is no UART in this machine"
         * otherwise look exactly the same from here. */
        g_serial_quiet = 1;
        g_serial_dead = 1;
        g_dead_next = ser_rdtsc() + SERIAL_DEAD_BACKOFF;
        break;
      }
      io_out8(COM1 + REG_DATA, 0x00);
    }
    t3 = ser_rdtsc();
    g_line_cost = (t3 - t2) / 8u;
  }
}


void serial_irq_init(void) {
  UINT64 saved = irq_save();

  if (irq_register(4u, 0u, serial_irq, 0, "com1") >= 0) {
    g_irq_enabled = 1;
    io_out8(COM1 + REG_INT_ENABLE, 0x05u);
  }
  irq_restore(saved);
}

int serial_getc(void) {
  UINT64 saved = irq_save();
  int result = -1;

  if (g_rx_tail != g_rx_head) {
    result = g_rx[g_rx_tail];
    g_rx_tail = (g_rx_tail + 1u) % SERIAL_QUEUE;
  }
  irq_restore(saved);
  return result;
}

static void serial_putc_sync(UINT8 data) {
  UINT64 t0;
  UINT64 t1;

  t0 = ser_rdtsc();
  if (!serial_wait_thre()) {
    /* A port that never reports THRE used to hold the kernel here, one
     * character at a time, while the screen was still blank. Drop the
     * character - but B-35: one miss is not proof of death. A host under load
     * can make an emulated UART miss THRE for 12 ms, and this used to latch
     * g_serial_dead for the rest of the boot, which is a console that dies the
     * moment the desktop starts drawing. Four in a row with no character
     * getting through is; then the tick retries it and says so when it is
     * back. */
    g_dead_fails++;
    if (g_dead_strikes < SERIAL_DEAD_STRIKES) {
      g_dead_strikes++;
      if (g_dead_strikes >= SERIAL_DEAD_STRIKES) {
        g_serial_quiet = 1;
        if (g_serial_dead == 0) {
          g_serial_dead = 1;
          g_dead_next = t0 + SERIAL_DEAD_BACKOFF;
        }
      }
    }
    return;
  }
  g_dead_strikes = 0;
  g_dead_revives = 0;
  io_out8(COM1 + REG_DATA, data);
  t1 = ser_rdtsc();
  if (g_status_line != 0) {
    return; /* B-35: the console's own status line is not charged */
  }
  /* B-25: decide on the *sum*, not on a single sample. Every character the
   * console actually moves is charged here, so a machine whose UART costs a
   * hundred milliseconds per line stops paying after about a second and a
   * half of total wait - the head of the log is already out by then, and the
   * timeline beacons keep going to the other sinks. A machine that is only
   * moderately slow, or one that is slow because something else is loading
   * the CPU, keeps its console: it never reaches the budget.
   * B-35: and the sum is refunded while the machine is idle, so this caps a
   * burst instead of muting the console for the rest of the boot. */
  serial_budget_decay(t0);
  g_spent += t1 - t0;
  g_chars++;
  if (g_spent > SERIAL_BUDGET_CYCLES) {
    serial_mute(SERIAL_MUTE_BUDGET);
  }
  /* B-30: and the per-character form of the same test, so that a sink which
   * costs a firmware trap per byte stops after a hundred bytes instead of
   * after a second and a half of boot. */
  if (g_chars >= SERIAL_SLOW_MIN && (g_spent / g_chars) > SERIAL_SLOW_AVG) {
    serial_mute(SERIAL_MUTE_AVG);
  }
}

void serial_putc(char c) {
  UINT64 saved;

  if (g_serial_quiet) {
    if (g_serial_dead) {
      return;
    }
    /* B-34: a path that is explaining a runtime failure speaks directly, up to
     * its own byte allowance. Without this the explanation competes with the
     * pending ring and loses, which is how "the request is stuck" and "the
     * request never happened" came to look identical on the wire. */
    if (g_urgent && g_urgent_chars < SERIAL_URGENT_CHARS) {
      UINT64 s = irq_save();
      serial_putc_sync((UINT8)c);
      irq_restore(s);
      g_urgent_chars++;
      return;
    }
    /* B-32/B-33: hold the character until its line is complete, then let the
     * trickle take the whole line or none of it. Pumping here keeps the ring
     * draining while the writer is between lines, not only at newlines. */
    serial_trickle_pump(0u);
    if (c != '\n') {
      if (g_tr_drop == 0 && g_tr_len < SERIAL_TRICKLE_LINE) {
        g_tr_line[g_tr_len++] = (UINT8)c;
      } else {
        g_tr_drop = 1;
      }
      return;
    }
    serial_trickle_commit();
    serial_trickle_pump(0u);
    return;
  }
  saved = irq_save();
  UINT32 next = (g_tx_head + 1u) % SERIAL_QUEUE;

  if (!g_irq_enabled || (saved & 0x200u) == 0u || next == g_tx_tail) {
    while (g_tx_tail != g_tx_head) {
      serial_putc_sync(g_tx[g_tx_tail]);
      g_tx_tail = (g_tx_tail + 1u) % SERIAL_QUEUE;
    }
    serial_putc_sync((UINT8)c);
    if (g_irq_enabled) {
      io_out8(COM1 + REG_INT_ENABLE, 0x05u);
    }
  } else {
    g_tx[g_tx_head] = (UINT8)c;
    g_tx_head = next;
    serial_tx_drain();
  }
  g_line_open = (c != '\n') ? 1 : 0;
  irq_restore(saved);
}

void serial_puts(const char *s) {
  while (*s) {
    if (*s == '\n') {
      serial_putc('\r');
    }
    serial_putc(*s++);
  }
}

