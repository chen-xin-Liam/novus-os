/**
 * Novus OS - persistence for mouse/keyboard input settings.
 *
 * Stored in /Novus/kernel/core/input.cfg as a fixed 256-byte NUL-padded text
 * image ("speed=...", "accel=...", "repeat_delay_ms=...", "swap_buttons=...").
 * Missing or corrupt files leave safe defaults in place; Live media keeps
 * changes in RAM only.
 */

#ifndef NOVUS_INPUT_CFG_H
#define NOVUS_INPUT_CFG_H

#define INPUT_CFG_BYTES 256u

void input_cfg_init(void);
int  input_cfg_save(void);

#endif /* NOVUS_INPUT_CFG_H */
