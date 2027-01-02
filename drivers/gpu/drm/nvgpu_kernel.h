/*
 * Novus OS - kernel side of NVGPU (see include/nvgpu/nvgpu.h).
 */
#ifndef NOVUS_NVGPU_KERNEL_H
#define NOVUS_NVGPU_KERNEL_H

#include "idt.h"

/* Reset the compatibility engine and log the detected NVIDIA GPU. */
void nvgpu_init(void);

/* SYS_NVGPU trap handler. */
void nvgpu_sys_call(trap_frame_t *f);

#endif /* NOVUS_NVGPU_KERNEL_H */
