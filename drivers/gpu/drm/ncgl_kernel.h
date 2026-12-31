/*
 * Novus OS - kernel side of NCOpenGL (see include/ncgl/ncgl.h).
 */
#ifndef NOVUS_NCGL_KERNEL_H
#define NOVUS_NCGL_KERNEL_H

#include "idt.h"

/* Reset the context table and run the built-in rasteriser self test. */
void ncgl_init(void);

/* SYS_NCGL trap handler: one fixed-point OpenGL call per invocation. */
void ncgl_sys_call(trap_frame_t *f);

#endif /* NOVUS_NCGL_KERNEL_H */
