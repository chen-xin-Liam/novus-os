/**
 * Novus OS - small pure helpers shared by the microphone capture path.
 *
 * The WAV writer, the deterministic fallback source and the peak/buffer
 * helpers are freestanding and covered by a host test
 * (scripts/audio-pcm-selftest.sh). The hardware and syscall glue lives in
 * hda.c and audio_capture.c.
 */
#ifndef NOVUS_AUDIO_PCM_H
#define NOVUS_AUDIO_PCM_H

#include "uefi.h"

#define AUDIO_PCM_RATE        48000u
#define AUDIO_PCM_CHANNELS    1u
#define AUDIO_PCM_BITS        16u
#define AUDIO_PCM_BLOCK_ALIGN 2u
#define AUDIO_PCM_BYTES_SEC   (AUDIO_PCM_RATE * AUDIO_PCM_CHANNELS * \
                               AUDIO_PCM_BLOCK_ALIGN)
#define AUDIO_WAV_HEADER_LEN  44u

/* Build a canonical 44-byte PCM WAV header for mono 48 kHz / 16-bit data.
 * Returns the header length, or 0 when data_bytes would overflow RIFF. */
UINT32 audio_pcm_wav_header(UINT8 out[AUDIO_WAV_HEADER_LEN],
                            UINT32 data_bytes);

/* Deterministic fallback source used when no HDA input path is usable:
 * a gentle 440 Hz + 660 Hz tone with a 2 Hz envelope. `start_frame` is the
 * sample index so consecutive reads join seamlessly. */
void audio_pcm_sim_fill(UINT8 *out, UINT32 frames, UINT64 start_frame);

/* Peak absolute amplitude (0..32768) of little-endian signed 16-bit PCM;
 * a trailing odd byte is ignored. */
UINT32 audio_pcm_peak_u16(const UINT8 *pcm, UINT32 bytes);

/* Map a peak to 0..100 for a level meter. */
UINT32 audio_pcm_level_percent(UINT32 peak);

/* Copy `len` bytes out of a controller-owned cyclic DMA buffer that is not
 * contiguous (the HDA path copies one page at a time instead). Kept here as
 * the reference cyclic-copy helper exercised by the host test. */
void audio_pcm_cyclic_read(const UINT8 *ring, UINT32 ring_size,
                           UINT32 start, UINT8 *out, UINT32 len);

#endif /* NOVUS_AUDIO_PCM_H */
