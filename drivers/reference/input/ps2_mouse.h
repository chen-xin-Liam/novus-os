/**
 * Novus OS - PS/2 mouse decoder (3-byte standard and 4-byte IntelliMouse).
 */

#ifndef NOVUS_REF_PS2_MOUSE_H
#define NOVUS_REF_PS2_MOUSE_H

#include "ps2_ctrl.h"
#include "nd_input.h"

#define REF_MOUSE_PACKET_3 3u
#define REF_MOUSE_PACKET_4 4u

typedef struct {
  ref_ps2_ctrl_t *ctrl;
  UINT8           packet[REF_MOUSE_PACKET_4];
  UINT8           index;
  UINT8           skip;
  UINT8           expected;
  UINT8           buttons;
  INT16           wheel;
  UINT32          packets;
  UINT32          resyncs;
} ref_ps2_mouse_t;

VOID ref_ps2_mouse_init(ref_ps2_mouse_t *m, ref_ps2_ctrl_t *ctrl);
/* Try to enable the wheel (IntelliMouse) and detect the device ID. */
ref_status_t ref_ps2_mouse_probe(ref_ps2_mouse_t *m);
BOOLEAN      ref_ps2_mouse_poll(ref_ps2_mouse_t *m, nd_event_t *out);

#endif /* NOVUS_REF_PS2_MOUSE_H */
