/**
 * Novus OS - microphone capture service glue for SYS_AUDIO.
 *
 * One capture session at a time. The preferred backend is the Intel HDA
 * input stream (hda_rec_*); when the controller, an ADC or an input pin is
 * missing - or the stream refuses to start - the session falls back to a
 * deterministic PCM source and reports backend = AUDIO_BACKEND_SIM so the
 * application can label it honestly as a simulated source.
 */
#ifndef NOVUS_AUDIO_CAPTURE_H
#define NOVUS_AUDIO_CAPTURE_H

#include "uefi.h"

#define AUDIO_CAPTURE_INFO_BYTES 40u

#define AUDIO_BACKEND_NONE 0u
#define AUDIO_BACKEND_HDA  1u
#define AUDIO_BACKEND_SIM  2u

#define AUDIO_START_FORCE_SIM 0x1u

typedef struct {
  UINT32 size;           /* sizeof(audio_capture_info_t) = 40 */
  UINT8  ready;          /* 1 when an HDA input path was discovered */
  UINT8  running;
  UINT8  backend;        /* AUDIO_BACKEND_* for the active/last start */
  UINT8  input_streams;  /* HDA GCAP.ISS */
  UINT8  adc_nid;
  UINT8  mic_pin;
  UINT8  routed;         /* 1 when the codec connection select was found */
  UINT8  pad0;
  UINT32 sample_rate;    /* 48000 */
  UINT16 channels;       /* 1 */
  UINT16 bits;           /* 16 */
  UINT32 level;          /* 0..100 peak of the latest read */
  UINT64 bytes;          /* PCM bytes produced since start */
  UINT8  pad[8];
} audio_capture_info_t;

/* Fill the status/info snapshot. */
void audio_capture_info(audio_capture_info_t *out);

/* Start a capture session; `flags` bit 0 forces the simulated backend. */
int audio_capture_start(UINT32 flags);

/* Stop the active session (safe when none is running). */
int audio_capture_stop(void);

/* Pull up to `max_bytes` of PCM; returns bytes produced (even) or 0. */
UINT32 audio_capture_read(UINT8 *out, UINT32 max_bytes);

#endif /* NOVUS_AUDIO_CAPTURE_H */
