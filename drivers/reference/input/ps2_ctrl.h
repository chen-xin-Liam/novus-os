/**
 * Novus OS - PS/2 (i8042-compatible) controller reference driver.
 *
 * Clean-room adaptation: the controller is represented purely through
 * ref_io_t port callbacks so the same state machine runs in the Novus boot
 * environment and in host unit tests.
 */

#ifndef NOVUS_REF_PS2_CTRL_H
#define NOVUS_REF_PS2_CTRL_H

#include "ref_io.h"

#define REF_PS2_DATA_PORT  0x60u
#define REF_PS2_STATUS     0x64u
#define REF_PS2_CMD        0x64u

#define REF_PS2_ST_OUT_FULL  0x01u
#define REF_PS2_ST_IN_FULL   0x02u
#define REF_PS2_ST_SYS_FLAG  0x04u
#define REF_PS2_ST_IS_AUX    0x08u
#define REF_PS2_ST_KBD_EN    0x10u
#define REF_PS2_ST_AUX_EN    0x20u
#define REF_PS2_ST_TIMEOUT   0x40u
#define REF_PS2_ST_PARITY    0x80u

#define REF_PS2_CMD_SELF_TEST    0xAAu
#define REF_PS2_CMD_TEST_KBD     0xABu
#define REF_PS2_CMD_TEST_AUX     0xA9u
#define REF_PS2_CMD_DISABLE_KBD  0xADu
#define REF_PS2_CMD_ENABLE_KBD   0xAEu
#define REF_PS2_CMD_DISABLE_AUX  0xA7u
#define REF_PS2_CMD_ENABLE_AUX   0xA8u
#define REF_PS2_CMD_READ_CCB     0x20u
#define REF_PS2_CMD_WRITE_CCB    0x60u
#define REF_PS2_CMD_WRITE_AUX    0xD4u
#define REF_PS2_CMD_READ_OUT     0xD0u
#define REF_PS2_CMD_WRITE_OUT    0xD1u

#define REF_PS2_CCB_KBD_IRQ  0x01u
#define REF_PS2_CCB_AUX_IRQ  0x02u
#define REF_PS2_CCB_KBD_EN   0x04u
#define REF_PS2_CCB_AUX_EN   0x08u
#define REF_PS2_CCB_SYS_FLAG 0x10u

#define REF_PS2_KBD_SET_SCANCODE  0xF0u
#define REF_PS2_KBD_SET_LEDS      0xEDu
#define REF_PS2_KBD_IDENTIFY      0xF2u
#define REF_PS2_KBD_ENABLE        0xF4u

#define REF_PS2_RING_CAP 64u

typedef struct {
  ref_io_t io;
  UINT8  ccb;
  UINT8  kbd_ring[REF_PS2_RING_CAP];
  UINT16 kbd_head;
  UINT16 kbd_tail;
  UINT8  aux_ring[REF_PS2_RING_CAP];
  UINT16 aux_head;
  UINT16 aux_tail;
  UINT32 status;
  UINT32 bytes_read;
  UINT32 dropped;
  BOOLEAN has_kbd;
  BOOLEAN has_aux;
  BOOLEAN ready;
} ref_ps2_ctrl_t;

ref_status_t ref_ps2_probe(ref_ps2_ctrl_t *c, const ref_io_t *io);
/* Send one byte to the keyboard (port 1) or auxiliary mouse (port 2). */
ref_status_t ref_ps2_send_kbd(ref_ps2_ctrl_t *c, UINT8 byte);
ref_status_t ref_ps2_send_aux(ref_ps2_ctrl_t *c, UINT8 byte);
/* Send an AUX command whose reply is a data byte rather than a 0xFA ACK. */
ref_status_t ref_ps2_send_aux_raw(ref_ps2_ctrl_t *c, UINT8 byte);
/* Read one byte from the controller data port and queue it by source. */
ref_status_t ref_ps2_read_byte(ref_ps2_ctrl_t *c);
/* Drain both rings; returns the number of bytes processed (0..limit). */
UINT32 ref_ps2_drain(ref_ps2_ctrl_t *c, UINT32 limit);
BOOLEAN ref_ps2_pop_kbd(ref_ps2_ctrl_t *c, UINT8 *byte);
BOOLEAN ref_ps2_pop_aux(ref_ps2_ctrl_t *c, UINT8 *byte);

#endif /* NOVUS_REF_PS2_CTRL_H */
