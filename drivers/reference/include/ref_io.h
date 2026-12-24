/**
 * Novus OS - hardware access contract for the standalone reference drivers.
 *
 * These drivers are clean-room Novus adaptations of common PC hardware
 * protocols. They are not linked into NOVUS.EFI: the I/O callbacks here are
 * the single boundary where a future integration would bind to Novus's UEFI
 * boot services or kernel port/MMIO helpers, and where host unit tests bind
 * to simulated devices.
 */

#ifndef NOVUS_REF_IO_H
#define NOVUS_REF_IO_H

#include "uefi.h"

#ifndef NULL
#define NULL ((VOID *)0)
#endif

typedef enum {
  REF_OK          = 0,
  REF_ERR_NODEV   = -1,
  REF_ERR_IO      = -2,
  REF_ERR_TIMEOUT = -3,
  REF_ERR_BUSY    = -4,
  REF_ERR_INVAL   = -5,
  REF_ERR_NOMEM   = -6
} ref_status_t;

typedef struct {
  UINT8 (*in8)(UINT16 port, VOID *ctx);
  VOID (*out8)(UINT16 port, UINT8 value, VOID *ctx);
  UINT16 (*in16)(UINT16 port, VOID *ctx);
  VOID (*out16)(UINT16 port, UINT16 value, VOID *ctx);
  UINT32 (*in32)(UINT16 port, VOID *ctx);
  VOID (*out32)(UINT16 port, UINT32 value, VOID *ctx);
  UINT32 (*mmio_read32)(UINT64 addr, VOID *ctx);
  VOID (*mmio_write32)(UINT64 addr, UINT32 value, VOID *ctx);
  VOID (*delay_us)(UINT32 us, VOID *ctx);
  VOID *ctx;
} ref_io_t;

static inline UINT8 ref_in8(const ref_io_t *io, UINT16 port) {
  return io->in8 ? io->in8(port, io->ctx) : 0xFFu;
}

static inline VOID ref_out8(const ref_io_t *io, UINT16 port, UINT8 value) {
  if (io->out8)
    io->out8(port, value, io->ctx);
}

static inline UINT16 ref_in16(const ref_io_t *io, UINT16 port) {
  return io->in16 ? io->in16(port, io->ctx) : 0xFFFFu;
}

static inline VOID ref_out16(const ref_io_t *io, UINT16 port, UINT16 value) {
  if (io->out16)
    io->out16(port, value, io->ctx);
}

static inline UINT32 ref_in32(const ref_io_t *io, UINT16 port) {
  return io->in32 ? io->in32(port, io->ctx) : 0xFFFFFFFFu;
}

static inline VOID ref_out32(const ref_io_t *io, UINT16 port, UINT32 value) {
  if (io->out32)
    io->out32(port, value, io->ctx);
}

static inline UINT32 ref_mmio_read32(const ref_io_t *io, UINT64 addr) {
  return io->mmio_read32 ? io->mmio_read32(addr, io->ctx) : 0xFFFFFFFFu;
}

static inline VOID ref_mmio_write32(const ref_io_t *io, UINT64 addr,
                                    UINT32 value) {
  if (io->mmio_write32)
    io->mmio_write32(addr, value, io->ctx);
}

static inline VOID ref_delay_us(const ref_io_t *io, UINT32 us) {
  if (io->delay_us)
    io->delay_us(us, io->ctx);
}

#endif /* NOVUS_REF_IO_H */
